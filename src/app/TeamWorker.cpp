#include "app/App.h"

#include "core/Log.h"
#include "core/NetUtil.h"
#include "core/TextUtil.h"
#include "team/TeamApi.h"
#include "team/TeamBlobCache.h"
#include "team/TeamBuildId.h"
#include "team/TeamManifest.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <json.hpp>
#include <iterator>
#include <mutex>
#include <thread>

namespace mmdx {
namespace {

struct WorkerRuntime {
    std::mutex mutex;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{true};
    TeamWorkerStatus status;
    // bytes of the transfer in progress (Downloading / Uploading), read live by TeamWorkerState
    std::atomic<uint64_t> xferDone{0};
    team::WorkerJoined joined;
    bool joinedPending = false;
};

WorkerRuntime& Worker() {
    static WorkerRuntime runtime;
    return runtime;
}

void SetWorkerPhase(TeamWorkerPhase phase, const std::string& error = {}) {
    WorkerRuntime& runtime = Worker();
    std::lock_guard lock(runtime.mutex);
    runtime.status.phase = phase;
    runtime.status.error = error;
}

bool FetchUnknownSize(team::TeamApi& api, team::TeamBlobCache& cache, const std::string& sha,
                      const std::filesystem::path& temp, std::atomic<bool>& stop, std::string& error) {
    if (cache.Has(sha)) return true;
    std::error_code ec;
    std::filesystem::create_directories(temp.parent_path(), ec);
    if (ec) {
        error = "could not create blob download folder";
        return false;
    }
    if (!api.GetBlob(sha, temp, nullptr, &stop, error)) return false;
    if (!cache.InsertFile(temp, sha, true)) {
        error = "could not verify downloaded blob";
        return false;
    }
    return true;
}

void WorkerLoop(const std::string& server, const std::string& code, const std::string& name,
                const std::string& gpu, const std::string& version, team::Caps caps) {
    WorkerRuntime& runtime = Worker();
    struct CompletionFlag {
        std::atomic<bool>& finished;
        WorkerRuntime& runtime;
        ~CompletionFlag() {
            finished = true;
            if (runtime.stop.load()) SetWorkerPhase(TeamWorkerPhase::Off);
        }
    } completion{runtime.finished, runtime};
    team::WorkerJoined joined;
    std::string error;
    team::TeamApi api(server, "");
    if (!api.JoinTeam(code, name, version, gpu, caps, joined, error)) {
        SetWorkerPhase(TeamWorkerPhase::Error, error);
        return;
    }
    {
        std::lock_guard lock(runtime.mutex);
        runtime.joined = joined;
        runtime.joinedPending = true;
    }

    const std::filesystem::path exe = ExecutableDir();
    const std::filesystem::path cacheRoot = exe / L"cache" / L"team" / L"blobs";
    team::TeamBlobCache cache(cacheRoot);
    cache.Sweep();
    SetWorkerPhase(TeamWorkerPhase::Waiting);

    while (!runtime.stop.load()) {
        team::TeamApi workerApi(server, joined.workerToken);
        workerApi.SetTeamId(joined.teamId);
        team::ClaimedJob claim;
        error.clear();
        if (!workerApi.Claim(joined.teamId, claim, error)) {
            SetWorkerPhase(TeamWorkerPhase::Error, error);
            for (int i = 0; i < 150 && !runtime.stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!runtime.stop.load()) SetWorkerPhase(TeamWorkerPhase::Waiting);
            continue;
        }
        if (!claim.available) {
            for (int i = 0; i < 30 && !runtime.stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        const std::filesystem::path jobDir = exe / L"cache" / L"team" / L"jobs" / Utf8ToPath(claim.jobId);
        const std::filesystem::path root = jobDir / L"root";
        const std::filesystem::path manifestFile = jobDir / L"manifest.json";
        const std::filesystem::path resultFile = jobDir / L"segment_result.json";
        const std::filesystem::path output = jobDir / L"out" / (L"segment_" + std::to_wstring(claim.segment.index) + L".mp4");
        std::error_code ec;
        std::filesystem::remove_all(jobDir, ec);
        std::filesystem::create_directories(root, ec);
        if (ec || !FetchUnknownSize(workerApi, cache, claim.manifest, manifestFile, runtime.stop, error)) {
            workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, error, error);
            SetWorkerPhase(TeamWorkerPhase::Error, error);
            continue;
        }
        {
            std::ifstream cachedManifest(cache.PathOf(claim.manifest), std::ios::binary);
            std::ofstream manifestOut(manifestFile, std::ios::binary | std::ios::trunc);
            manifestOut << cachedManifest.rdbuf();
        }

        std::ifstream manifestIn(cache.PathOf(claim.manifest), std::ios::binary);
        const std::string manifestText((std::istreambuf_iterator<char>(manifestIn)), std::istreambuf_iterator<char>());
        team::TeamManifest manifest;
        if (!team::FromJson(manifestText, manifest, error)) {
            workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, error, error);
            std::filesystem::remove_all(jobDir, ec);
            continue;
        }
        SetWorkerPhase(TeamWorkerPhase::Downloading);
        {
            uint32_t vw = 0, vh = 0;
            VideoRenderConfig vcfg;
            int vmbps = 0;
            std::string verr;
            App::DeserializeTeamVideoConfig(manifest.video, vcfg, vw, vh, vmbps, verr);
            std::lock_guard lock(runtime.mutex);
            runtime.status.segmentIndex = claim.segment.index;
            runtime.status.segmentStart = claim.segment.start;
            runtime.status.segmentEnd = claim.segment.end;
            runtime.status.encoded = runtime.status.rendered = runtime.status.preroll = 0;
            runtime.status.total = claim.segment.end - claim.segment.start;
            runtime.status.childSeconds = runtime.status.avgFrameSeconds = 0.0;
            runtime.status.previewFrame = -1;
            runtime.status.renderer = vcfg.renderer;
            runtime.status.videoWidth = vw;
            runtime.status.videoHeight = vh;
            runtime.status.jobDir = jobDir;
        }
        std::atomic<uint64_t>& bytesDone = runtime.xferDone;
        bytesDone = 0;
        std::atomic<uint64_t> bytesTotal{0};
        for (const auto& file : manifest.files) bytesTotal.fetch_add(file.size);
        {
            std::lock_guard lock(runtime.mutex);
            runtime.status.bytesDone = 0;
            runtime.status.bytesTotal = bytesTotal.load();
            runtime.status.progress = 0.0f;
        }
        for (const auto& file : manifest.files) {
            if (!cache.Fetch(workerApi, file.sha, file.size, &bytesDone, &runtime.stop, error)) break;
            std::lock_guard lock(runtime.mutex);
            runtime.status.bytesDone = bytesDone.load();
            runtime.status.progress = bytesTotal.load() > 0
                ? (float)((double)bytesDone.load() / (double)bytesTotal.load()) : 1.0f;
        }
        if (error.empty()) {
            for (const auto& phys : manifest.physics) {
                const auto dest = jobDir / L"physics_cache" / Utf8ToPath(phys.sha + ".bin");
                if (!FetchUnknownSize(workerApi, cache, phys.sha, dest, runtime.stop, error)) break;
            }
        }
        const auto settingsTemp = jobDir / L"settings_cache.ini";
        if (error.empty() && !FetchUnknownSize(workerApi, cache, manifest.settings, settingsTemp, runtime.stop, error)) {
            // The settings blob is fetched below if absent; a failed first request remains a real download failure.
        }
        if (error.empty() && !team::Materialize(manifest, cache, root, error)) {
        }
        if (error.empty()) {
            std::filesystem::create_directories(root / L"physics", ec);
            for (const auto& phys : manifest.physics) {
                const auto source = cache.PathOf(phys.sha);
                const auto dest = root / L"physics" / Utf8ToPath(phys.sha + ".bin");
                std::filesystem::create_hard_link(source, dest, ec);
                if (ec) {
                    ec.clear();
                    std::filesystem::copy_file(source, dest, std::filesystem::copy_options::overwrite_existing, ec);
                }
                if (ec) {
                    error = "could not place physics track";
                    break;
                }
            }
            const auto settingsSource = cache.PathOf(manifest.settings);
            const auto settingsDest = jobDir / L"settings.ini";
            std::filesystem::create_hard_link(settingsSource, settingsDest, ec);
            if (ec) {
                ec.clear();
                std::filesystem::copy_file(settingsSource, settingsDest, std::filesystem::copy_options::overwrite_existing, ec);
            }
            if (ec) error = "could not place settings snapshot";
        }
        if (!error.empty() || runtime.stop.load()) {
            workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId,
                           error.empty() ? "worker stopped" : error, error);
            std::filesystem::remove_all(jobDir, ec);
            continue;
        }

        std::filesystem::create_directories(output.parent_path(), ec);
        nlohmann::json seg = {{"manifest", PathToUtf8(manifestFile)}, {"root", PathToUtf8(root)},
                              {"settings", PathToUtf8(jobDir / L"settings.ini")},
                              {"start", claim.segment.start}, {"end", claim.segment.end},
                              {"preroll", claim.segment.preroll}, {"output", PathToUtf8(output)},
                              {"resultFile", PathToUtf8(resultFile)}};
        {
            std::ofstream out(jobDir / L"segment.json", std::ios::binary);
            out << seg.dump(2);
        }
        const std::filesystem::path child = exe / L"MMDX12.exe";
        std::wstring command = L"\"" + child.native() + L"\" --team-segment \"" +
            (jobDir / L"segment.json").native() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(child.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                            exe.c_str(), &si, &pi)) {
            error = "could not start team render child";
            workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, error, error);
            std::filesystem::remove_all(jobDir, ec);
            continue;
        }

