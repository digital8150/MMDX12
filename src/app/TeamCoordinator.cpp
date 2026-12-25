#include "app/App.h"

#include "anim/PhysicsTrack.h"
#include "app/VideoMerge.h"
#include "core/ContentRoot.h"
#include "core/FileAccessLog.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/NetUtil.h"
#include "team/TeamApi.h"
#include "team/TeamBlobCache.h"
#include "team/TeamBuildId.h"
#include "team/TeamManifest.h"
#include "render/GpuModel.h"
#include "render/ShaderPack.h"
#include "studio/StudioDoc.h"

#include <set>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace mmdx {

// TeamWorker.cpp: hands the credentials of a finished join to the app thread, which saves them.
bool TeamWorkerTakeJoined(team::WorkerJoined& joined);

namespace {

struct CoordinatorRuntime {
    std::mutex mutex;
    TeamRenderStatus status;
    std::thread thread;          // one team render (hash, upload, poll, merge)
    std::thread adminThread;     // create team / new join code: may run while a render bakes
    std::atomic<bool> adminFinished{false};
    std::thread snapshotThread;
    std::atomic<bool> snapshotFinished{true};
    std::chrono::steady_clock::time_point nextSnapshot{};
    std::atomic<bool> cancel{false};
    std::atomic<bool> backgroundFinished{false};
    std::atomic<uint64_t> bytesDone{0};
    std::atomic<uint64_t> bytesTotal{0};
    std::atomic<int> filesDone{0}, filesTotal{0};
    std::atomic<bool> sendConfirmed{false};   // phase Confirming: the host pressed send (TeamConfirmSend)
    std::atomic<float> mergeProgress{0.0f};
    std::string createdTeamId, createdOwnerToken, createdJoinCode;
    std::string rotatedCode;
    std::filesystem::path tempDir, output;
    std::string jobId;
    std::vector<std::filesystem::path> segmentFiles;
    team::TeamManifest manifest;
    VideoEncoder::Desc mergeDesc;
    int expectedFrames = 0;
    std::chrono::steady_clock::time_point started;
    std::atomic<bool> startWorker{false};
};

CoordinatorRuntime& Coordinator() {
    static CoordinatorRuntime state;
    return state;
}

void SetPhase(TeamRenderPhase phase, float progress = 0.0f, const std::string& error = {}) {
    CoordinatorRuntime& state = Coordinator();
    std::lock_guard lock(state.mutex);
    state.status.phase = phase;
    state.status.progress = progress;
    state.status.error = error;
}

std::filesystem::path TeamCacheRoot() {
    return ExecutableDir() / L"cache" / L"team";
}

std::string RendererName(const VideoRenderConfig& cfg) {
    switch (cfg.Renderer()) {
    case VideoRenderer::RayTraced: return "rt";
    case VideoRenderer::PathTraced: return "pt";
    case VideoRenderer::OfflineGI: return "gi";
    default: return "raster";
    }
}

std::string TimestampForFile() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now).count());
}

bool Terminal(TeamRenderPhase p) {
    return p == TeamRenderPhase::Idle || p == TeamRenderPhase::Done || p == TeamRenderPhase::Failed ||
           p == TeamRenderPhase::Cancelled;
}

// An accepted cancel wins: whatever the render hits while it unwinds is reported as Cancelled.
void FinishFailure(const std::string& error) {
    if (Coordinator().cancel.load()) {
        SetPhase(TeamRenderPhase::Cancelled);
        return;
    }
    SetPhase(TeamRenderPhase::Failed, 0.0f, error);
    LOG_ERROR("team render: %s", error.c_str());
}

// A failed team-admin call shows in the dialog, but never ends a render that is running beside it.
void AdminFailure(const std::string& error) {
    CoordinatorRuntime& state = Coordinator();
    LOG_ERROR("team: %s", error.c_str());
    std::lock_guard lock(state.mutex);
    if (!Terminal(state.status.phase)) return;
    state.status.phase = TeamRenderPhase::Failed;
    state.status.error = error;
}

bool WriteText(const std::filesystem::path& path, const std::string& value) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(value.data(), (std::streamsize)value.size());
    return (bool)out;
}


// Preflight (docs/dev/team-render.md "Render inputs"): lays the job out exactly as a worker would (only the job's
// files, hard links where possible) and renders its first frame in an isolated child (--team-segment). The child runs
// every worker check: a scene input this PC did not put into the job, a pack that does not compile from the job, a
// library that resolves other assets. Nothing has been uploaded yet, so a problem costs one frame, not a team's time.
bool PreflightJob(const team::TeamManifest& manifest, const std::vector<team::FileEntry>& files,
                  const std::filesystem::path& dir, std::atomic<bool>& cancel, std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::remove_all(dir, ec);
    const fs::path root = dir / L"root";
    fs::create_directories(root / L"physics", ec);
    const auto place = [&](const fs::path& src, const fs::path& dest) {
        std::error_code e;
        fs::create_directories(dest.parent_path(), e);
        fs::create_hard_link(src, dest, e);
        if (e) {
            e.clear();
            fs::copy_file(src, dest, fs::copy_options::overwrite_existing, e);
        }
        return !e;
    };
    for (const team::FileEntry& f : files) {
        fs::path dest;
        if (f.jobPath == "settings.ini") dest = dir / L"settings.ini";
        else if (f.jobPath.rfind("physics/", 0) == 0) dest = root / L"physics" / Utf8ToPath(f.sha + ".bin");
        else dest = root / Utf8ToPath(f.jobPath);
        if (!place(f.abs, dest)) {
            error = "preflight: cannot place " + f.jobPath;
            return false;
        }
    }
    const fs::path manifestFile = dir / L"manifest.json";
    const fs::path resultFile = dir / L"result.json";
    const nlohmann::json seg = {{"manifest", PathToUtf8(manifestFile)}, {"root", PathToUtf8(root)},
                                {"settings", PathToUtf8(dir / L"settings.ini")}, {"start", 0},
                                {"end", std::min(1, manifest.frameCount)}, {"preroll", 0},
                                {"output", PathToUtf8(dir / L"out.mp4")}, {"resultFile", PathToUtf8(resultFile)}};
    if (!WriteText(manifestFile, team::ToJson(manifest)) || !WriteText(dir / L"segment.json", seg.dump(2))) {
        error = "preflight: cannot write the job";
        return false;
    }
    const fs::path exe = ExecutableDir() / L"MMDX12.exe";
    std::wstring command = L"\"" + exe.native() + L"\" --team-segment \"" + (dir / L"segment.json").native() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        ExecutableDir().c_str(), &si, &pi)) {
        error = "preflight: cannot start the check render";
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    bool timedOut = false;
    while (WaitForSingleObject(pi.hProcess, 250) == WAIT_TIMEOUT) {
        if (cancel.load()) break;
        if (std::chrono::steady_clock::now() - started > std::chrono::minutes(20)) {
            timedOut = true;
            break;
        }
    }
    if (cancel.load() || timedOut) TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (cancel.load()) {
        error = "cancelled";
        return false;
    }
    nlohmann::json result = nlohmann::json::object();
    {
        std::ifstream in(resultFile, std::ios::binary);
        try {
            in >> result;
        } catch (...) {
        }
    }
    if (!result.value("ok", false)) {
        error = timedOut ? std::string("preflight timed out") : result.value("error", std::string("preflight failed"));
        const auto missing = result.value("missingFiles", std::vector<std::string>{});
        for (size_t i = 0; i < missing.size() && i < 3; ++i) error += (i ? ", " : ": ") + missing[i];
        if (missing.size() > 3) error += " (+" + std::to_string(missing.size() - 3) + ")";
        LOG_ERROR("team render preflight: %s", error.c_str());
        return false;
    }
    fs::remove_all(dir, ec);
    return true;
}

} // namespace

bool App::TeamChildRendering() const {
    if (!options_.teamSegment.empty()) return false;   // the child itself
    const TeamWorkerPhase wp = TeamWorkerState().phase;
    return wp == TeamWorkerPhase::Rendering || TeamRenderState().phase == TeamRenderPhase::Verifying;
}

void App::TeamSuspendScene(bool suspend) {
    if (suspend == teamSceneSuspended_) return;
    ID3D12Device* device = ctx_.Device();
    if (suspend) {
        // Nothing in flight may still use what is evicted.
        ctx_.WaitForGpu();
        std::vector<ID3D12Resource*> all;
        const auto collect = [&](const GpuModel* g) {
            if (g) g->CollectStaticResources(all);
        };
        if (scene_) {
            collect(scene_->characterGpu.get());
            for (const auto& g : scene_->stageGpu) collect(g.get());
            for (const auto& e : scene_->effectObjects) collect(e.mesh.get());
            for (const auto& c : scene_->controllers) collect(c.gpu.get());
            for (const auto& x : scene_->extras) collect(x.gpu.get());
        }
        if (studio_) {
            for (const auto& m : studio_->models) collect(m ? m->gpu.get() : nullptr);
        }
        std::sort(all.begin(), all.end());
        all.erase(std::unique(all.begin(), all.end()), all.end());
        teamEvicted_.assign(all.begin(), all.end());   // held: a model freed meanwhile must not free them
        std::vector<ID3D12Pageable*> pages(all.begin(), all.end());
        uint64_t bytes = 0;
        for (ID3D12Resource* r : all) {
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            bytes += device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
        }
        const HRESULT hr = pages.empty() ? S_OK : device->Evict((UINT)pages.size(), pages.data());
        LOG_INFO("team render: this PC renders in a child: scene hidden, %zu resources (%.0f MB) evicted (hr 0x%08x)",
                 pages.size(), bytes / 1048576.0, (unsigned)hr);
    } else {
        std::vector<ID3D12Pageable*> pages;
        for (const auto& r : teamEvicted_) pages.push_back(r.Get());
        const HRESULT hr = pages.empty() ? S_OK : device->MakeResident((UINT)pages.size(), pages.data());
        static bool failureLogged = false;
        if (FAILED(hr)) {
            // Stay suspended (nothing may draw evicted resources); the next frame tries again.
            if (!failureLogged)
                LOG_ERROR("team render: scene resources could not be made resident (hr 0x%08x), retrying", (unsigned)hr);
            failureLogged = true;
            return;
        }
        failureLogged = false;
        LOG_INFO("team render: child done: %zu scene resources resident again", pages.size());
        teamEvicted_.clear();
    }
    teamSceneSuspended_ = suspend;
}

std::string App::TeamJobPath(const std::filesystem::path& path) const {
    if (!teamSnapshotDir_.empty()) {
        const std::filesystem::path rel = path.lexically_normal().lexically_relative(teamSnapshotDir_.lexically_normal());
        if (!rel.empty() && *rel.begin() != L"..") return "scene/" + PathToUtf8(rel.generic_wstring());
    }
    return team::JobPathFor(path, ResolveLibraryPath(), ContentDir());
}

void App::TeamConfirmSend() {
    Coordinator().sendConfirmed = true;
}

bool App::TeamNoticeAccepted() const {
    return settings_.team.noticeAccepted == kTeamNoticeVersion;
}

void App::TeamAcceptNotice() {
    settings_.team.noticeAccepted = kTeamNoticeVersion;
    settings_.Save(settingsPath_);
}

const TeamConfig& App::TeamSettings() const {
    return settings_.team;
}

void App::TeamSetRenderHere(bool on) {
    settings_.team.renderHere = on;
    settings_.Save(settingsPath_);
}

void App::TeamEnsureTeam() {
    if (!settings_.team.teamId.empty() && !settings_.team.ownerToken.empty()) return;
    CoordinatorRuntime& state = Coordinator();
    if (state.adminThread.joinable() && state.adminFinished.load()) state.adminThread.join();
    if (state.adminThread.joinable()) return;
    state.adminFinished = false;
    const std::string server = settings_.team.server;
    state.adminThread = std::thread([server] {
        CoordinatorRuntime& runtime = Coordinator();
        struct CompletionFlag {
            std::atomic<bool>& finished;
            ~CompletionFlag() { finished = true; }
        } completion{runtime.adminFinished};
        team::TeamApi api(server, "");
        team::TeamCreated created;
        std::string error;
        if (!api.CreateTeam("MMDX12", created, error)) {
            AdminFailure(error);
            return;
        }
        std::lock_guard lock(runtime.mutex);
        runtime.createdTeamId = created.teamId;
        runtime.createdOwnerToken = created.ownerToken;
        runtime.createdJoinCode = created.joinCode;
    });
}

bool App::TeamRotateCode() {
    if (settings_.team.teamId.empty() || settings_.team.ownerToken.empty()) return false;
    CoordinatorRuntime& state = Coordinator();
    if (state.adminThread.joinable() && state.adminFinished.load()) state.adminThread.join();
    if (state.adminThread.joinable()) return false;
    state.adminFinished = false;
    const std::string server = settings_.team.server;
    const std::string id = settings_.team.teamId;
    const std::string token = settings_.team.ownerToken;
    state.adminThread = std::thread([server, id, token] {
        CoordinatorRuntime& runtime = Coordinator();
        struct CompletionFlag {
            std::atomic<bool>& finished;
            ~CompletionFlag() { finished = true; }
        } completion{runtime.adminFinished};
        team::TeamApi api(server, token);
        std::string code, error;
        if (!api.RotateCode(id, code, error)) {
            AdminFailure(error);
            return;
        }
        std::lock_guard lock(runtime.mutex);
        runtime.rotatedCode = code;
    });
    return true;
}

void App::TeamStartRender(double startSeconds, double endSeconds) {
    try {
        TeamStartRenderUnguarded(startSeconds, endSeconds);
    } catch (const std::exception& e) {
        LOG_ERROR("team render: exception: %s", e.what());
        FinishFailure(std::string(Tr("팀 렌더 중 오류가 발생했습니다: ")) + e.what());
    }
}

void App::TeamStartRenderUnguarded(double startSeconds, double endSeconds) {
    LOG_INFO("team render: start %.2f-%.2f s", startSeconds, endSeconds);
    CoordinatorRuntime& state = Coordinator();
    if (state.thread.joinable() && state.backgroundFinished.load()) state.thread.join();
    if (!Terminal(TeamRenderState().phase)) return;
    {
        std::lock_guard lock(state.mutex);
        state.status = {};
    }
    state.cancel = false;
    state.startWorker = false;
    state.started = std::chrono::steady_clock::now();
    const bool exportOnly = !options_.teamExportJob.empty();
    if (!exportOnly && !TeamNoticeAccepted()) {
        FinishFailure(Tr("팀 렌더 안내에 동의해야 합니다."));
        return;
    }
    if (!exportOnly && (settings_.team.teamId.empty() || settings_.team.ownerToken.empty())) {
        FinishFailure(Tr("팀을 준비할 수 없습니다."));
        TeamEnsureTeam();
        return;
    }
    // This PC's worker renders for one team only: another team's would never take these segments.
    if (!exportOnly && settings_.team.renderHere && TeamWorkerServesOtherTeam(settings_.team.teamId)) {
        FinishFailure(Tr("이 PC는 다른 팀의 구간을 렌더하고 있습니다. 참여를 중단하거나 이 PC에서 렌더를 끄고 다시 시작해 주세요."));
        return;
    }
    VideoRenderConfig cfg = ActiveVideoConfig();
    cfg.Clamp();
    if (cfg.alpha) {
        FinishFailure(Tr("팀 렌더는 알파 출력 형식을 지원하지 않습니다."));
        return;
    }
    SetPhase(TeamRenderPhase::Preparing);
    const bool studio = screen_ == Screen::Studio && studio_ != nullptr;
    teamRenderFromLobby_ = !studio;
    lobbyVideoRange_[0] = startSeconds;
    lobbyVideoRange_[1] = endSeconds;
    if (!studio) {
        if (selCharacter_ < 0 || selSong_ < 0 || !VideoRendererAvailable(cfg.Renderer())) {
            FinishFailure(Tr("팀 렌더 장면을 준비할 수 없습니다."));
            return;
        }
        teamFileAccessMark_ = FileAccessLog::Mark();
        teamLoadingScene_ = true;
        lobbyVideoRange_[0] = startSeconds;
        lobbyVideoRange_[1] = endSeconds;
        StartLobbyLoad(LoadTarget::OfflineVideo);
        return;
    }
    teamFileAccessMark_ = studioFileAccessMark_;   // set when the project started loading
    TeamCoordinatorSceneLoaded(true, {});
}

void App::TeamCoordinatorSceneLoaded(bool ok, const std::string& error) {
    try {
        TeamCoordinatorSceneLoadedUnguarded(ok, error);
    } catch (const std::exception& e) {
        LOG_ERROR("team render: exception: %s", e.what());
        FinishFailure(std::string(Tr("팀 렌더 중 오류가 발생했습니다: ")) + e.what());
    }
}