        SetWorkerPhase(TeamWorkerPhase::Rendering);
        auto lastHeartbeat = std::chrono::steady_clock::now();
        bool leaseLost = false;
        while (!runtime.stop.load()) {
            const DWORD wait = WaitForSingleObject(pi.hProcess, 500);
            if (wait == WAIT_OBJECT_0) break;
            {
                // The child's progress and latest preview, for this PC's render screen.
                nlohmann::json pj, vj;
                std::ifstream pin(jobDir / L"progress.json", std::ios::binary), vin(jobDir / L"preview.json", std::ios::binary);
                try { if (pin) pin >> pj; } catch (...) { pj = nullptr; }
                try { if (vin) vin >> vj; } catch (...) { vj = nullptr; }
                std::lock_guard lock(runtime.mutex);
                if (pj.is_object()) {
                    runtime.status.encoded = team::Get(pj, "encoded", 0);
                    runtime.status.total = team::Get(pj, "total", runtime.status.total);
                    runtime.status.preroll = team::Get(pj, "preroll", 0);
                    runtime.status.rendered = team::Get(pj, "rendered", 0);
                    runtime.status.childSeconds = team::Get(pj, "elapsed", 0.0);
                    runtime.status.avgFrameSeconds = team::Get(pj, "avgFrameSeconds", 0.0);
                    if (runtime.status.total > 0)
                        runtime.status.progress = (float)runtime.status.encoded / (float)runtime.status.total;
                }
                if (vj.is_object()) runtime.status.previewFrame = team::Get(vj, "frame", -1);
            }
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(now - lastHeartbeat).count() >= 20.0) {
                float progress = 0.0f;
                std::ifstream progressIn(jobDir / L"progress.txt");
                progressIn >> progress;
                {
                    std::lock_guard lock(runtime.mutex);
                    runtime.status.progress = std::clamp(progress, 0.0f, 1.0f);
                }
                error.clear();
                if (!workerApi.Heartbeat(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId,
                                          std::clamp((double)progress, 0.0, 1.0), error)) {
                    leaseLost = true;
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
                lastHeartbeat = now;
            }
        }
        if (runtime.stop.load() || leaseLost) TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (runtime.stop.load()) {
            error = "worker stopped";
            workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, error, error);
            std::filesystem::remove_all(jobDir, ec);
            break;
        }
        if (leaseLost) {
            std::filesystem::remove_all(jobDir, ec);
            continue;
        }

        std::ifstream resultIn(resultFile, std::ios::binary);
        nlohmann::json result;
        try {
            resultIn >> result;
        } catch (...) {
            result = nlohmann::json::object();
        }
        if (!result.value("ok", false)) {
            error = result.value("error", std::string("segment render failed"));
            const auto missing = result.value("missingFiles", std::vector<std::string>{});
            if (!missing.empty()) error += ": " + missing.front();
            workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, error, error);
        } else {
            SetWorkerPhase(TeamWorkerPhase::Uploading);
            const std::string sha = net::Sha256OfFile(output, nullptr);
            const uint64_t size = std::filesystem::file_size(output, ec);
            {
                std::lock_guard lock(runtime.mutex);
                runtime.status.bytesDone = 0;
                runtime.status.bytesTotal = size;
                runtime.status.progress = 0.0f;
            }
            std::atomic<uint64_t>& uploadDone = runtime.xferDone;
            uploadDone = 0;
            if (ec || sha.empty() || !cache.InsertFile(output, sha, false, true) ||
                !workerApi.PutBlob(joined.teamId, sha, cache.PathOf(sha), &uploadDone, &runtime.stop, error)) {
                if (error.empty()) error = "could not upload rendered segment";
                workerApi.Fail(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, error, error);
            } else {
                {
                    std::lock_guard lock(runtime.mutex);
                    runtime.status.bytesDone = uploadDone.load();
                    runtime.status.progress = 1.0f;
                }
                team::Result completed;
                completed.sha = sha;
                completed.size = size;
                completed.frames = result.value("frames", 0);
                completed.renderSeconds = result.value("renderSeconds", 0.0);
                if (!workerApi.Complete(joined.teamId, claim.jobId, claim.segment.index, claim.leaseId, completed, error)) {
                    SetWorkerPhase(TeamWorkerPhase::Error, error);
                } else {
                    std::lock_guard lock(runtime.mutex);
                    ++runtime.status.segmentsDone;
                }
            }
        }
        std::filesystem::remove_all(jobDir, ec);
        {
            std::lock_guard lock(runtime.mutex);
            runtime.status.segmentIndex = -1;
            runtime.status.previewFrame = -1;
            runtime.status.jobDir.clear();
        }
        SetWorkerPhase(TeamWorkerPhase::Waiting);
    }
}

} // namespace