void App::TeamCoordinatorSceneLoadedUnguarded(bool ok, const std::string& error) {
    LOG_INFO("team render: scene loaded (ok=%d)", ok ? 1 : 0);
    teamLoadingScene_ = false;
    CoordinatorRuntime& state = Coordinator();
    if (!ok) {
        FinishFailure(error.empty() ? Tr("장면을 불러올 수 없습니다.") : error);
        return;
    }
    if (state.cancel.load()) {   // cancelled while the lobby scene loaded
        UnloadScene();
        screen_ = Screen::Select;
        teamRenderFromLobby_ = false;
        SetPhase(TeamRenderPhase::Cancelled);
        return;
    }
    const bool studio = !teamRenderFromLobby_ && studio_ != nullptr;
    if (!studio && scene_) {
        playTime_ = 0;
        playing_ = false;
        useMotionCamera_ = scene_->camera != nullptr && !options_.freeCamera;
        framesInScene_ = 0;
        screen_ = Screen::Play;
    }
    const VideoRenderConfig cfg = ActiveVideoConfig();
    const int fps = std::max(1, cfg.fps);
    const double duration = studio ? std::max(0.0, (double)studio_->EndFrame() / 30.0)
                                    : scene_ ? (double)scene_->endFrame / std::max(1.0f, scene_->motionFps) : 0.0;
    double start = std::clamp(lobbyVideoRange_[0], 0.0, duration);
    double end = lobbyVideoRange_[1] > start ? std::clamp(lobbyVideoRange_[1], start, duration) : duration;
    if (end <= start) {
        FinishFailure(Tr("렌더 범위가 비어 있습니다."));
        return;
    }
    const int frames = std::max(1, (int)std::floor((end - start) * fps + 1e-6));
    if (!TeamBakeBegin(start, frames, fps, 600)) {
        FinishFailure(Tr("물리 시뮬레이션을 기록할 수 없습니다."));
        return;
    }
    state.manifest = {};
    state.manifest.appVersion = team::BuildId();
    state.manifest.kind = studio ? "studio" : "lobby";
    state.manifest.startSeconds = start;
    state.manifest.fps = fps;
    state.manifest.frameCount = frames;
    state.expectedFrames = frames;
    state.tempDir = TeamCacheRoot() / L"coordinator" / Utf8ToPath(TimestampForFile());
    state.output = OfflineOutputDir(true) / Utf8ToPath("MMDX12_Team_" + TimestampForFile() + ".mp4");
    state.mergeDesc = {};   // the last job's audio must not reach this one
    if (studio) {
        ComputeStudioRenderSize(kVideoResolutions[cfg.resolution].height, studio_->AspectRatio(),
                                state.mergeDesc.width, state.mergeDesc.height);
    } else {
        state.mergeDesc.width = kVideoResolutions[cfg.resolution].width;
        state.mergeDesc.height = kVideoResolutions[cfg.resolution].height;
    }
    state.mergeDesc.fps = (uint32_t)fps;
    state.mergeDesc.videoBitrate = (uint32_t)cfg.bitrateMbps * 1000000u;
    if (studio) {
        if (studio_->hasAudio) state.mergeDesc.audioPath = studio_->audioPath;
        state.mergeDesc.audioStartSeconds = start - studio_->audioOffset;
    } else if (scene_ && scene_->hasAudio && selSong_ >= 0) {
        state.mergeDesc.audioPath = library_.songs[(size_t)selSong_].audioPath;
        state.mergeDesc.audioStartSeconds = start;
    }
    SetPhase(TeamRenderPhase::Baking);
}

void App::TeamCancelRender() {
    CoordinatorRuntime& state = Coordinator();
    {
        // Cancel and Done exclude each other: a finished render keeps its file. Network requests observe the flag;
        // UpdateTeam joins the thread after they return and removes what the cancelled render wrote.
        std::lock_guard lock(state.mutex);
        if (Terminal(state.status.phase)) return;
        state.cancel = true;
    }
    TeamBakeCancel();
}

void App::TeamDismissRender() {
    CoordinatorRuntime& state = Coordinator();
    const TeamRenderPhase phase = TeamRenderState().phase;
    if (phase == TeamRenderPhase::Done || phase == TeamRenderPhase::Failed || phase == TeamRenderPhase::Cancelled) {
        {
            std::lock_guard lock(state.mutex);
            state.status = {};
        }
        if (teamRenderFromLobby_) {
            UnloadScene();
            screen_ = Screen::Select;
        }
        teamRenderFromLobby_ = false;
    }
}

const TeamRenderStatus& App::TeamRenderState() const {
    static thread_local TeamRenderStatus snapshot;
    CoordinatorRuntime& state = Coordinator();
    std::lock_guard lock(state.mutex);
    snapshot = state.status;
    return snapshot;
}

int App::TeamRunMergeCli() {
    const auto directory = options_.teamMerge;
    std::ifstream manifestIn(directory / L"manifest.json", std::ios::binary);
    const std::string manifestText((std::istreambuf_iterator<char>(manifestIn)), std::istreambuf_iterator<char>());
    team::TeamManifest manifest;
    std::string error;
    if (!manifestIn && manifestText.empty()) {
        LOG_ERROR("--team-merge: manifest.json is unavailable");
        return 1;
    }
    if (!team::FromJson(manifestText, manifest, error)) {
        LOG_ERROR("--team-merge: %s", error.c_str());
        return 1;
    }
    VideoRenderConfig cfg;
    uint32_t width = 0;
    uint32_t height = 0;
    int intermediateMbps = 0;
    if (!DeserializeTeamVideoConfig(manifest.video, cfg, width, height, intermediateMbps, error)) {
        LOG_ERROR("--team-merge: %s", error.c_str());
        return 1;
    }
    VideoEncoder::Desc desc;
    desc.width = width;
    desc.height = height;
    desc.fps = (uint32_t)manifest.fps;
    desc.videoBitrate = (uint32_t)cfg.bitrateMbps * 1000000u;
    desc.audioStartSeconds = manifest.startSeconds;
    const auto root = directory / L"root";
    if (manifest.kind == "studio") {
        const std::string projectRel = manifest.scene.value("project", std::string());
        std::ifstream projectIn(root / Utf8ToPath(projectRel), std::ios::binary);
        nlohmann::json project;
        try {
            projectIn >> project;
            if (project.contains("audio") && project["audio"].is_object()) {
                const std::string audioRel = project["audio"].value("path", std::string());
                if (!audioRel.empty()) desc.audioPath = root / Utf8ToPath(audioRel);
                desc.audioStartSeconds = manifest.startSeconds - project["audio"].value("offset", 0.0);
            }
        } catch (...) {
            LOG_ERROR("--team-merge: studio project audio metadata is invalid");
            return 1;
        }
    } else {
        const std::string selectedAudio = manifest.scene.value("songAudio", std::string());
        for (const auto& file : manifest.files) {
            const auto path = Utf8ToPath(file.path);
            const std::string ext = ToLowerAscii(PathToUtf8(path.extension()));
            if (path.filename() == Utf8ToPath(selectedAudio) || ext == ".wav" || ext == ".mp3" || ext == ".flac" ||
                ext == ".ogg" || ext == ".m4a") {
                desc.audioPath = root / path;
                if (path.filename() == Utf8ToPath(selectedAudio)) break;
            }
        }
    }
    std::vector<std::pair<int, std::filesystem::path>> indexed;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory / L"out", ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != L".mp4") continue;
        const std::string name = PathToUtf8(entry.path().filename());
        if (name.rfind("seg_", 0) != 0) continue;
        const size_t dot = name.find('.');
        const std::string indexText = name.substr(4, dot == std::string::npos ? std::string::npos : dot - 4);
        if (indexText == "all") continue;
        indexed.emplace_back(std::atoi(indexText.c_str()), entry.path());
    }
    std::sort(indexed.begin(), indexed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::filesystem::path> segments;
    for (const auto& item : indexed) segments.push_back(item.second);
    if (segments.empty()) {
        LOG_ERROR("--team-merge: no segment files were found");
        return 1;
    }
    std::atomic<float> progress{0.0f};
    std::atomic<bool> cancel{false};
    const auto output = directory / L"out" / L"merged.mp4";
    if (!MergeVideoSegments(segments, output, desc, manifest.frameCount, &progress, &cancel, error)) {
        LOG_ERROR("--team-merge: %s", error.c_str());
        return 1;
    }
    return 0;
}

void App::UpdateTeam() {
    // A team step must never take the app down: an exception (filesystem, JSON) fails the render with its message.
    try {
        UpdateTeamUnguarded();
    } catch (const std::exception& e) {
        LOG_ERROR("team render: exception: %s", e.what());
        FinishFailure(std::string(Tr("팀 렌더 중 오류가 발생했습니다: ")) + e.what());
    }
}

void App::UpdateTeamUnguarded() {
    CoordinatorRuntime& state = Coordinator();
    if (state.snapshotThread.joinable() && state.snapshotFinished.load()) state.snapshotThread.join();
    {
        // Credentials are handed back from the worker thread and persisted only on the app thread.
        // TeamWorkerStart fills this slot after a successful join.
        team::WorkerJoined joined;
        if (TeamWorkerTakeJoined(joined)) {
            settings_.team.workerTeamId = joined.teamId;
            settings_.team.workerId = joined.workerId;
            settings_.team.workerToken = joined.workerToken;
            settings_.Save(settingsPath_);
        }
    }
    if (state.thread.joinable() && state.backgroundFinished.load()) {
        state.thread.join();
        state.backgroundFinished = false;
        if (state.cancel.load()) {
            std::error_code ec;
            std::filesystem::remove(state.output, ec);
            std::filesystem::remove_all(state.tempDir, ec);
        }
    }
    if (state.adminThread.joinable() && state.adminFinished.load()) {
        state.adminThread.join();
        state.adminFinished = false;
        std::lock_guard lock(state.mutex);
        if (!state.createdTeamId.empty()) {
            settings_.team.teamId = state.createdTeamId;
            settings_.team.ownerToken = state.createdOwnerToken;
            settings_.team.joinCode = state.createdJoinCode;
            state.createdTeamId.clear();
            state.createdOwnerToken.clear();
            state.createdJoinCode.clear();
            settings_.Save(settingsPath_);
        }
        if (!state.rotatedCode.empty()) {
            settings_.team.joinCode = state.rotatedCode;
            state.rotatedCode.clear();
            settings_.Save(settingsPath_);
        }
    }
    // A cancelled load whose Loading screen was left never reports back.
    if (teamLoadingScene_ && state.cancel.load() && screen_ != Screen::Loading) teamLoadingScene_ = false;
    if ((teamDialogOpen_ || TeamRenderState().phase != TeamRenderPhase::Idle) &&
        !settings_.team.teamId.empty() && !settings_.team.ownerToken.empty() && !state.snapshotThread.joinable() &&
        std::chrono::steady_clock::now() >= state.nextSnapshot) {
        const std::string server = settings_.team.server;
        const std::string teamId = settings_.team.teamId;
        const std::string token = settings_.team.ownerToken;
        const VideoRenderConfig cfg = ActiveVideoConfig();
        const bool dxr = cfg.Renderer() != VideoRenderer::Raster;
        const bool dlss = EffectiveVideoDlss(cfg) != 0;
        state.snapshotFinished = false;
        state.nextSnapshot = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        state.snapshotThread = std::thread([server, teamId, token, dxr, dlss] {
            CoordinatorRuntime& runtime = Coordinator();
            team::TeamApi api(server, token);
            team::TeamSnapshot snapshot;
            std::string error;
            if (api.GetTeam(teamId, snapshot, error)) {
                std::vector<TeamWorkerInfo> workers;
                if (snapshot.workers.is_array()) {
                    for (const auto& worker : snapshot.workers) {
                        const auto caps = team::Get(worker, "caps", nlohmann::json::object());
                        TeamWorkerInfo info;
                        info.name = team::Get(worker, "name", std::string());
                        info.gpu = team::Get(worker, "gpu", std::string());
                        info.online = team::Get(worker, "state", std::string()) != "offline";
                        info.busy = !team::Get(worker, "jobId", std::string()).empty();
                        info.compatible = team::Get(worker, "appVersion", std::string()) == team::BuildId() &&
                            (!dxr || team::Get(caps, "dxr", false)) && (!dlss || team::Get(caps, "dlss", false));
                        workers.push_back(std::move(info));
                    }
                }
                std::lock_guard lock(runtime.mutex);
                runtime.status.workers = std::move(workers);
            }
            runtime.snapshotFinished = true;
        });
    }
    if (TeamRenderState().phase == TeamRenderPhase::Baking) {
        // Most of the frame: the scene is not drawn during the bake (RenderFrame), the dialog stays responsive.
        if (TeamBakeStep(0.08)) {
            SetPhase(TeamRenderPhase::Hashing);
            const VideoRenderConfig cfg = ActiveVideoConfig();
            teamSnapshotDir_.clear();
            auto toJobPath = [&](const std::filesystem::path& path) { return TeamJobPath(path); };
            nlohmann::json scene;
            std::vector<std::filesystem::path> extra;
            if (!TeamDescribeScene(toJobPath, scene, extra)) {
                FinishFailure(Tr("장면 정보를 직렬화할 수 없습니다."));
                return;
            }
            if (teamRenderFromLobby_ && selSong_ >= 0) extra.push_back(library_.songs[(size_t)selSong_].audioPath);
            state.manifest.scene = std::move(scene);
            const uint32_t w = state.mergeDesc.width;
            const uint32_t h = state.mergeDesc.height;
            const int intermediateMbps = std::clamp(2 * cfg.bitrateMbps, 40, 200);
            state.manifest.video = SerializeTeamVideoConfig(cfg, w, h, intermediateMbps);
            // Render inputs (docs/dev/team-render.md "Render inputs"). Three sources, because the access log alone
            // misses what this PC loaded before the scene did and keeps (a compiled pack shader is never read again):
            // 1. what the scene read since it started loading (FileAccessLog),
            // 2. every path the scene / settings name (studio project fields, ini values), folders sent whole,
            // 3. state this PC keeps across scenes: every installed and stage-bundled shader pack, whole (its
            //    registry is then the same on every worker), and the selected color LUT.
            std::vector<std::filesystem::path> accessed = FileAccessLog::Since(teamFileAccessMark_);
            // Studio: the worker opens the snapshot (scene/scene.mmdxproj + its motions, written from what is open
            // now), never the project file the studio loaded or the motion files next to it. Those were read at load
            // time, so the access log has them: leave them out (they doubled every motion in the job).
            if (!teamSnapshotDir_.empty() && studio_ && !studio_->projectPath.empty()) {
                const std::filesystem::path proj = studio_->projectPath;
                const std::wstring stem = proj.stem().wstring();
                std::set<std::filesystem::path> replaced{proj.lexically_normal()};
                std::error_code dirError;
                for (const auto& entry : std::filesystem::directory_iterator(teamSnapshotDir_, dirError)) {
                    const std::wstring name = entry.path().filename().wstring();
                    if (name.rfind(L"scene", 0) == 0)
                        replaced.insert((proj.parent_path() / (stem + name.substr(5))).lexically_normal());
                }
                const size_t before = accessed.size();
                accessed.erase(std::remove_if(accessed.begin(), accessed.end(),
                                              [&](const std::filesystem::path& p) {
                                                  return replaced.count(p.lexically_normal()) != 0;
                                              }),
                               accessed.end());
                LOG_INFO("team render: %zu project files replaced by the snapshot left out", before - accessed.size());
            }
            std::vector<std::filesystem::path> named = std::move(extra);
            nlohmann::json packStates = nlohmann::json::object();
            const auto statusName = [](PackStatus st) {
                switch (st) {
                case PackStatus::Ready: return "ready";
                case PackStatus::Compiled: return "compiled";
                case PackStatus::CompileError: return "compileError";
                case PackStatus::Incompatible: return "incompatible";
                case PackStatus::InvalidManifest: return "invalidManifest";
                case PackStatus::Duplicate: return "duplicate";
                case PackStatus::Revoked: return "revoked";
                }
                return "unknown";
            };
            // Only the packs this scene uses travel (and are checked on the worker): its effect and world stacks
            // (every entry of the timeline, keyed on or off), the surface packs of its models, and the packs the
            // loaded stages bundle (all of a stage's packs are wired to its materials / sockets / screens).
            std::set<std::string> usedPacks;
            std::set<std::string> usedStages;
            // What the host sees in the send list: folders (or single files) that make one item each. A file goes
            // to the deepest root holding it (a stage's pack shows as the pack, not the stage).
            struct ItemRoot {
                std::string path;   // lower-case, normalized
                TeamRenderStatus::SendItem item;
            };
            std::vector<ItemRoot> itemRoots;
            const std::string projectName = studio_ ? PathToUtf8(studio_->projectPath.stem()) : std::string();
            const auto addRoot = [&](const std::filesystem::path& path, const char* kind, const std::string& name) {
                if (path.empty()) return;
                std::error_code rootEc;
                const std::filesystem::path abs = std::filesystem::absolute(path, rootEc).lexically_normal();
                std::string key = ToLowerAscii(PathToUtf8(abs));
                while (!key.empty() && (key.back() == '\\' || key.back() == '/')) key.pop_back();
                // A model straight in the library root would claim the whole library.
                const std::string lib = ToLowerAscii(PathToUtf8(ResolveLibraryPath().lexically_normal()));
                if (key.empty() || key == lib || key.size() <= 3) return;
                TeamRenderStatus::SendItem item;
                item.kind = kind;
                item.name = name.empty() ? PathToUtf8(abs.filename()) : name;
                itemRoots.push_back({std::move(key), std::move(item)});
            };
            const auto usePack = [&](const std::string& id) {
                if (!id.empty()) usedPacks.insert(id);
            };
            if (studio_) {
                for (const studio::StudioEffect& e : studio_->effects) usePack(e.entry.pack);
                for (const studio::StudioWorld& w : studio_->worlds) usePack(w.fx.entry.pack);
                for (const auto& m : studio_->models) {
                    if (!m) continue;
                    usePack(m->shader.pack);
                    if (m->gpu) usePack(m->gpu->ShaderPackId());
                }
                for (const studio::StudioStage& st : studio_->stages)
                    if (st.manifest) usedStages.insert(st.manifest->id);
            } else {
                for (const EffectStackEntry& e : settings_.effectStack) usePack(e.pack);
                for (const EffectStackEntry& e : settings_.worldStack) usePack(e.pack);
                std::set<std::string> drawn;
                CollectFrameActivePacks(drawn);
                for (const std::string& id : drawn) usePack(id);
                if (scene_ && scene_->stage && scene_->stage->Manifest()) usedStages.insert(scene_->stage->Manifest()->id);
            }
            const auto stageUsed = [&](const std::string& id) {
                for (const std::string& st : usedStages)
                    if (id.rfind("stage:" + st + "/", 0) == 0) return true;
                return false;
            };
            size_t sentPacks = 0, skippedPacks = 0;
            std::vector<std::string> unusedPackDirs;   // lower-case with a trailing separator
            const auto keepBack = [&](const std::filesystem::path& dir) {
                std::string key = ToLowerAscii(PathToUtf8(dir.lexically_normal()));
                while (!key.empty() && (key.back() == '\\' || key.back() == '/')) key.pop_back();
                if (!key.empty()) unusedPackDirs.push_back(key + '\\');
                ++skippedPacks;
            };
            for (const ShaderPack& pack : ShaderPacks().Packs()) {
                if (!usedPacks.count(pack.id)) {
                    if (pack.source != PackSource::BuiltIn) keepBack(pack.dir);
                    continue;
                }
                packStates[pack.id] = statusName(pack.status);
                if (pack.source != PackSource::BuiltIn) {
                    named.push_back(pack.dir);
                    addRoot(pack.dir, "pack", pack.name.Get(PackLanguage()));
                    ++sentPacks;
                }
            }
            for (const ShaderPack& pack : ShaderPacks().StagePacks()) {
                if (!usedPacks.count(pack.id) && !stageUsed(pack.id)) {
                    keepBack(pack.dir);
                    continue;
                }
                packStates[pack.id] = statusName(pack.status);
                named.push_back(pack.dir);
                addRoot(pack.dir, "pack", pack.name.Get(PackLanguage()));
                ++sentPacks;
            }
            LOG_INFO("team render: %zu shader packs used by the scene go with the job, %zu unused ones stay here",
                     sentPacks, skippedPacks);
            // A registry rescan (a pack edited while the scene is open) puts every installed pack into the access log.
            std::erase_if(accessed, [&](const std::filesystem::path& p) {
                const std::string key = ToLowerAscii(PathToUtf8(p.lexically_normal()));
                return std::any_of(unusedPackDirs.begin(), unusedPackDirs.end(),
                                   [&](const std::string& dir) { return key.rfind(dir, 0) == 0; });
            });
            if (studio_) {
                for (const auto& m : studio_->models) {
                    if (!m || m->path.empty()) continue;
                    if (m->kind == studio::ModelKind::Stage || m->stageUid != 0) {
                        if (m->stageUid == 0) addRoot(m->path.parent_path(), "stage", m->name);
                        continue;   // a stage's parts show as the stage
                    }
                    const char* kind = m->kind == studio::ModelKind::Prop     ? "prop"
                                       : m->kind == studio::ModelKind::Effect ? "effect"
                                                                              : "character";
                    addRoot(m->path.parent_path(), kind, m->name);
                }
                for (const studio::StudioStage& st : studio_->stages)
                    if (st.manifest)
                        addRoot(st.manifestPath.parent_path(), "stage",
                                st.manifest->name.Empty() ? st.manifest->id : st.manifest->name.Get(PackLanguage()));
                addRoot(studio_->audioPath, "audio", PathToUtf8(studio_->audioPath.stem()));
            }
            for (const ColorLutEntry& lut : luts_)
                if (lut.id == settings_.colorLut && !lut.file.empty()) named.push_back(lut.file);
            // The settings copy holds only what this scene uses: another character's or an unused pack's texture
            // folder would otherwise travel with the job.
            AppSettings forJob = settings_;
            {
                std::set<std::string> ids;
                if (studio_) {
                    for (const auto& m : studio_->models)
                        if (m) ids.insert(m->libraryId);
                } else if (scene_) {
                    ids.insert(scene_->characterId);
                    ids.insert(scene_->stageId);
                    for (const auto& ex : scene_->extras) ids.insert(ex.characterId);
                }
                const auto unused = [&](const auto& kv) { return ids.count(kv.first) == 0; };
                std::erase_if(forJob.characterShaders, unused);
                std::erase_if(forJob.characterMmes, unused);
                std::erase_if(forJob.stageMmes, unused);
                std::erase_if(forJob.characterMaterials, unused);
                for (auto& [id, choice] : forJob.characterShaders) choice.remembered.clear();
                std::erase_if(forJob.packTextureFolders,
                              [&](const auto& kv) { return usedPacks.count(kv.first) == 0; });
            }
            std::vector<std::filesystem::path> referenced;
            std::string snapshotError;
            const std::string snapshot = forJob.SnapshotForTeam(toJobPath, &referenced, &snapshotError);
            if (snapshot.empty()) {
                LOG_ERROR("team render: %s", snapshotError.c_str());
                FinishFailure(Tr("이 PC에만 있는 경로를 쓰는 설정이 있습니다: ") + snapshotError);
                return;
            }
            for (auto& path : referenced) named.push_back(std::move(path));
            // Folders go whole; a worker treats a file absent inside one as absent here too.
            std::vector<std::filesystem::path> inputs;
            state.manifest.wholeDirs.clear();
            for (const auto& path : named) {
                std::error_code dirEc;
                if (std::filesystem::is_directory(path, dirEc)) {
                    std::string folderError;
                    if (!team::AddFolderFiles(path, inputs, folderError)) {
                        FinishFailure(std::string(Tr("장면 폴더를 다 읽을 수 없습니다: ")) + folderError);
                        return;
                    }
                    const std::string job = toJobPath(std::filesystem::absolute(path, dirEc).lexically_normal());
                    if (!job.empty()) state.manifest.wholeDirs.push_back(job);
                } else {
                    inputs.push_back(path);
                }
            }
            state.manifest.packs = std::move(packStates);
            state.manifest.absent =
                team::AbsentJobPaths(accessed, ResolveLibraryPath(), ContentDir(), ExecutableDir());
            state.manifest.components = nlohmann::json::object();
            {
                // Runtime DLLs that shape the frame: a worker with another build of them would render differently.
                // DXC compiles every shader (copied from the local Windows SDK at build time, so it can differ per
                // PC); the DLSS runtime the video uses denoises / resolves every frame.
                std::vector<const wchar_t*> dlls = {L"dxcompiler.dll", L"dxil.dll"};
                const int dlss = EffectiveVideoDlss(cfg);
                if (dlss == 1) dlls.push_back(L"nvngx_dlss.dll");
                if (dlss == 2) dlls.push_back(L"nvngx_dlssd.dll");
                for (const wchar_t* dll : dlls) {
                    const std::string sha = net::Sha256OfFile(ExecutableDir() / dll, nullptr);
                    if (!sha.empty()) state.manifest.components[PathToUtf8(dll)] = sha;
                }
            }
            std::vector<team::FileEntry> files = team::CollectFiles(accessed, inputs,
                ResolveLibraryPath(), ContentDir(), ExecutableDir());
            // The studio snapshot sits in a temp folder of this PC: the job holds it as "scene/" (the paths the
            // snapshot project names were rewritten the same way, TeamDescribeScene / TeamJobPath).
            if (!teamSnapshotDir_.empty()) {
                for (auto& file : files) file.jobPath = TeamJobPath(file.abs);
            }
            // The app's per-user caches (%LOCALAPPDATA%\MMDX12: thumbnails...) are UI data, never scene input: they
            // would also put a local user path into the job.
            if (const wchar_t* local = _wgetenv(L"LOCALAPPDATA")) {
                const std::string cacheDir =
                    ToLowerAscii(PathToUtf8((std::filesystem::path(local) / L"MMDX12").lexically_normal())) + "\\";
                std::erase_if(files, [&](const team::FileEntry& f) {
                    return ToLowerAscii(PathToUtf8(f.abs.lexically_normal())).rfind(cacheDir, 0) == 0;
                });
            }
            state.manifest.resolved = nlohmann::json::object();
            if (teamRenderFromLobby_) {
                std::set<std::string> shipped;
                for (const auto& f : files) shipped.insert(ToLowerAscii(f.jobPath));
                state.manifest.resolved = TeamResolvedLobbyAssets(state.manifest.scene, toJobPath, shipped);
            }
            std::error_code ec;
            std::filesystem::create_directories(state.tempDir / L"physics", ec);
            for (const PhysicsTrack& track : TeamBakeChunks()) {
                std::string bytes;
                if (!WritePhysicsTrack(track, bytes)) {
                    FinishFailure(Tr("물리 트랙을 저장할 수 없습니다."));
                    return;
                }
                const auto path = state.tempDir / L"physics" / Utf8ToPath(std::to_string(track.start) + ".bin");
                if (!WriteText(path, bytes)) {
                    FinishFailure(Tr("물리 트랙을 저장할 수 없습니다."));
                    return;
                }
                state.manifest.physics.push_back({track.start, track.end, {}});
                files.push_back({path, "physics/" + std::to_string(track.start) + ".bin", {}, (uint64_t)bytes.size()});
            }
            const auto settingsFile = state.tempDir / L"settings.ini";
            if (!WriteText(settingsFile, snapshot)) {
                FinishFailure(Tr("팀 렌더 설정을 저장할 수 없습니다."));
                return;
            }
            files.push_back({settingsFile, "settings.ini", {}, (uint64_t)snapshot.size()});
            state.segmentFiles.clear();
            const std::string serverUrl = settings_.team.server;
            const std::string ownerTeamId = settings_.team.teamId;
            const std::string ownerToken = settings_.team.ownerToken;
            const bool runWorkerHere = settings_.team.renderHere;
            const bool autoConfirm = options_.teamRender || teamAutoConfirm_;
            teamAutoConfirm_ = false;
            const bool requiresDlss = EffectiveVideoDlss(cfg) != 0;
            const bool requiresDxr = cfg.Renderer() != VideoRenderer::Raster;
            const std::filesystem::path exportDir = options_.teamExportJob;
            state.bytesDone = 0;
            state.filesDone = 0;
            state.filesTotal = 0;
            // The hashing pass counts every file's size: read them now, so the total is the whole pass (scene files
            // carry no size until they are hashed).
            uint64_t totalBytes = 0;
            for (auto& file : files) {
                std::error_code sizeError;
                if (file.size == 0) file.size = std::filesystem::file_size(file.abs, sizeError);
                if (sizeError) file.size = 0;
                totalBytes += file.size;
            }
            state.bytesTotal = totalBytes;
            if (state.thread.joinable()) state.thread.join();   // a finished render not yet reaped
            state.backgroundFinished = false;
            state.thread = std::thread([this, files = std::move(files), cfg, serverUrl, ownerTeamId, ownerToken,
                                        runWorkerHere, requiresDlss, requiresDxr, exportDir,
                                        autoConfirm, itemRoots = std::move(itemRoots), projectName]() mutable {
                CoordinatorRuntime& runtime = Coordinator();
                struct CompletionFlag {
                    std::atomic<bool>& finished;
                    ~CompletionFlag() { finished = true; }
                } completion{runtime.backgroundFinished};
                try {
                team::TeamHashCache hashes;
                std::string error;
                if (!team::HashFiles(files, hashes, &runtime.bytesDone, &runtime.cancel, error)) {
                    FinishFailure(error);
                    return;
                }
                SetPhase(TeamRenderPhase::Uploading);
                runtime.manifest.files.clear();
                for (const auto& file : files) {
                    if (file.jobPath.rfind("physics/", 0) == 0) continue;
                    if (file.jobPath == "settings.ini") continue;
                    runtime.manifest.files.push_back({file.jobPath, file.sha, file.size});
                }
                for (const auto& file : files) {
                    if (file.jobPath == "settings.ini") {
                        runtime.manifest.settings = file.sha;
                    } else if (file.jobPath.rfind("physics/", 0) == 0) {
                        const std::string name = std::filesystem::path(file.jobPath).stem().string();
                        const int chunkStart = std::atoi(name.c_str());
                        for (auto& physics : runtime.manifest.physics) {
                            if (physics.start == chunkStart) physics.sha = file.sha;
                        }
                    }
                }
                if (!exportDir.empty()) {
                    std::error_code ec;
                    const auto root = exportDir / L"root";
                    const auto settingsPath = exportDir / L"settings.ini";
                    std::filesystem::create_directories(root, ec);
                    for (const auto& file : files) {
                        std::filesystem::path dest;
                        if (file.jobPath == "settings.ini") {
                            dest = settingsPath;
                        } else if (file.jobPath.rfind("physics/", 0) == 0) {
                            const auto physics = std::find_if(runtime.manifest.physics.begin(), runtime.manifest.physics.end(),
                                [&](const auto& chunk) {
                                    return file.jobPath == "physics/" + std::to_string(chunk.start) + ".bin";
                                });
                            if (physics == runtime.manifest.physics.end()) continue;
                            dest = root / L"physics" / Utf8ToPath(physics->sha + ".bin");
                        } else {
                            dest = root / Utf8ToPath(file.jobPath);
                        }
                        std::filesystem::create_directories(dest.parent_path(), ec);
                        std::filesystem::copy_file(file.abs, dest, std::filesystem::copy_options::overwrite_existing, ec);
                        if (ec) break;
                    }
                    const auto manifestPath = exportDir / L"manifest.json";
                    if (ec || !WriteText(manifestPath, team::ToJson(runtime.manifest))) {
                        FinishFailure(Tr("작업 내보내기 파일을 쓸 수 없습니다."));
                        return;
                    }
                    const auto segmentDir = exportDir / L"segments";
                    const auto outputDir = exportDir / L"out";
                    std::filesystem::create_directories(segmentDir, ec);
                    std::filesystem::create_directories(outputDir, ec);
                    const auto makeJson = [&](int start, int end, int preroll, const std::string& name) {
                        const auto output = outputDir / Utf8ToPath(name);
                        return nlohmann::json{{"manifest", PathToUtf8(manifestPath)}, {"root", PathToUtf8(root)},
                            {"settings", PathToUtf8(settingsPath)}, {"start", start}, {"end", end},
                            {"preroll", preroll}, {"output", PathToUtf8(output)},
                            {"resultFile", PathToUtf8(output) + ".json"}};
                    };
                    const auto plans = team::PlanSegments(runtime.manifest.frameCount, 2, runtime.manifest.fps,
                                                          RendererName(cfg), cfg.RtgiActive());
                    bool written = true;
                    for (const auto& plan : plans) {
                        const std::string name = "seg_" + std::to_string(plan.index) + ".mp4";
                        written = WriteText(segmentDir / Utf8ToPath(std::to_string(plan.index) + ".json"),
                                            makeJson(plan.start, plan.end, plan.preroll, name).dump(2)) && written;
                    }
                    written = WriteText(segmentDir / L"all.json",
                                        makeJson(0, runtime.manifest.frameCount, 0, "seg_all.mp4").dump(2)) && written;
                    if (!written) {
                        FinishFailure(Tr("작업 내보내기 파일을 쓸 수 없습니다."));
                        return;
                    }
                    {
                        std::lock_guard lock(runtime.mutex);
                        runtime.status.phase = TeamRenderPhase::Done;
                        runtime.status.progress = 1.0f;
                    }
                    teamExitCode_ = 0;
                    return;
                }
                // The host sees what this render sends before anything leaves the PC (the data notice is accepted
                // once; the size and the files differ per render). CLI and MCP runs carry their own consent.
                if (!autoConfirm) {
                    team::TeamApi probe(serverUrl, ownerToken);
                    probe.SetTeamId(ownerTeamId);
                    std::vector<const team::FileEntry*> need;
                    if (!team::MissingBlobs(probe, ownerTeamId, files, need, error)) {
                        if (!runtime.cancel.load()) FinishFailure(error);
                        return;
                    }
                    TeamRenderStatus::Send send;
                    std::set<std::string> seen, needed;
                    for (const team::FileEntry* f : need) {
                        needed.insert(f->sha);
                        ++send.files;
                        send.bytes += f->size;
                    }
                    for (const auto& f : files) {
                        if (needed.count(f.sha) || !seen.insert(f.sha).second) continue;
                        ++send.skipFiles;
                        send.skipBytes += f.size;
                    }
                    // By item: the deepest root holding the file, else the snapshot's own names, else its folder.
                    std::vector<TeamRenderStatus::SendItem> items;
                    std::map<std::pair<std::string, std::string>, size_t> itemIndex;
                    std::set<std::string> countedSend;
                    for (const auto& f : files) {
                        TeamRenderStatus::SendItem key;
                        const std::string abs = ToLowerAscii(PathToUtf8(f.abs.lexically_normal()));
                        size_t best = 0;
                        for (const ItemRoot& r : itemRoots) {
                            const bool inside = abs == r.path || (abs.size() > r.path.size() &&
                                                                  abs.compare(0, r.path.size(), r.path) == 0 &&
                                                                  (abs[r.path.size()] == '\\' || abs[r.path.size()] == '/'));
                            if (inside && r.path.size() > best) {
                                best = r.path.size();
                                key = r.item;
                            }
                        }
                        if (key.kind.empty()) {
                            const std::string file = PathToUtf8(f.abs.filename());
                            const std::string stem = PathToUtf8(f.abs.stem());
                            if (f.jobPath.rfind("physics/", 0) == 0) {
                                key.kind = "physics";
                            } else if (f.jobPath == "settings.ini") {
                                key.kind = "settings";
                            } else if (f.jobPath.rfind("scene/", 0) == 0 && f.abs.extension() == L".mmdxproj") {
                                key.kind = "project";
                                key.name = projectName;
                            } else if (f.jobPath.rfind("scene/", 0) == 0 && stem.rfind("scene - ", 0) == 0) {
                                key.name = stem.substr(8);
                                key.kind = key.name == "camera" ? "camera" : "motion";
                                if (key.kind == "camera") key.name.clear();
                            } else {
                                key.kind = "other";
                                key.name = PathToUtf8(f.abs.parent_path().filename());
                            }
                        }
                        auto [it, added] = itemIndex.try_emplace({key.kind, key.name}, items.size());
                        if (added) items.push_back(key);
                        TeamRenderStatus::SendItem& item = items[it->second];
                        ++item.files;
                        item.bytes += f.size;
                        if (needed.count(f.sha) && countedSend.insert(f.sha).second) item.sendBytes += f.size;
                    }
                    static const char* kOrder[] = {"character", "prop", "effect", "stage", "pack", "motion",
                                                   "camera", "audio", "project", "settings", "physics", "other"};
                    const auto rank = [](const std::string& kind) {
                        for (int i = 0; i < (int)std::size(kOrder); ++i)
                            if (kind == kOrder[i]) return i;
                        return (int)std::size(kOrder);
                    };
                    std::stable_sort(items.begin(), items.end(), [&](const auto& x, const auto& y) {
                        if (rank(x.kind) != rank(y.kind)) return rank(x.kind) < rank(y.kind);
                        return x.bytes > y.bytes;
                    });
                    runtime.sendConfirmed = false;
                    {
                        std::lock_guard lock(runtime.mutex);
                        runtime.status.send = send;
                        runtime.status.items = std::move(items);
                    }
                    SetPhase(TeamRenderPhase::Confirming);
                    while (!runtime.cancel.load() && !runtime.sendConfirmed.load())
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    if (runtime.cancel.load()) return;
                    LOG_INFO("team render: host confirmed sending %d files (%.1f MB)", send.files,
                             send.bytes / 1048576.0);
                }
                SetPhase(TeamRenderPhase::Verifying);
                if (!PreflightJob(runtime.manifest, files, runtime.tempDir / L"preflight", runtime.cancel, error)) {
                    if (!runtime.cancel.load()) FinishFailure(Tr("이 PC에서 작업을 확인하지 못했습니다: ") + error);
                    return;
                }
                SetPhase(TeamRenderPhase::Uploading);
                const std::string teamId = ownerTeamId;
                team::TeamApi api(serverUrl, ownerToken);
                api.SetTeamId(teamId);
                if (!team::UploadMissing(api, teamId, files, &runtime.bytesDone, &runtime.bytesTotal,
                                         &runtime.cancel, error, &runtime.filesDone, &runtime.filesTotal)) {
                    if (!runtime.cancel.load()) FinishFailure(error);
                    return;
                }
                const std::string manifestText = team::ToJson(runtime.manifest);
                const auto manifestPath = runtime.tempDir / L"manifest.json";
                if (!WriteText(manifestPath, manifestText)) {
                    FinishFailure(Tr("팀 매니페스트를 저장할 수 없습니다."));
                    return;
                }
                const std::string manifestSha = net::Sha256OfFile(manifestPath, nullptr);
                if (!api.PutBlob(teamId, manifestSha, manifestPath, nullptr, &runtime.cancel, error)) {
                    FinishFailure(error);
                    return;
                }
                team::TeamSnapshot teamSnapshot;
                if (!api.GetTeam(teamId, teamSnapshot, error)) {
                    FinishFailure(error);
                    return;
                }
                int workers = 1;
                if (teamSnapshot.workers.is_array()) {
                    workers = 0;
                    for (const auto& worker : teamSnapshot.workers) {
                        const auto caps = team::Get(worker, "caps", nlohmann::json::object());
                        const bool online = team::Get(worker, "state", std::string()) != "offline";
                        const bool compatible = team::Get(worker, "appVersion", std::string()) == team::BuildId() &&
                            (!requiresDxr || team::Get(caps, "dxr", false)) && (!requiresDlss || team::Get(caps, "dlss", false));
                        if (online && compatible) ++workers;
                    }
                    workers = std::max(1, workers);
                }
                const auto plans = team::PlanSegments(runtime.manifest.frameCount, workers, runtime.manifest.fps,
                                                      RendererName(cfg), cfg.RtgiActive());
                std::vector<team::Segment> segments;
                for (const auto& plan : plans) segments.push_back({plan.index, plan.start, plan.end, plan.preroll});
                team::Caps required;
                required.dxr = requiresDxr;
                required.dlss = requiresDlss;
                if (!api.CreateJob(teamId, manifestSha, team::BuildId(), required, segments, runtime.jobId, error)) {
                    FinishFailure(error);
                    return;
                }
                {
                    std::lock_guard lock(runtime.mutex);
                    runtime.status.segments.clear();
                    for (const auto& plan : plans) {
                        runtime.status.segments.push_back({plan.index, plan.start, plan.end, "pending", {}, 0.0f});
                    }
                    runtime.segmentFiles.assign(plans.size(), {});
                    runtime.startWorker = runWorkerHere;
                }
                SetPhase(TeamRenderPhase::Rendering);
                team::TeamBlobCache blobCache;
                while (!runtime.cancel.load()) {
                    team::JobSnapshot job;
                    if (!api.GetJob(teamId, runtime.jobId, job, error)) {
                        FinishFailure(error);
                        return;
                    }
                    team::TeamSnapshot liveTeam;
                    if (!api.GetTeam(teamId, liveTeam, error)) {
                        FinishFailure(error);
                        return;
                    }
                    bool allDone = true;
                    std::unordered_map<std::string, std::string> workerNames;
                    std::vector<TeamWorkerInfo> workerStates;
                    if (liveTeam.workers.is_array()) {
                        for (const auto& worker : liveTeam.workers) {
                            const std::string id = team::Get(worker, "workerId", std::string());
                            workerNames[id] = team::Get(worker, "name", std::string());
                            TeamWorkerInfo info;
                            info.name = team::Get(worker, "name", std::string());
                            info.gpu = team::Get(worker, "gpu", std::string());
                            info.online = team::Get(worker, "state", std::string()) != "offline";
                            info.busy = !team::Get(worker, "jobId", std::string()).empty();
                            const auto caps = team::Get(worker, "caps", nlohmann::json::object());
                            info.compatible = team::Get(worker, "appVersion", std::string()) == team::BuildId() &&
                                (!requiresDxr || team::Get(caps, "dxr", false)) && (!requiresDlss || team::Get(caps, "dlss", false));
                            workerStates.push_back(std::move(info));
                        }
                    }
                    for (const auto& segment : job.segments) {
                        const int index = team::Get(segment, "index", -1);
                        if (index < 0 || (size_t)index >= runtime.segmentFiles.size()) continue;
                        const std::string phase = team::Get(segment, "state", std::string("pending"));
                        const std::string workerId = team::Get(segment, "workerId", std::string());
                        {
                            std::lock_guard lock(runtime.mutex);
                            runtime.status.workers = workerStates;
                            TeamSegmentStatus& status = runtime.status.segments[(size_t)index];
                            status.state = phase;
                            status.workerName = workerNames[workerId];
                            status.progress = team::Get(segment, "progress", 0.0f);
                            int complete = 0;
                            for (const auto& current : runtime.status.segments)
                                if (current.state == "done") ++complete;
                            runtime.status.progress = runtime.status.segments.empty() ? 0.0f
                                : (float)complete / (float)runtime.status.segments.size();
                        }
                        if (phase == "failed") {
                            FinishFailure(team::Get(segment, "error", std::string("segment failed")));
                            return;
                        }
                        if (phase != "done") {
                            allDone = false;
                            continue;
                        }
                        if (!runtime.segmentFiles[(size_t)index].empty()) continue;
                        const auto result = team::Get(segment, "result", nlohmann::json::object());
                        const std::string sha = team::Get(result, "sha", std::string());
                        const uint64_t size = team::Get(result, "size", uint64_t{0});
                        const auto resultPath = runtime.tempDir / L"segments" / Utf8ToPath(std::to_string(index) + ".mp4");
                        // Not counted in bytesDone: that is the send (the dialog keeps showing what was uploaded).
                        std::atomic<uint64_t> fetched{0};
                        if (!blobCache.Fetch(api, sha, size, &fetched, &runtime.cancel, error)) {
                            FinishFailure(error);
                            return;
                        }
                        std::error_code ec;
                        std::filesystem::create_directories(resultPath.parent_path(), ec);
                        std::filesystem::create_hard_link(blobCache.PathOf(sha), resultPath, ec);
                        if (ec) {
                            ec.clear();
                            std::filesystem::copy_file(blobCache.PathOf(sha), resultPath,
                                std::filesystem::copy_options::overwrite_existing, ec);
                        }
                        if (ec) {
                            FinishFailure("could not materialize segment result");
                            return;
                        }
                        runtime.segmentFiles[(size_t)index] = resultPath;
                    }
                    if (job.state == "failed") {
                        FinishFailure(Tr("팀 작업이 실패했습니다."));
                        return;
                    }
                    if (allDone || job.state == "done") break;
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                }
                if (runtime.cancel.load()) {
                    api.CancelJob(teamId, runtime.jobId, error);
                    api.DeleteJob(teamId, runtime.jobId, error);
                    std::error_code ec;
                    std::filesystem::remove(runtime.output, ec);
                    std::filesystem::remove_all(runtime.tempDir, ec);
                    std::lock_guard lock(runtime.mutex);
                    runtime.status.phase = TeamRenderPhase::Cancelled;
                    return;
                }
                SetPhase(TeamRenderPhase::Merging);
                if (!MergeVideoSegments(runtime.segmentFiles, runtime.output, runtime.mergeDesc,
                                        runtime.expectedFrames, &runtime.mergeProgress, &runtime.cancel, error)) {
                    std::error_code ec;
                    std::filesystem::remove(runtime.output, ec);
                    std::filesystem::remove_all(runtime.tempDir, ec);
                    if (runtime.cancel.load()) {
                        std::lock_guard lock(runtime.mutex);
                        runtime.status.phase = TeamRenderPhase::Cancelled;
                        return;
                    }
                    FinishFailure(error);
                    return;
                }
                api.DeleteJob(teamId, runtime.jobId, error);
                std::error_code ec;
                std::filesystem::remove_all(runtime.tempDir, ec);
                {
                    std::lock_guard lock(runtime.mutex);
                    if (runtime.cancel.load()) {
                        std::filesystem::remove(runtime.output, ec);
                        runtime.status.phase = TeamRenderPhase::Cancelled;
                    } else {
                        runtime.status.phase = TeamRenderPhase::Done;
                        runtime.status.progress = 1.0f;
                        runtime.status.output = runtime.output;
                    }
                }
                            } catch (const std::exception& e) {
                    LOG_ERROR("team render: exception: %s", e.what());
                    FinishFailure(std::string(Tr("팀 렌더 중 오류가 발생했습니다: ")) + e.what());
                }
            });
        }
    }
    if (state.startWorker.load() && (TeamWorkerStart(settings_.team.joinCode) ||
                                     TeamWorkerState().phase != TeamWorkerPhase::Off ||
                                     TeamRenderState().phase != TeamRenderPhase::Rendering)) {
        state.startWorker = false;
    }
    {
        std::lock_guard lock(state.mutex);
        state.status.bytesDone = state.bytesDone.load();
        state.status.bytesTotal = state.bytesTotal.load();
        state.status.filesDone = state.filesDone.load();
        state.status.filesTotal = state.filesTotal.load();
        state.status.elapsedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - state.started).count();
        if (state.status.phase == TeamRenderPhase::Baking) state.status.progress = TeamBakeProgress();
        if ((state.status.phase == TeamRenderPhase::Hashing || state.status.phase == TeamRenderPhase::Uploading) &&
            state.bytesTotal.load() > 0) {
            state.status.progress = std::clamp((float)((double)state.bytesDone.load() / (double)state.bytesTotal.load()),
                                               0.0f, 1.0f);
        }
        if (state.status.phase == TeamRenderPhase::Merging) state.status.progress = state.mergeProgress.load();
        if (state.cancel.load() && !teamLoadingScene_ && !Terminal(state.status.phase) &&
            (state.status.phase == TeamRenderPhase::Baking || !state.thread.joinable() ||
             state.backgroundFinished.load())) {
            state.status.phase = TeamRenderPhase::Cancelled;
        }
    }
    const TeamRenderStatus& now = TeamRenderState();
    // The studio snapshot is read until the upload ends: remove it once the render is over.
    if (Terminal(now.phase) && !state.thread.joinable() && !teamSnapshotDir_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(teamSnapshotDir_, ec);
        teamSnapshotDir_.clear();
    }
    const bool cliRun = !options_.teamExportJob.empty() || options_.teamRender;
    if (cliRun && (now.phase == TeamRenderPhase::Failed || now.phase == TeamRenderPhase::Cancelled)) {
        if (now.phase == TeamRenderPhase::Failed)
            LOG_ERROR("team render failed: %s", now.error.c_str());
        teamExitCode_ = 1;
        running_ = false;
    }
    if (cliRun && now.phase == TeamRenderPhase::Done) {
        LOG_INFO("team render done: %s", PathToUtf8(now.output).c_str());
        teamExitCode_ = 0;
        running_ = false;
    }
}

void App::TeamCoordinatorStop() {
    CoordinatorRuntime& state = Coordinator();
    TeamCancelRender();   // no-op when the render is over
    if (state.adminThread.joinable()) state.adminThread.join();
    if (state.thread.joinable()) state.thread.join();
    if (state.snapshotThread.joinable()) state.snapshotThread.join();
    if (state.cancel.load()) {
        std::error_code ec;
        std::filesystem::remove(state.output, ec);
        std::filesystem::remove_all(state.tempDir, ec);
    }
    if (!teamSnapshotDir_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(teamSnapshotDir_, ec);
        teamSnapshotDir_.clear();
    }
}

} // namespace mmdx