bool TeamWorkerTakeJoined(team::WorkerJoined& joined) {
    WorkerRuntime& runtime = Worker();
    std::lock_guard lock(runtime.mutex);
    if (!runtime.joinedPending) return false;
    joined = runtime.joined;
    runtime.joinedPending = false;
    return true;
}

void App::TeamWorkerStart(const std::string& joinCode) {
    WorkerRuntime& runtime = Worker();
    if (runtime.thread.joinable()) {
        if (!runtime.finished.load()) return;
        runtime.thread.join();
    }
    runtime.stop = false;
    runtime.finished = false;
    {
        std::lock_guard lock(runtime.mutex);
        runtime.status = {};
        runtime.status.phase = TeamWorkerPhase::Joining;
        runtime.joinedPending = false;
    }
    wchar_t computer[256]{};
    DWORD length = (DWORD)std::size(computer);
    GetComputerNameW(computer, &length);
    const std::string name = WideToUtf8(computer);
    const std::string gpu = ctx_.Caps().adapterName;
    const std::string server = settings_.team.server;
    const std::string version = team::BuildId();
    team::Caps caps;
    caps.dxr = renderer_.RayTracingSupported();
    caps.dlss = renderer_.UpscalerAvailable(UpscalerKind::DLSS) && renderer_.RayReconstructionAvailable();
    settings_.team.workerJoinCode = joinCode;   // shown again in the join dialog
    settings_.Save(settingsPath_);
    runtime.thread = std::thread(WorkerLoop, server, joinCode, name, gpu, version, caps);
}

void App::TeamWorkerStop() {
    WorkerRuntime& runtime = Worker();
    runtime.stop = true;
    SetWorkerPhase(TeamWorkerPhase::Off);
}

void App::TeamWorkerJoin() {
    WorkerRuntime& runtime = Worker();
    runtime.stop = true;
    if (runtime.thread.joinable()) runtime.thread.join();
}

const TeamWorkerStatus& App::TeamWorkerState() const {
    static thread_local TeamWorkerStatus snapshot;
    WorkerRuntime& runtime = Worker();
    std::lock_guard lock(runtime.mutex);
    snapshot = runtime.status;
    if (snapshot.phase == TeamWorkerPhase::Downloading || snapshot.phase == TeamWorkerPhase::Uploading) {
        snapshot.bytesDone = std::min(runtime.xferDone.load(), snapshot.bytesTotal);
        if (snapshot.bytesTotal > 0) snapshot.progress = (float)((double)snapshot.bytesDone / (double)snapshot.bytesTotal);
    }
    return snapshot;
}

} // namespace mmdx
