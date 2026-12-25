// Studio projects (.mmdxproj save / open / recent / autosave + recovery), adding and removing models inside the
// studio (library or file, loaded on worker threads), props (accessories following a bone of another model) and audio.
#include "app/App.h"
#include "core/FileAccessLog.h"

#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "anim/ModelInstance.h"
#include "app/Icons.h"
#include "app/UiKit.h"
#include "asset/RayMaterial.h"
#include "asset/StageMaterials.h"
#include "asset/VideoReader.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/TextUtil.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "studio/FileDialog.h"

namespace mmdx {

using namespace studio;

namespace {

constexpr double kAutosaveSeconds = 60.0;

// Undoable prop placement edit. Refers to the prop by uid: removing another model shifts indices.
class PropAttachCommand : public Command {
public:
    // place: the character's world placement (StudioModel::place) instead of the prop's attach
    PropAttachCommand(StudioDoc& doc, uint32_t uid, PropAttach before, PropAttach after, bool place = false)
        : doc_(doc), uid_(uid), before_(std::move(before)), after_(std::move(after)), place_(place) {}
    void Do() override { Apply(after_); }
    void Undo() override { Apply(before_); }
    std::string Name() const override { return place_ ? Tr("모델 배치") : Tr("소품 배치"); }

private:
    void Apply(const PropAttach& a) {
        const int i = doc_.IndexOfUid(uid_);
        if (i >= 0) (place_ ? doc_.models[(size_t)i]->place : doc_.models[(size_t)i]->attach) = a;
    }
    StudioDoc& doc_;
    uint32_t uid_;
    PropAttach before_, after_;
    bool place_;
};

std::string StemUtf8(const std::filesystem::path& p) { return PathToUtf8(p.stem()); }

const std::vector<FileFilter>& ModelFilters() {
    static const std::vector<FileFilter> f = {
        {L"3D", L"*.pmx;*.pmd;*.x;*.glb;*.gltf;*.vrm;*.fbx;*.obj"}, {L"PMX / PMD", L"*.pmx;*.pmd"}, {L"X", L"*.x"},
        {L"glTF / VRM", L"*.glb;*.gltf;*.vrm"},
        {L"FBX / OBJ", L"*.fbx;*.obj"}};
    return f;
}
const std::vector<FileFilter>& ProjectFilters() {
    static const std::vector<FileFilter> f = {{L"MMDX12 Studio / MMD 프로젝트", L"*.mmdxproj;*.pmm"},
                                              {L"MMDX12 Studio", L"*.mmdxproj"},
                                              {L"MMD 프로젝트 (읽기 전용)", L"*.pmm"}};
    return f;
}

bool MenuItemChip(const char* id, const char* label, const char* glyph, const char* hint = nullptr) {
    return ui::MenuItem(id, label, glyph, hint);
}

void MenuSeparator() {
    using namespace ui;
    ui::Gap(4.0f);
    const ImVec2 c = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(c, ImVec2(c.x + ImGui::GetContentRegionAvail().x, c.y), P().line);
    ui::Gap(6.0f);
}

} // namespace

// ---------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------

void App::StartStudioEmpty() {
    StopVideoProbe(false);
    UnloadScene();
    studioPackage_ = std::make_unique<StudioPackage>();
    studioFileAccessMark_ = FileAccessLog::Mark();   // nothing of the previous project belongs to this one
    FinishStudioLoad();  // no models: the camera / light tracks, a floor and the default camera
    studioPackage_.reset();
    LOG_INFO("studio: new empty project");
}

void App::StartStudioProjectLoad(const std::filesystem::path& file, bool recovery) {
    StopVideoProbe(false);
    UnloadScene();
    screen_ = Screen::Loading;
    loadTarget_ = LoadTarget::Studio;
    studioFileAccessMark_ = FileAccessLog::Mark();   // Team Render: the files this project opens from here on
    loadError_.clear();
    loadProgress_.fraction.store(0.0f, std::memory_order_relaxed);
    loadProgress_.SetStatus("");
    studioLoadTitle_ = recovery ? std::string(Tr("자동 저장에서 복구")) : StemUtf8(file);
    studioPackage_ = std::make_unique<StudioPackage>();
    loadFuture_ = std::async(std::launch::async, [=, pkg = studioPackage_.get(), this] {
        return LoadStudioProjectPackage(file, recovery, *pkg, &loadProgress_, &loadError_);
    });
}

// A .pmm (MMD project) import: builds a NEW unsaved studio project. The library's characters / stages
// are copied for the worker (it may not touch the UI).
void App::StartStudioPmmImport(const std::filesystem::path& file) {
    StopVideoProbe(false);
    UnloadScene();
    screen_ = Screen::Loading;
    loadTarget_ = LoadTarget::Studio;
    studioFileAccessMark_ = FileAccessLog::Mark();   // Team Render: the files this project opens from here on
    loadError_.clear();
    loadProgress_.fraction.store(0.0f, std::memory_order_relaxed);
    loadProgress_.SetStatus("");
    studioLoadTitle_ = StemUtf8(file);
    studioPackage_ = std::make_unique<StudioPackage>();
    const std::vector<CharacterAsset> chars = library_.characters;
    const std::vector<StageAsset> stages = library_.stages;
    loadFuture_ = std::async(std::launch::async, [=, pkg = studioPackage_.get(), this] {
        return LoadStudioPmmPackage(file, chars, stages, *pkg, &loadProgress_, &loadError_);
    });
}

void App::StudioRequest(StudioAction a, const std::filesystem::path& file) {
    if (a == StudioAction::Open && file.empty()) {
        // pick the file first; the unsaved-changes prompt comes after (cancelling the dialog changes nothing)
        const std::filesystem::path picked = OpenFileDialog(hwnd_, ProjectFilters(),
                                                            studio_ && !studio_->projectPath.empty()
                                                                ? studio_->projectPath.parent_path()
                                                                : std::filesystem::path());
        if (picked.empty()) return;
        StudioRequest(StudioAction::OpenFile, picked);
        return;
    }
    StudioCommitLookEdit(true);   // a slider still held counts as an unsaved change
    if (studio_ && studio_->Dirty()) {
        studioPending_ = a;
        studioPendingFile_ = file;
        studioLeaveConfirm_ = true;
        return;
    }
    StudioRunAction(a, file);
}

void App::StudioRunAction(StudioAction a, const std::filesystem::path& file) {
    studioLeaveConfirm_ = false;
    studioPending_ = StudioAction::None;
    if (a == StudioAction::None) return;
    if (studio_) LeaveStudio();  // waits for loads and the GPU, deletes the recovery file
    if (a == StudioAction::New) StartStudioEmpty();
    else if (a == StudioAction::OpenFile && !file.empty()) {
        const std::string e = ToLowerAscii(PathToUtf8(file.extension()));
        if (e == ".pmm") StartStudioPmmImport(file);
        else StartStudioProjectLoad(file, false);
    }
}

// ---------------------------------------------------------------------------
// Saving
// ---------------------------------------------------------------------------

ProjectData App::StudioProjectData() const {
    const StudioDoc& d = *studio_;
    ProjectData pd;
    pd.models.reserve(d.models.size());
    for (const auto& mp : d.models) {
        const StudioModel& m = *mp;
        ProjectModel pm;
        pm.name = m.name;
        pm.kind = m.kind;
        pm.path = m.path;
        pm.fx = m.fx;   // M5c: effect objects carry their `.fx`
        pm.libraryId = m.libraryId;
        pm.visible = m.visible;
        pm.physicsOff = m.physicsOff;
        pm.place = m.place;
        pm.shader = m.shader;
        pm.material = m.material;
        pm.mme = m.mme;
        pm.stageUid = m.stageUid;   // S3: the stage entity the part belongs to (variant / overrides live there)
        if (m.IsProp()) {
            pm.attach = m.attach;
            pm.attach.parent = m.attach.parent >= 0 ? d.IndexOfUid((uint32_t)m.attach.parent) : -1;  // uid -> index
        }
        pm.motion = m.motion;
        if (m.pmx) pm.motion.modelName = m.pmx->name;  // MMD checks it against the model the motion is loaded onto
        // accessory key parents: uid -> 1 + the package model index (0 = the world); a parent that is gone -> world
        for (AccessoryKf& k : pm.motion.accessory) {
            if (k.parentUid == 0) continue;
            const int i = d.IndexOfUid(k.parentUid);
            k.parentUid = i >= 0 ? (uint32_t)i + 1 : 0;
        }
        pd.models.push_back(std::move(pm));
    }
    pd.camera.camera = d.camera.camera;
    pd.camera.light = d.camera.light;
    pd.camera.shadow = d.camera.shadow;
    pd.camera.focus = d.camera.focus;
    for (FocusKf& k : pd.camera.focus) {  // focus targets: model uid -> 1 + the model's index (0 when gone)
        if (k.target == 0) continue;
        const int i = d.IndexOfUid(k.target);
        k.target = i >= 0 ? (uint32_t)i + 1 : 0;
    }
    if (d.hasAudio) pd.audioPath = d.audioPath;
    pd.audioOffset = d.audioOffset;
    pd.audioLocked = d.audioLocked;
    pd.bgVideoPath = d.bgVideoPath;
    pd.bgVideoOffset = d.bgVideoOffset;
    pd.bgVideoAsBackground = d.bgVideoAsBackground;
    pd.physicsEnv = d.physicsEnv;  // the gravity and the wind
    pd.mmePost = d.mmePost;   // M6b: the project's own MME post stack
    pd.effects = d.effects;   // Version 3: the project's own effect stack
    // its screen effects; what the command line set for this run is not the project's
    pd.look = studioRunLook_ ? WithoutRunLook(d.look, studioRunLook_->first, studioRunLook_->second) : d.look;
    pd.worlds = d.worlds;     // Version 3: the project's world entities
    pd.stages = d.stages;     // Version 4: the project's MMDX stage entities
    pd.cameras = d.cameras;   // Version 5: the extra cameras (keys only; light / shadow / focus stay the main camera)
    ProjectEditor& e = pd.editor;
    e.frame = d.Frame();
    e.selectedModel = d.selectedModel;
    e.useMotionCamera = d.useMotionCamera;
    e.useShadowTrack = d.useShadowTrack;
    e.aspectW = d.aspectW;
    e.aspectH = d.aspectH;
    e.lights = d.lights;
    for (SceneLight& l : e.lights) {  // model uids do not survive a reload: spot targets are saved as 1 + the model's index
        if (l.targetUid == 0) continue;
        const int i = d.IndexOfUid(l.targetUid);
        l.targetUid = i >= 0 ? (uint32_t)i + 1 : 0;
    }
    e.showCameraPath = d.showCameraPath;
    e.loop = d.loop;
    e.physics = d.physics;
    e.rangeStart = d.view.rangeStart;
    e.rangeEnd = d.view.rangeEnd;
    e.pxPerFrame = d.view.pxPerFrame;
    e.camTarget = freeCam_.target;
    e.camYaw = freeCam_.yaw;
    e.camPitch = freeCam_.pitch;
    e.camDistance = freeCam_.distance;
    e.camFovDeg = freeCam_.fovDeg;
    return pd;
}

bool App::StudioSave(bool saveAs) {
    if (!studio_) return false;
    StudioDoc& d = *studio_;
    if (!saveAs && !d.projectPath.empty()) return StudioSaveTo(d.projectPath);
    std::wstring suggested = d.projectPath.empty() ? std::wstring(L"project") : d.projectPath.stem().wstring();
    const std::filesystem::path picked = SaveFileDialog(hwnd_, ProjectFilters(), suggested + kProjectExtension, L"mmdxproj",
                                                        d.projectPath.empty() ? std::filesystem::path()
                                                                              : d.projectPath.parent_path());
    if (picked.empty()) return false;
    return StudioSaveTo(picked);
}

bool App::StudioSaveTo(const std::filesystem::path& file) {
    StudioCommitLookEdit(true);
    StudioDoc& d = *studio_;
    std::filesystem::path target = std::filesystem::absolute(file);
    if (target.extension().empty()) target += kProjectExtension;
    const auto t0 = std::chrono::steady_clock::now();
    const ProjectData data = StudioProjectData();
    std::string err;
    if (!SaveProject(target, data, &err)) {
        toast_ = {Tr("프로젝트를 저장하지 못했습니다"), err, {}, true, timeSeconds_ + 6.0};
        LOG_ERROR("studio: save failed: %s", err.c_str());
        return false;
    }
    LOG_INFO("studio: saved %s (%.0f ms)", PathToUtf8(target).c_str(),
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    d.projectPath = target;
    d.MarkSaved();
    d.autosavedStamp = d.ChangeStamp();
    StudioDiscardRecovery();  // the work is safe on disk now
    settings_.AddRecentProject(PathToUtf8(target));
    // the saved project's library characters count as recently used (reverse: the first model ends up newest)
    for (auto it = d.models.rbegin(); it != d.models.rend(); ++it)
        if ((*it)->kind == studio::ModelKind::Character && !(*it)->libraryId.empty())
            settings_.TouchRecentAsset('c', (*it)->libraryId);
    settings_.Save(settingsPath_);
    toast_ = {Tr("프로젝트를 저장했어요"), PathToUtf8(target.filename()), target, false, timeSeconds_ + 4.0};
    return true;
}

// ---------------------------------------------------------------------------
// Autosave / recovery
// ---------------------------------------------------------------------------

std::filesystem::path App::StudioRecoveryFile() const {
    return ExecutableDir() / L"recovery" / L"autosave.mmdxproj";
}

bool App::StudioAutosave(bool force, bool wait) {
    if (studioAutosave_.valid() && studioAutosave_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        studioAutosave_.get();
    if (!studio_) return true;
    StudioDoc& d = *studio_;
    if (!force) {
        if (timeSeconds_ - studioAutosaveAt_ < kAutosaveSeconds) return true;
        studioAutosaveAt_ = timeSeconds_;
        if (!d.Dirty() || d.ChangeStamp() == d.autosavedStamp) return true;
    }
    if (studioAutosave_.valid()) {
        if (!wait) return true;  // the previous one is still writing: try again at the next tick
        studioAutosave_.get();
    }
    // The snapshot (a copy of the motions) is taken here; serialising and writing happen on a worker thread so a
    // long dance does not stall the UI.
    ProjectData data = StudioProjectData();
    data.recoveryOf = d.projectPath;
    d.autosavedStamp = d.ChangeStamp();
    const std::filesystem::path file = StudioRecoveryFile();
    studioAutosave_ = std::async(std::launch::async, [data = std::move(data), file]() {
        const auto t0 = std::chrono::steady_clock::now();
        std::string err;
        const bool ok = SaveProject(file, data, &err);
        if (ok)
            LOG_INFO("studio: autosaved (%.0f ms)",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        else
            LOG_WARN("studio: autosave failed: %s", err.c_str());
        return ok;
    });
    return wait ? studioAutosave_.get() : true;
}

void App::StudioDiscardRecovery() {
    if (studioAutosave_.valid()) studioAutosave_.get();
    std::error_code ec;
    const std::filesystem::path dir = StudioRecoveryFile().parent_path();
    if (std::filesystem::exists(dir, ec)) {
        std::filesystem::remove_all(dir, ec);
        if (!ec) LOG_INFO("studio: recovery files removed");
    }
}

void App::DrawRecoveryPrompt() {
    using namespace ui;
    if (!recoveryChecked_) {
        recoveryChecked_ = true;
        std::error_code ec;
        // automated runs that open another screen are not interrupted by a leftover autosave
        recoveryPrompt_ = std::filesystem::exists(StudioRecoveryFile(), ec) &&
                          (options_.startScreen.empty() || options_.startScreen == "select") &&
                          !options_.autoplay && options_.benchmarkCategory.empty();
    }
    if (!recoveryPrompt_) return;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::OpenPopup("##recovery");
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(Dp(440.0f), 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(24.0f), Dp(22.0f)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(P().surface));
    if (ImGui::BeginPopupModal("##recovery", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const Palette& p = P();
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Icon(dl, icon::ClockCounterClockwise, 22.0f, ImVec2(c.x + Dp(11.0f), c.y + Dp(12.0f)), p.accentInk);
        Text(dl, Font::Semibold, size::Title, ImVec2(c.x + Dp(32.0f), c.y), p.ink, Tr("복구할 스튜디오 작업이 있어요"));
        ImGui::Dummy(ImVec2(0, Dp(34.0f)));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + Dp(392.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink2));
        PushFont(Font::Regular, size::Small);
        ImGui::TextWrapped("%s", Tr("지난번에 저장하지 않고 끝난 작업이 자동 저장되어 있어요. 복구하면 스튜디오에서 이어서 편집할 수 있어요."));
        PopFont();
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        {
            std::error_code ec;
            const auto when = std::filesystem::last_write_time(StudioRecoveryFile(), ec);
            if (!ec) {
                const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(when);
                const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
                std::tm lt{};
                localtime_s(&lt, &tt);
                char buf[64];
                std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &lt);
                Gap(6.0f);
                PushFont(Font::Regular, size::Caption);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
                ImGui::Text("%s %s", Tr("자동 저장:"), buf);
                ImGui::PopStyleColor();
                PopFont();
            }
        }
        Gap(16.0f);
        bool recover = false;
        if (Button("##recdiscard", Tr("버리기"), icon::Trash, ButtonKind::Ghost, ImVec2(190.0f, 40.0f))) {
            StudioDiscardRecovery();
            recoveryPrompt_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, Dp(12.0f));
        if (Button("##recover", Tr("복구"), icon::ClockCounterClockwise, ButtonKind::Primary, ImVec2(190.0f, 40.0f))) {
            recover = true;
            recoveryPrompt_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        if (recover) StartStudioProjectLoad(StudioRecoveryFile(), true);
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------------------
// Adding models / songs / audio
// ---------------------------------------------------------------------------

void App::StudioAddModelFile(ModelKind kind, const std::filesystem::path& file, uint32_t replaceUid,
                             const MaterialChoice* material, std::vector<std::filesystem::path> queuedDrops,
                             size_t retryQueuedDrops) {
    auto job = std::make_unique<StudioJob>();
    job->label = StemUtf8(file);
    job->replaceUid = replaceUid;
    job->queuedDrops = std::move(queuedDrops);
    job->retryQueuedDrops = retryQueuedDrops;
    job->models.resize(1);
    StudioJob* j = job.get();
    j->materialReload = material != nullptr && replaceUid != 0;
    const std::string label = job->label;
    // A material-source change (P5) passes the model's exact new choice; else a character uses the saved choice
    // (a replaced model keeps its library id, so its saved per-character choice survives the file swap).
    MaterialChoice choice = material ? *material : ResolveMaterialChoice(std::string(), file);
    std::string replaceLibraryId;   // a replaced model keeps its library id (a stage's material key survives the reload)
    if (replaceUid && studio_) {
        const int at = studio_->IndexOfUid(replaceUid);
        if (at >= 0) {
            replaceLibraryId = studio_->models[(size_t)at]->libraryId;
            if (!material) choice = ResolveMaterialChoice(replaceLibraryId, studio_->models[(size_t)at]->path);
        }
    }
    // S1b: a replaced MMDX stage part keeps its manifest / variant, and its material rules apply on this worker. S3: the
    // variant lives on the stage entity, so the part keeps that entity's uid instead.
    std::shared_ptr<const StageManifest> stageManifest;
    int stagePart = -1;
    uint32_t stageUid = 0;
    std::string stageVariant;
    if (replaceUid && studio_) {
        const int at = studio_->IndexOfUid(replaceUid);
        if (at >= 0 && studio_->models[(size_t)at]->stageManifest) {
            const StudioModel& old = *studio_->models[(size_t)at];
            stageManifest = old.stageManifest;
            stagePart = old.stagePart;
            stageUid = old.stageUid;
            if (const StudioStage* stage = studio_->StageOfModel(old)) stageVariant = stage->variant;
        }
    }
    job->future = std::async(std::launch::async, [j, kind, file, label, choice, replaceLibraryId, stageManifest,
                                                  stagePart, stageUid, stageVariant] {
        const bool ok = LoadStudioModel(file, kind, label, j->models[0], &j->progress, &j->error, choice);
        if (!ok) return false;
        StudioPackageModel& m = j->models[0];
        if (m.libraryId.empty()) m.libraryId = replaceLibraryId;
        if (stageManifest) {
            m.stageManifest = stageManifest;
            m.stagePart = stagePart;
            m.stageUid = stageUid;
            if (!stageManifest->materials.empty() && m.pmx)
                ApplyStageMaterialRules(*stageManifest, stageVariant, {}, 0.0,
                                        MatchStageMaterialRules(stageManifest->materials, *m.pmx), *m.pmx, m.pbr);
        }
        return ok;
    });
    studioJobs_.push_back(std::move(job));
}

void App::StudioAddModelDialog(ModelKind kind, uint32_t replaceUid) {
    const std::filesystem::path f = OpenFileDialog(hwnd_, ModelFilters());
    if (!f.empty()) StudioAddModelFile(kind, f, replaceUid);
}

void App::StudioAddMmeObjectDialog() {
    // M5c: pick an accessory `.x` or its `.fx`; the same-stem partner in the same folder completes the pair.
    static const std::vector<FileFilter> f = {{L"MME 효과 (.x / .fx)", L"*.x;*.fx"}, {L"X 액세서리", L"*.x"},
                                              {L"MME 효과", L"*.fx"}};
    const std::filesystem::path p = OpenFileDialog(hwnd_, f);
    if (p.empty()) return;
    // A Ray-MMD main effect: the shared confirm modal collects the add.
    if (GuardRayMme(p, [this](const std::filesystem::path& file) { StudioAddMmeObject(file); })) return;
    StudioAddMmeObject(p);
}

void App::StudioAddMmeObject(const std::filesystem::path& path) {
    if (path.empty()) return;
    StudioAddModelFile(ModelKind::Effect, path);
}

void App::StudioAddLibraryCharacter(int index, uint32_t replaceUid) {
    if (index < 0 || index >= (int)library_.characters.size()) return;
    const CharacterAsset c = library_.characters[(size_t)index];
    settings_.TouchRecentAsset('c', c.id);
    auto job = std::make_unique<StudioJob>();
    job->label = c.displayName;
    job->replaceUid = replaceUid;
    job->models.resize(1);
    StudioJob* j = job.get();
    const MaterialChoice choice = ResolveMaterialChoice(c.id, c.modelPath);
    job->future = std::async(std::launch::async, [j, c, choice] {
        const bool ok = LoadStudioModel(c.modelPath, ModelKind::Character, c.displayName, j->models[0], &j->progress, &j->error, choice);
        j->models[0].libraryId = c.id;
        return ok;
    });
    studioJobs_.push_back(std::move(job));
}

void App::StudioAddLibraryStage(int index, uint32_t replaceUid) {
    if (index < 0 || index >= (int)library_.stages.size()) return;
    const StageAsset s = library_.stages[(size_t)index];
    settings_.TouchRecentAsset('s', s.id);
    auto job = std::make_unique<StudioJob>();
    job->label = s.displayName;
    job->replaceUid = replaceUid;
    StudioJob* j = job.get();
    const MaterialChoice choice = ResolveMaterialChoice(s.id, s.parts.empty() ? std::filesystem::path() : s.parts[0]);
    const std::string variant = settings_.StageVariant(s.id);
    job->future = std::async(std::launch::async, [j, s, choice, variant] {
        return LoadStudioStage(s, j->models, &j->progress, &j->error, choice, variant);
    });
    studioJobs_.push_back(std::move(job));
}

void App::StudioApplyLibrarySong(int index) {
    if (index < 0 || index >= (int)library_.songs.size() || !studio_) return;
    const SongAsset s = library_.songs[(size_t)index];
    settings_.TouchRecentAsset('m', s.id);
    auto job = std::make_unique<StudioJob>();
    job->label = s.displayName;
    job->song = true;
    job->audio = s.audioPath;
    const StudioModel* m = studio_->Selected();
    job->targetUid = m && m->kind == ModelKind::Character ? m->uid : 0;
    StudioJob* j = job.get();
    job->future = std::async(std::launch::async, [this, j, s] {
        const bool ok = LoadStudioSong(s, j->dance, j->camera, &j->error);
        // decode the audio here too: the main thread's Load then takes no time (no hitch when the song arrives)
        if (ok && !j->audio.empty()) j->audioPreloaded = audio_.Preload(j->audio);
        return ok;
    });
    studioJobs_.push_back(std::move(job));
}

bool App::StudioSetAudio(const std::filesystem::path& file) {
    StudioDoc& d = *studio_;
    if (file.empty()) {
        audio_.Unload();
        d.hasAudio = false;
        d.audioPath.clear();
        d.audioEndFrame = 0;
        ++d.projectVersion;
        return true;
    }
    if (!audio_.Load(file)) {
        toast_ = {Tr("음원을 열 수 없습니다"), PathToUtf8(file.filename()), {}, true, timeSeconds_ + 5.0};
        // Load dropped the previous audio: bring it back
        if (d.hasAudio && !audio_.Load(d.audioPath)) d.hasAudio = false;
        if (d.hasAudio) StudioSeekAudio();
        return false;
    }
    d.hasAudio = true;
    d.audioPath = file;
    d.audioEndFrame = (float)((audio_.DurationSeconds() + d.audioOffset) * kMmdFps);
    audio_.SetMuted(false);
    StudioSeekAudio();
    ++d.projectVersion;
    return true;
}

bool App::StudioSetBgVideo(const std::filesystem::path& file) {
    if (!studio_) return false;
    StudioDoc& d = *studio_;
    if (file.empty()) {
        if (d.bgVideoPath.empty()) return true;
        d.bgVideoPath.clear();
        ++d.projectVersion;
        return true;
    }
    std::string err;
    VideoReader reader;
    if (!reader.Open(file, &err)) {
        toast_ = {Tr("배경 영상을 열 수 없습니다"), PathToUtf8(file.filename()), {}, true, timeSeconds_ + 5.0};
        return false;
    }
    d.bgVideoPath = std::filesystem::absolute(file);
    ++d.projectVersion;
    toast_ = {Tr("배경 영상을 넣었어요"), PathToUtf8(file.filename()), {}, false, timeSeconds_ + 4.0};
    return true;
}

void App::StudioAudioDialog() {
    const std::filesystem::path f =
        OpenFileDialog(hwnd_, {{L"Audio", L"*.wav;*.mp3;*.ogg;*.flac"}, {L"WAV", L"*.wav"}, {L"MP3", L"*.mp3"}});
    if (f.empty()) return;
    // decoded on a worker (a long song takes a while), applied by StudioPollJobs
    auto job = std::make_unique<StudioJob>();
    job->label = PathToUtf8(f.filename());
    job->song = true;
    job->audioOnly = true;
    job->audio = f;
    StudioJob* j = job.get();
    job->future = std::async(std::launch::async, [this, j] {
        j->audioPreloaded = audio_.Preload(j->audio);
        return true;   // a file that cannot be decoded fails in StudioSetAudio (with its toast)
    });
    studioJobs_.push_back(std::move(job));
}

void App::StudioPollJobs() {
    if (!studio_) return;
    StudioDoc& d = *studio_;
    for (size_t ji = 0; ji < studioJobs_.size();) {
        StudioJob& job = *studioJobs_[ji];
        if (job.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++ji;
            continue;
        }
        const bool ok = job.future.get();
        if (!ok) {
            toast_ = {Tr("불러오지 못했습니다"), job.label + (job.error.empty() ? "" : ": " + job.error), {}, true,
                      timeSeconds_ + 6.0};
            LOG_ERROR("studio: load failed: %s: %s", job.label.c_str(), job.error.c_str());
            // A dropped VMD/VPD whose model never loaded: hand it to the next pending model load so it still lands.
            if (job.retryQueuedDrops > 0) {
                for (auto& j : studioJobs_) {
                    if (j.get() == &job || j->replaceUid || j->song) continue;
                    j->queuedDrops.insert(j->queuedDrops.end(), job.queuedDrops.begin(),
                                          job.queuedDrops.begin() +
                                              (ptrdiff_t)std::min(job.retryQueuedDrops, job.queuedDrops.size()));
                    j->retryQueuedDrops = std::min(job.retryQueuedDrops, job.queuedDrops.size());
                    break;
                }
            }
        } else if (job.audioOnly) {
            if (StudioSetAudio(job.audio)) toast_ = {Tr("음원을 넣었어요"), job.label, {}, false, timeSeconds_ + 4.0};
        } else if (job.song) {
            // a library song: dance onto the character it was started for, camera tracks, audio
            std::vector<std::unique_ptr<Command>> parts;
            const int target = job.targetUid ? d.IndexOfUid(job.targetUid) : -1;
            if (target >= 0 && !job.dance.Empty()) {
                StudioModel& m = *d.models[(size_t)target];
                MotionData dance = std::move(job.dance);
                dance.CanonicalizeNames(*m.pmx);
                dance.modelName = m.pmx->name;
                parts.push_back(std::make_unique<MotionSwapCommand>(d, target, Tr("곡 적용"), m.motion, std::move(dance)));
            }
            if (!job.camera.Empty()) {
                MotionData cam = d.camera;
                if (!job.camera.camera.empty()) cam.camera = job.camera.camera;
                if (!job.camera.light.empty()) cam.light = job.camera.light;
                if (!job.camera.shadow.empty()) cam.shadow = job.camera.shadow;
                parts.push_back(std::make_unique<MotionSwapCommand>(d, -1, Tr("곡 적용"), d.camera, std::move(cam)));
                if (!job.camera.camera.empty() && !options_.freeCamera) d.useMotionCamera = true;
            }
            if (!parts.empty()) d.history.Push(std::make_unique<CompositeCommand>(Tr("곡 적용"), std::move(parts)));
            if (!job.audio.empty()) StudioSetAudio(job.audio);
            d.selection.clear();
            d.rowsKey = ~0ull;
            d.physicsFrame = -1.0f;
            const bool danceSkipped = target < 0 && !job.dance.Empty();
            toast_ = {Tr("곡을 적용했어요"),
                      danceSkipped ? std::string(Tr("댄스 모션은 캐릭터를 선택하고 다시 적용하세요")) : job.label, {}, false,
                      timeSeconds_ + 5.0};
        } else {
            // replace: the first loaded model takes the target's place, further parts (a library stage) are added
            const int replaceAt = job.replaceUid ? d.IndexOfUid(job.replaceUid) : -1;
            const bool targetGone = job.replaceUid && replaceAt < 0;
            bool replaced = false;
            if (targetGone) {
                toast_ = {Tr("모델을 바꾸지 못했어요"), Tr("바꿀 모델이 장면에 없어요"), {}, true, timeSeconds_ + 5.0};
            } else if (replaceAt >= 0) {
                for (StudioPackageModel& pm : job.models) {
                    if (!pm.pmx) continue;
                    std::string note;
                    const std::string before = d.models[(size_t)replaceAt]->name;
                    if (StudioReplaceModel(replaceAt, pm, &note)) {
                        replaced = true;
                        if (job.materialReload)
                            toast_ = {std::string(Tr("재질 데이터를 바꿨어요")) + "  ·  " + pm.name,
                                      std::string(pm.material.ray ? "Ray-MMD" : Tr("기본")) + "  ·  " +
                                          Tr("실행 취소 기록을 비웠어요"),
                                      {}, false, timeSeconds_ + 5.0};
                        else
                        toast_ = {std::string(Tr("모델을 바꿨어요")) + "  ·  " + before + " → " + pm.name,
                                  (note.empty() ? std::string(Tr("모션 · 배치 · 셰이더는 그대로예요")) : note) + "  ·  " +
                                      Tr("실행 취소 기록을 비웠어요"),
                                  {}, false, timeSeconds_ + 6.0};
                    } else {
                        toast_ = {Tr("모델을 바꾸지 못했어요"), pm.name, {}, true, timeSeconds_ + 5.0};
                    }
                    pm.pmx.reset();  // not added below
                    break;
                }
            }
            UploadBatch batch(ctx_);
            int first = -1, insertedAfter = 0;
            uint32_t firstUid = d.nextUid;
            for (StudioPackageModel& pm : job.models) {
                if (targetGone) continue;
                const bool fxOnly = pm.kind == ModelKind::Effect && !pm.pmx;
                if (!pm.pmx && !fxOnly) continue;
                auto sm = std::make_unique<StudioModel>();
                sm->name = pm.name;
                sm->libraryId = pm.libraryId;
                sm->material = pm.material;
                sm->mme = pm.mme;
                sm->stageManifest = pm.stageManifest;
                sm->stagePart = pm.stagePart;
                sm->stageUid = pm.stageUid;
                if (pm.stageManifest && pm.pmx)
                    sm->stageBinding = MatchStageMaterialRules(pm.stageManifest->materials, *pm.pmx);
                sm->defaultPackTextureFolder = pm.defaultPackTextureFolder;
                sm->kind = pm.kind;
                sm->fx = pm.fx;
                sm->visible = pm.visible;
                sm->uid = d.nextUid++;
                if (pm.pmx) {
                    sm->path = pm.pmx->sourcePath;
                    sm->pmx = pm.pmx;
                    sm->inst = std::make_unique<ModelInstance>(pm.pmx);
                    sm->gpu = renderer_.CreateModel(batch, *pm.pmx, pm.textures,
                                                    (pm.kind == ModelKind::Stage) ? ModelRole::Stage : ModelRole::Character,
                                                    &pm.pbr, &pm.compressedTextures);
                    if (!sm->gpu) {
                        LOG_WARN("studio: GPU upload failed: %s", pm.name.c_str());
                        continue;
                    }
                    sm->gpu->SetDefaultPackTextureFolder(pm.defaultPackTextureFolder);
                    sm->gpu->SetMaterialBlendHints(pm.materialBlend, pm.materialBlendDefault);
                    // S6: the part's bundled surface pack (resolved once; the parameters follow the timeline every frame)
                    if (pm.stageManifest) sm->stageSurfacePack = ResolveStageSurfacePack(*pm.stageManifest, *sm->gpu);
                    StudioApplyLibraryChoices(*sm);
                    StudioSuggestShader(*sm);   // character with no shader choice: maybe suggest a pack
                    sm->inst->UpdatePose();
                }
                sm->BuildRowGroups();
                // the rest of a replacing library stage goes right after the replaced part (stage parts come first)
                const int at = replaced ? replaceAt + 1 + insertedAfter++ : (int)d.models.size();
                if (first < 0) first = at;
                d.models.insert(d.models.begin() + at, std::move(sm));
                if (replaced && d.selectedModel >= at) ++d.selectedModel;
            }
            batch.Submit();
            if (first >= 0) {
                ++d.projectVersion;
                d.physicsFrame = -1.0f;
                if (d.models[(size_t)first]->kind != ModelKind::Stage && !replaced) StudioSelectModel(first);
                if (!replaced) toast_ = {Tr("모델을 추가했어요"), job.label, {}, false, timeSeconds_ + 3.0};
                // S3: the parts that came in together (a library stage) join one stage entity; a replaced part keeps its
                // own. Then a freshly added MMDX stage with a light rig replaces the scene's lights with it, as ONE step.
                if (!replaced) {
                    // the doc uids of the parts this job added (their stage uid is only known after the consolidation)
                    std::vector<uint32_t> added;
                    for (size_t i = 0; i < d.models.size(); ++i)
                        if (d.models[i]->uid >= firstUid) added.push_back(d.models[i]->uid);
                    StudioConsolidateStages(d, {});
                    uint32_t newStage = 0;
                    for (uint32_t uid : added) {
                        const int at = d.IndexOfUid(uid);
                        if (at < 0) continue;
                        const uint32_t su = d.models[(size_t)at]->stageUid;
                        if (su) { newStage = su; break; }
                    }
                    // S6: the added stage's bundled packs join the registry before the next frame uses them
                    if (newStage)
                        if (const studio::StudioStage* st = d.FindStage(newStage); st && st->manifest)
                            RegisterStagePacks(*st->manifest);
                    if (newStage) StudioApplyStageLightRig(newStage);
                }
                LOG_INFO("studio: added %s (%d models)", job.label.c_str(), (int)d.models.size());
                // a dropped VMD / VPD with one new model waits for it: apply now that the model is in the document
                if (!replaced && !job.queuedDrops.empty()) ApplyQueuedDrops(first, job.queuedDrops);
            }
        }
        if (job.mcp) {  // an MCP studio_add_model waits for this
            if (!ok) job.mcp->Reject("Loading failed: " + job.label + (job.error.empty() ? "" : ": " + job.error));
            else job.mcp->Resolve({{"status", job.replaceUid ? "replaced" : "added"}, {"label", job.label}, {"models_count", (int)d.models.size()},
                                   {"selected_model", d.selectedModel}});
        }
        if (job.audioPreloaded) audio_.ReleasePreload(job.audio);   // the loaded sound holds its own reference
        studioJobs_.erase(studioJobs_.begin() + (ptrdiff_t)ji);
    }
}

// ---------------------------------------------------------------------------
// Removing / selecting / props
// ---------------------------------------------------------------------------

void App::StudioRemoveModel(int index) {
    StudioDoc& d = *studio_;
    if (index < 0 || index >= (int)d.models.size()) return;
    // the GPU may still read this model's buffers from frames in flight
    ctx_.WaitForGpu();
    const uint32_t uid = d.models[(size_t)index]->uid;
    const std::string name = d.models[(size_t)index]->name;
    // S3: removing a part of an MMDX stage removes the whole stage (its parts, its entity and its own rig lights)
    const uint32_t stageUid = d.models[(size_t)index]->stageUid;
    if (stageUid != 0) {
        const StudioStage* stage = d.FindStage(stageUid);
        const std::string stageName = stage ? (stage->manifest ? stage->manifest->DisplayName(StageLanguage())
                                                              : stage->stageId)
                                            : name;
        // S6: the stage's bundled packs leave the registry with it (adding the stage again re-reads them), unless
        // another entity of the same stage still uses them
        if (stage && stage->manifest) {
            bool shared = false;
            for (const StudioStage& other : d.stages)
                if (&other != stage && other.manifest && other.manifest->id == stage->manifest->id) shared = true;
            if (!shared) ShaderPacks().UnregisterStagePacks(stage->manifest->id);
        }
        std::set<uint32_t> partUids;
        std::set<int> propParents;
        for (auto& m : d.models) {
            if (m->stageUid != stageUid) continue;
            partUids.insert(m->uid);
            propParents.insert((int)m->uid);
        }
        for (auto& m : d.models)
            if (m->IsProp() && propParents.count(m->attach.parent)) m->attach.parent = -1;
        d.models.erase(std::remove_if(d.models.begin(), d.models.end(),
                                      [&](const auto& m) { return partUids.count(m->uid) != 0; }),
                       d.models.end());
        d.lights.erase(std::remove_if(d.lights.begin(), d.lights.end(),
                                      [&](const SceneLight& l) { return l.stageUid == stageUid; }),
                       d.lights.end());
        d.stages.erase(std::remove_if(d.stages.begin(), d.stages.end(),
                                      [&](const StudioStage& s) { return s.uid == stageUid; }),
                       d.stages.end());
        studioStageOpen_.erase(stageUid);
        for (auto& job : studioJobs_)
            if (partUids.count(job->targetUid)) job->targetUid = 0;
        StudioClearEditState();
        d.selectedModel = -1;
        ++d.projectVersion;
        toast_ = {Tr("스테이지를 제거했어요"), stageName + "  ·  " + Tr("실행 취소 기록을 비웠어요"), {}, false,
                  timeSeconds_ + 4.0};
        LOG_INFO("studio: removed stage %s (%d parts, %d models left)", stageName.c_str(), (int)partUids.size(),
                 (int)d.models.size());
        return;
    }
    d.models.erase(d.models.begin() + index);
    for (auto& m : d.models)
        if (m->IsProp() && m->attach.parent == (int)uid) m->attach.parent = -1;  // stays where it is, in the world
    for (auto& job : studioJobs_)
        if (job->targetUid == uid) job->targetUid = 0;
    // undo steps refer to models by index: they cannot survive a removal
    StudioClearEditState();
    if (d.selectedModel == index) d.selectedModel = -1;
    else if (d.selectedModel > index) --d.selectedModel;
    ++d.projectVersion;
    toast_ = {Tr("모델을 제거했어요"), name + "  ·  " + Tr("실행 취소 기록을 비웠어요"), {}, false, timeSeconds_ + 4.0};
    LOG_INFO("studio: removed %s (%d models left)", name.c_str(), (int)d.models.size());
}

void App::StudioClearEditState() {
    StudioDoc& d = *studio_;
    d.history.Clear();
    d.selection.clear();
    d.selectedRows.clear();
    d.selectedBones.clear();
    d.activeBone = -1;
    d.collapsed.clear();
    d.expanded.clear();
    d.clipboard.clear();
    d.clipboardModel = -2;
    d.rowsKey = ~0ull;
    d.physicsFrame = -1.0f;
    d.curveEditing = false;
    d.curveBefore.clear();
    studioViewDrag_ = 0;
    studioHoverBone_ = -1;
    studioGizmoShown_ = false;
    studioKeyEdit_ = false;
    studioPoseFieldEdit_ = false;
    studioStageDragging_ = false;   // the snapshot refers to a stages list an undo clears
    studioStageBefore_.clear();
}

bool App::StudioReplaceModel(int index, StudioPackageModel& pm, std::string* note) {
    StudioDoc& d = *studio_;
    if (index < 0 || index >= (int)d.models.size() || !pm.pmx) return false;
    StudioModel& m = *d.models[(size_t)index];
    UploadBatch batch(ctx_);
    std::unique_ptr<GpuModel> gpu =
        renderer_.CreateModel(batch, *pm.pmx, pm.textures, m.IsStage() ? ModelRole::Stage : ModelRole::Character,
                              &pm.pbr, &pm.compressedTextures);
    batch.Submit();
    if (!gpu) {
        LOG_WARN("studio: GPU upload failed: %s", pm.name.c_str());
        return false;
    }
    gpu->SetMaterialBlendHints(pm.materialBlend, pm.materialBlendDefault);
    if (m.IsProp()) gpu->SetProp(true);   // the world's ground map includes the props
    // the GPU may still read the old model's buffers from frames in flight
    ctx_.WaitForGpu();
    const std::shared_ptr<const PmxModel> old = m.pmx;
    // unregistered viewport edits are keyed by bone / morph index: carry them over by name
    PoseLayer pose;
    pose.frame = m.pose.frame;
    for (const auto& [bi, v] : m.pose.bones) {
        const int nb = pm.pmx->FindBone(old->bones[(size_t)bi].name);
        if (nb >= 0) pose.bones[nb] = v;
    }
    for (const auto& [mi, w] : m.pose.morphs) {
        const int nm = pm.pmx->FindMorph(old->morphs[(size_t)mi].name);
        if (nm >= 0) pose.morphs[nm] = w;
    }
    if (pose.Empty()) pose.frame = -1;
    m.name = pm.name;
    m.libraryId = pm.libraryId;
    m.path = pm.pmx->sourcePath;
    m.pmx = pm.pmx;
    // S1b: a replaced MMDX stage part keeps its manifest / stage (the same file re-read keeps them too); S3: the
    // variant lives on the stage entity the part refers to.
    m.stageManifest = pm.stageManifest;
    m.stagePart = pm.stagePart;
    m.stageUid = pm.stageUid;
    m.stageBinding = pm.stageManifest ? MatchStageMaterialRules(pm.stageManifest->materials, *pm.pmx)
                                      : StageMaterialBinding{};
    m.stageSurfacePack = {};   // S6: resolved once the GPU model exists (below)
    m.inst = std::make_unique<ModelInstance>(pm.pmx);
    m.gpu = std::move(gpu);
    // S6: the part's bundled surface pack (resolved once; its params follow the timeline every frame)
    if (m.stageManifest) m.stageSurfacePack = ResolveStageSurfacePack(*m.stageManifest, *m.gpu);
    m.defaultPackTextureFolder = pm.defaultPackTextureFolder;
    // keys stay keyed by name; tracks the new model lacks are kept (saved / exported as they were)
    m.motion.CanonicalizeNames(*m.pmx);
    m.motion.modelName = m.pmx->name;
    m.bound.reset();
    m.boundVersion = 0;
    m.pose = std::move(pose);
    m.stageMotionApplied = 0;
    m.stageFrameApplied = -1.0f;
    m.stagePoseApplied = {};
    m.placeApplied = {};
    m.BuildRowGroups();
    m.inst->UpdatePose();
    d.TouchModel(index);
    // pose edits in the history hold bone indices of the old model
    StudioClearEditState();
    ++d.projectVersion;

    int missingBones = 0, missingMorphs = 0, orphanProps = 0;
    for (const auto& [name, keys] : m.motion.bones)
        if (!keys.empty() && m.pmx->FindBone(name) < 0) ++missingBones;
    for (const auto& [name, keys] : m.motion.morphs)
        if (!keys.empty() && m.pmx->FindMorph(name) < 0) ++missingMorphs;
    for (const auto& c : d.models)
        if (c->IsProp() && c->attach.parent == (int)m.uid && !c->attach.bone.empty() && m.pmx->FindBone(c->attach.bone) < 0)
            ++orphanProps;
    if (note) {
        note->clear();
        const auto add = [&](const std::string& t) { *note += (note->empty() ? "" : "  ·  ") + t; };
        if (missingBones) add(std::to_string(missingBones) + Tr("개 본 트랙이 새 모델에 없어요"));
        if (missingMorphs) add(std::to_string(missingMorphs) + Tr("개 모프 트랙이 새 모델에 없어요"));
        if (orphanProps) add(std::to_string(orphanProps) + Tr("개 소품의 부모 본이 새 모델에 없어요"));
    }
    LOG_INFO("studio: replaced model %d with %s (%s; unmatched tracks: %d bones, %d morphs; props without bone: %d)", index,
             pm.name.c_str(), PathToUtf8(m.path).c_str(), missingBones, missingMorphs, orphanProps);
    return true;
}

void App::StudioApplyLibraryChoices(studio::StudioModel& m) {
    if (m.kind != studio::ModelKind::Character || m.libraryId.empty()) return;
    if (m.shader.pack.empty()) m.shader = settings_.CharacterShader(m.libraryId);
    if (m.mme.mode == MmeChoice::None) m.mme = settings_.CharacterMme(m.libraryId);
}

void App::StudioSuggestShader(studio::StudioModel& m) {
    if (m.kind != studio::ModelKind::Character) return;
    if (m.shader.pack.empty() && m.gpu && !m.libraryId.empty()) SuggestShaderPack(*m.gpu, m.libraryId);
    if (!m.material.ray && m.pmx && !m.libraryId.empty())   // P5: Ray-MMD material data suggestion
        SuggestRayMaterial(m.libraryId, m.pmx->sourcePath, (int)m.pmx->materials.size());
}

void App::StudioSelectModel(int index) {
    StudioDoc& d = *studio_;
    if (index < -1 || index >= (int)d.models.size()) return;
    if (d.selectedModel == index && (index >= 0 || (d.selectedLightUid == 0 && studioSelectedWorld_ == 0))) return;
    if (index >= 0) StudioPossess(false);  // possession belongs to the camera row
    d.selectedModel = index;
    d.selectedLightUid = 0;
    studioSelectedWorld_ = 0;
    d.selection.clear();
    d.selectedRows.clear();
    d.selectedBones.clear();
    d.activeBone = -1;
    d.collapsed.clear();
    d.expanded.clear();
    d.rowsKey = ~0ull;
}

DirectX::XMFLOAT4X4 App::StudioPropRoot(const StudioModel& m) const {
    using namespace DirectX;
    const StudioDoc& d = *studio_;
    // a keyed prop is placed by the evaluated accessory key at the current frame, else by its static attach
    const PropAttach place = AccessoryPlacement(m, (float)(d.time * kMmdFps));
    const XMMATRIX parent = StudioPropParentWorld(m, place);
    // MMD draws an accessory (.x / .vac) at 10x its file units (the MME effect-object path does the same through
    // AccessoryWorld's si * 10); PMX / PMD / imported props keep their own scale.
    XMMATRIX local = PropOffsetMatrix(place);
    std::wstring ext = m.path.extension().wstring();
    for (wchar_t& c : ext) c = (wchar_t)towlower(c);
    if (ext == L".x" || ext == L".vac") local = XMMatrixMultiply(XMMatrixScaling(10.0f, 10.0f, 10.0f), local);
    XMFLOAT4X4 out;
    XMStoreFloat4x4(&out, XMMatrixMultiply(local, parent));
    return out;
}

DirectX::XMMATRIX App::StudioPropParentWorld(const StudioModel& m, const PropAttach& a) const {
    using namespace DirectX;
    const StudioDoc& d = *studio_;
    XMMATRIX parent = XMMatrixIdentity();
    const int pi = a.parent >= 0 ? d.IndexOfUid((uint32_t)a.parent) : -1;
    if (pi >= 0 && d.models[(size_t)pi].get() != &m) {
        const StudioModel& p = *d.models[(size_t)pi];
        const int bone = a.bone.empty() ? -1 : p.pmx->FindBone(a.bone);
        if (bone >= 0) parent = XMLoadFloat4x4(&p.inst->BoneWorld(bone));
        // the parent's display scale is applied after its bone worlds (ModelInstance::SetScale)
        const float s = p.inst->Scale();
        if (s != 1.0f) parent = XMMatrixMultiply(parent, XMMatrixScaling(s, s, s));
    }
    return parent;
}

PropAttach App::StudioKeepWorldAttach(const StudioModel& m, const PropAttach& from, PropAttach to) const {
    using namespace DirectX;
    // world = [accessory x10] * offset * parent world: the x10 factor is the same on both sides, so
    // offset' = offset * parentWorld(from) * inverse(parentWorld(to)).
    const XMMATRIX inv = XMMatrixInverse(nullptr, StudioPropParentWorld(m, to));
    const XMMATRIX off = XMMatrixMultiply(XMMatrixMultiply(PropOffsetMatrix(from), StudioPropParentWorld(m, from)), inv);
    XMVECTOR s, q, t;
    if (!XMMatrixDecompose(&s, &q, &t, off)) return to;
    XMStoreFloat3(&to.translation, t);
    // PropAttach has one uniform scale: a non-uniformly scaled parent keeps the average
    to.scale = std::clamp((XMVectorGetX(s) + XMVectorGetY(s) + XMVectorGetZ(s)) / 3.0f, 0.01f, 100.0f);
    // back to Euler degrees in PropOffsetMatrix's XMMatrixRotationRollPitchYaw(x, y, z) order (as SampleAccessory)
    XMFLOAT4X4 rm;
    XMStoreFloat4x4(&rm, XMMatrixRotationQuaternion(q));
    constexpr float kDeg = 57.295779513f;
    to.rotationDeg = {std::asin(std::clamp(-rm._32, -1.0f, 1.0f)) * kDeg, std::atan2(rm._31, rm._33) * kDeg,
                      std::atan2(rm._12, rm._22) * kDeg};
    return to;
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

void App::DrawStudioAddMenu() {
    using namespace ui;
    StudioDoc& d = *studio_;
    const Palette& p = P();
    const bool gridPage = studioAddPage_ == 1 || studioAddPage_ == 2;   // thumbnail pages are wider
    const float popupW = gridPage ? 520.0f : 300.0f;
    const float bodyW = gridPage ? 496.0f : 276.0f;                     // popup width minus the 12 dp padding
    ImGui::SetNextWindowSize(ImVec2(Dp(popupW), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(12.0f), Dp(12.0f)));
    if (ImGui::BeginPopup("##studioadd")) {
        // replace mode (the model menu's "모델 바꾸기"): the library lists swap that model's file instead of adding
        const int replaceIdx = studioReplaceUid_ ? d.IndexOfUid(studioReplaceUid_) : -1;
        if (replaceIdx < 0) studioReplaceUid_ = 0;
        const bool replaceMode = studioReplaceUid_ != 0;
        // list pages show a search field; the root / 장면 / 조명 / 프리셋 pages do not
        const bool withSearch = studioAddPage_ == 1 || studioAddPage_ == 2 || studioAddPage_ == 3 || studioAddPage_ == 7;
        const auto header = [&](const char* title, int backPage) {
            if (IconButton("##addback", icon::CaretLeft, Tr("뒤로"), false, 28.0f)) {
                if (replaceMode) {  // replace mode only enters the library pages directly: back closes
                    ImGui::CloseCurrentPopup();
                } else {
                    studioAddPage_ = backPage;
                }
                studioReplaceUid_ = 0;
                studioAddFilter_[0] = 0;
            }
            const ImVec2 c = ImGui::GetItemRectMin();
            Text(ImGui::GetWindowDrawList(), Font::Semibold, size::Small, ImVec2(c.x + Dp(36.0f), c.y + Dp(5.0f)), p.ink, title);
            Gap(6.0f);
            if (withSearch) {
                SearchField("##addfilter", studioAddFilter_, sizeof(studioAddFilter_), Tr("검색"), bodyW);
                Gap(6.0f);
            }
        };
        const std::string needle = ToLowerAscii(studioAddFilter_);
        const auto match = [&](const std::string& a, const std::string& b) {
            return needle.empty() || ToLowerAscii(a).find(needle) != std::string::npos ||
                   ToLowerAscii(b).find(needle) != std::string::npos;
        };
        if (studioAddPage_ == 0) {
            if (MenuItemChip("##addroot_scene", Tr("장면"), icon::PersonSimple, "›")) {
                studioAddPage_ = 4;
                studioAddFilter_[0] = 0;
            }
            if (MenuItemChip("##addroot_light", Tr("조명"), icon::Lightbulb, "›")) {
                studioAddPage_ = 5;
                studioAddFilter_[0] = 0;
            }
            if (MenuItemChip("##addroot_world", Tr("월드 이펙트"), icon::Sparkle, "›")) {
                studioAddPage_ = 7;
                studioAddFilter_[0] = 0;
            }
        } else if (studioAddPage_ == 4) {
            header(Tr("장면 추가"), 0);
            if (MenuItemChip("##addch", Tr("캐릭터"), icon::PersonSimple, "›")) { studioAddPage_ = 1; studioAddFilter_[0] = 0; }
            if (MenuItemChip("##addst", Tr("스테이지"), icon::Mountains, "›")) { studioAddPage_ = 2; studioAddFilter_[0] = 0; }
            if (MenuItemChip("##addprop", Tr("소품 (파일에서)"), icon::Cube)) {
                ImGui::CloseCurrentPopup();
                StudioAddModelDialog(ModelKind::Prop);
            }
            if (MenuItemChip("##addeff", Tr("MME 효과"), icon::Sparkle)) {
                ImGui::CloseCurrentPopup();
                StudioAddMmeObjectDialog();
            }
            MenuSeparator();
            if (MenuItemChip("##addsong", Tr("라이브러리 곡 적용"), icon::Music, "›")) { studioAddPage_ = 3; studioAddFilter_[0] = 0; }
            if (MenuItemChip("##addaudio", d.hasAudio ? Tr("음원 바꾸기 (파일)") : Tr("음원 (파일)"), icon::MusicNotes)) {
                ImGui::CloseCurrentPopup();
                StudioAudioDialog();
            }
            const char* target = d.selectedModel < 0 ? Tr("카메라") : (d.Selected() ? d.Selected()->name.c_str() : "");
            const std::string vmd = std::string(Tr("모션 VMD → ")) + target;
            if (MenuItemChip("##addvmd", vmd.c_str(), icon::FilmStrip)) {
                ImGui::CloseCurrentPopup();
                StudioImportVmd();
            }
        } else if (studioAddPage_ == 5) {
            header(Tr("조명 추가"), 0);
            if (MenuItemChip("##addpreset", Tr("조명 프리셋 불러오기"), icon::Sliders, "›")) {
                studioAddPage_ = 6;
                studioAddFilter_[0] = 0;
            }
            MenuSeparator();
            if (MenuItemChip("##add_pt", Tr("점광원"), icon::Lightbulb)) {
                ImGui::CloseCurrentPopup();
                StudioAddLight(LightKind::Point);
            }
            if (MenuItemChip("##add_sp", Tr("스팟"), icon::Aperture)) {
                ImGui::CloseCurrentPopup();
                StudioAddLight(LightKind::Spot);
            }
            if (MenuItemChip("##add_ar", Tr("면광원"), icon::Image)) {
                ImGui::CloseCurrentPopup();
                StudioAddLight(LightKind::Area);
            }
            if (MenuItemChip("##add_fv", Tr("안개 볼륨"), icon::Globe)) {
                ImGui::CloseCurrentPopup();
                StudioAddLight(LightKind::FogVolume);
            }
            bool hasSun = false, hasAmbient = false, hasSky = false;
            for (const auto& l : d.lights) {
                if (l.kind == LightKind::Sun) hasSun = true;
                if (l.kind == LightKind::Ambient) hasAmbient = true;
                if (l.kind == LightKind::Sky) hasSky = true;
            }
            if (!hasSky) {
                if (MenuItemChip("##add_sky", Tr("하늘"), icon::Sun)) {
                    ImGui::CloseCurrentPopup();
                    StudioAddLight(LightKind::Sky);
                }
            }
            if (!hasSun) {
                if (MenuItemChip("##add_sun", Tr("메인 조명"), icon::Sun)) {
                    ImGui::CloseCurrentPopup();
                    StudioAddLight(LightKind::Sun);
                }
            }
            if (!hasAmbient) {
                if (MenuItemChip("##add_amb", Tr("환경광"), icon::Globe)) {
                    ImGui::CloseCurrentPopup();
                    StudioAddLight(LightKind::Ambient);
                }
            }
        } else if (studioAddPage_ == 6) {
            header(Tr("조명 프리셋 불러오기"), 5);
            if (MenuItemChip("##pre_0", Tr("스튜디오"), icon::Sun)) {
                studioLightPresetPending_ = 0;
                ImGui::CloseCurrentPopup();
            }
            if (MenuItemChip("##pre_1", Tr("노을"), icon::Sun)) {
                studioLightPresetPending_ = 1;
                ImGui::CloseCurrentPopup();
            }
            if (MenuItemChip("##pre_2", Tr("콘서트"), icon::MicrophoneStage)) {
                studioLightPresetPending_ = 2;
                ImGui::CloseCurrentPopup();
            }
            if (MenuItemChip("##pre_3", Tr("밤"), icon::Moon)) {
                studioLightPresetPending_ = 3;
                ImGui::CloseCurrentPopup();
            }
        } else if (studioAddPage_ == 7) {
            header(Tr("월드 이펙트 추가"), 0);
            int shown = 0;
            for (const ShaderPack& pk : ShaderPacks().Packs()) {
                if (pk.type != PackType::World || !PackUsable(&pk)) continue;
                const std::string name = pk.name.Get(PackLanguage());
                if (!match(name, pk.id)) continue;
                ++shown;
                ImGui::PushID(pk.id.c_str());
                if (MenuItemChip("##worldadd", name.c_str(), icon::Sparkle)) {
                    ImGui::CloseCurrentPopup();
                    StudioAddWorld(pk.id);
                }
                ImGui::PopID();
            }
            if (shown == 0) {
                PushFont(Font::Regular, size::Small);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
                ImGui::TextUnformatted(needle.empty() ? Tr("설치된 월드 이펙트가 없습니다") : Tr("검색 결과가 없습니다"));
                ImGui::PopStyleColor();
                PopFont();
            }
        } else if (studioAddPage_ == 1 || studioAddPage_ == 2) {
            const bool chars = studioAddPage_ == 1;
            const uint32_t replaceUid = studioReplaceUid_;
            const std::string title = replaceUid ? std::string(Tr("모델 바꾸기 · ")) + d.models[(size_t)replaceIdx]->name
                                                 : std::string(chars ? Tr("캐릭터 추가") : Tr("스테이지 추가"));
            header(title.c_str(), 4);
            {
                // grid density control: number of thumbnail columns (scales the tile size), a minus / N / plus stepper
                PushFont(Font::Regular, size::Caption);
                ImGui::TextUnformatted(Tr("미리보기 열 수"));
                ImGui::SameLine();
                const float stepH = Dp(30.0f);
                ImGui::PushID("##addgridcols");
                const float stepY = ImGui::GetCursorScreenPos().y + (stepH - Dp(22.0f)) * 0.5f;
                if (IconButton("##minus", icon::Minus, Tr("열 줄이기"), false, 22.0f) && studioAddGridCols_ > 2)
                    --studioAddGridCols_;
                ImGui::SameLine(0, Dp(6.0f));
                {
                    char label[32];
                    std::snprintf(label, sizeof(label), Tr("열 %d"), studioAddGridCols_);
                    const ImVec2 ts = TextSize(Font::Semibold, size::Small, label);
                    const ImVec2 at(ImGui::GetCursorScreenPos().x, stepY + (Dp(22.0f) - ts.y) * 0.5f);
                    Text(ImGui::GetWindowDrawList(), Font::Semibold, size::Small, at, p.ink2, label);
                    ImGui::SetCursorScreenPos(ImVec2(at.x, stepY));
                    ImGui::Dummy(ImVec2(std::max(ts.x, Dp(40.0f)), Dp(22.0f)));
                    ImGui::SameLine(0, Dp(6.0f));
                }
                if (IconButton("##plus", icon::Plus, Tr("열 늘리기"), false, 22.0f) && studioAddGridCols_ < 6)
                    ++studioAddGridCols_;
                ImGui::PopID();
                studioAddGridCols_ = std::clamp(studioAddGridCols_, 2, 6);
                PopFont();
                Gap(4.0f);
            }
            if (replaceUid) {
                PushFont(Font::Regular, size::Caption);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + Dp(bodyW));
                ImGui::TextWrapped("%s", Tr("모션 키 · 배치 · 셰이더 · 소품 연결은 그대로 두고 모델만 바꿔요"));
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
                PopFont();
                Gap(4.0f);
            }
            ImGui::BeginChild("##addlist", ImVec2(0, Dp(300.0f)), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            studioThumbsShown_ = true;
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float inset = Dp(4.0f);
                const float availW = ImGui::GetContentRegionAvail().x - inset * 2.0f - Dp(10.0f);
                const ImVec2 origin(ImGui::GetCursorScreenPos().x + inset, ImGui::GetCursorScreenPos().y + inset);
                const int cols = std::clamp(studioAddGridCols_, 2, 6);
                const float cgap = Dp(10.0f);
                const float cw = (availW - cgap * (cols - 1)) / cols;
                const float boxH = cw * 0.75f;                          // thumbnail surface box
                const float capH = Dp(34.0f);                           // room for the name below
                const float r = Dp(12.0f);
                const std::vector<int> order = LibraryOrder(chars ? 'c' : 's');
                const int n = (int)order.size();
                float contentH = 0;
                int shown = 0;
                for (const int i : order) {
                    const std::string& name = chars ? library_.characters[(size_t)i].displayName : library_.stages[(size_t)i].displayName;
                    const std::string& id = chars ? library_.characters[(size_t)i].id : library_.stages[(size_t)i].id;
                    if (!match(name, id)) continue;
                    const int col = shown % cols, row = shown / cols;
                    ++shown;
                    const ImVec2 cardPos(origin.x + col * (cw + cgap), origin.y + row * (boxH + capH + cgap));
                    const ImVec2 cardEnd(cardPos.x + cw, cardPos.y + boxH + capH);
                    contentH = std::max(contentH, cardEnd.y - origin.y);
                    if (!ImGui::IsRectVisible(ImVec2(cardPos.x, cardPos.y - Dp(20.0f)), ImVec2(cardEnd.x, cardEnd.y + Dp(20.0f)))) continue;
                    ImGui::PushID(i);
                    const std::string key = (chars ? "c:" : "s:") + id;
                    const uint64_t tex = chars ? CharacterThumb(i) : StageThumb(i);
                    uint32_t iw = 0, ih = 0;
                    thumbs_.Size(key, iw, ih);
                    const ImVec2 ta(cardPos.x, cardPos.y), tb(cardPos.x + cw, cardPos.y + boxH);
                    ImGui::SetCursorScreenPos(cardPos);
                    const bool clicked = ImGui::InvisibleButton("##card", ImVec2(cw, boxH + capH));
                    const bool hovered = ImGui::IsItemHovered();
                    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    const float hv = Anim(ImGui::GetID("##hv"), hovered);
                    dl->AddRectFilled(ta, tb, p.sunken, r);             // subtle surface background while loading
                    if (tex) {
                        const float aspect = (iw && ih) ? (float)iw / (float)ih : cw / boxH;
                        const float boxAspect = cw / boxH;
                        const float dw = aspect > boxAspect ? cw : boxH * aspect;
                        const float dh = aspect > boxAspect ? cw / aspect : boxH;
                        const ImVec2 ia(ta.x + (cw - dw) * 0.5f, ta.y + (boxH - dh) * 0.5f);
                        dl->AddImageRounded(ImTextureRef(tex), ia, ImVec2(ia.x + dw, ia.y + dh), ImVec2(0, 0), ImVec2(1, 1),
                                            IM_COL32_WHITE, r);
                    } else {   // placeholder icon until the render finishes
                        Icon(dl, chars ? icon::PersonSimple : icon::Mountains, std::clamp(cw * 0.22f / Dpi(), 12.0f, 40.0f),
                             ImVec2((ta.x + tb.x) * 0.5f, (ta.y + tb.y) * 0.5f), WithAlpha(p.ink3, 0.7f));
                    }
                    if (hv > 0.01f) {
                        dl->AddRectFilled(ta, tb, WithAlpha(p.accent, 0.10f * hv), r);
                        dl->AddRect(ta, tb, WithAlpha(p.accent, 0.55f * hv), r, 0, Dp(1.5f));
                    }
                    // single-line name, ellipsized
                    TextEllipsis(dl, Font::Regular, size::Small, ImVec2(cardPos.x + Dp(2.0f), cardEnd.y - Dp(22.0f)),
                                 cardEnd.x - Dp(2.0f), hovered ? p.ink : p.ink2, name.c_str());
                    ImGui::PopID();
                    if (clicked) {
                        ImGui::CloseCurrentPopup();
                        if (chars) StudioAddLibraryCharacter(i, replaceUid);
                        else StudioAddLibraryStage(i, replaceUid);
                    }
                }
                if (shown == 0) {
                    PushFont(Font::Regular, size::Small);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
                    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + Dp(40.0f)));
                    ImGui::TextUnformatted(n == 0 ? Tr("라이브러리에 없어요") : Tr("검색 결과가 없습니다"));
                    ImGui::PopStyleColor();
                    PopFont();
                    contentH = Dp(120.0f);
                }
                ImGui::SetCursorScreenPos(origin);
                ImGui::Dummy(ImVec2(availW, contentH + inset * 2.0f));
            }
            ImGui::EndChild();
            MenuSeparator();
            if (Button("##addfile", Tr("파일에서 열기…"), icon::FolderOpen, ButtonKind::Secondary, ImVec2(bodyW, 36.0f))) {
                ImGui::CloseCurrentPopup();
                StudioAddModelDialog(chars ? ModelKind::Character : ModelKind::Stage, replaceUid);
            }
        } else {
            header(Tr("라이브러리 곡 적용"), 4);
            const StudioModel* sel = d.Selected();
            const std::string hint = sel && sel->kind == ModelKind::Character
                                         ? std::string(Tr("댄스 → ")) + sel->name + Tr(", 카메라와 음원도 함께")
                                         : std::string(Tr("카메라와 음원만 (캐릭터를 선택하면 댄스도)"));
            PushFont(Font::Regular, size::Caption);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + Dp(276.0f));
            ImGui::TextWrapped("%s", hint.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            PopFont();
            Gap(4.0f);
            ImGui::BeginChild("##songlist", ImVec2(0, Dp(300.0f)), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            int shown = 0;
            for (const int i : LibraryOrder('m')) {
                const SongAsset& s = library_.songs[(size_t)i];
                if (!match(s.displayName, s.id)) continue;
                ++shown;
                ImGui::PushID(i);
                if (MenuItemChip("##song", s.displayName.c_str(), icon::Music)) {
                    ImGui::CloseCurrentPopup();
                    StudioApplyLibrarySong(i);
                }
                ImGui::PopID();
            }
            if (shown == 0) {
                PushFont(Font::Regular, size::Small);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
                ImGui::TextUnformatted(library_.songs.empty() ? Tr("라이브러리에 없어요") : Tr("검색 결과가 없습니다"));
                ImGui::PopStyleColor();
                PopFont();
            }
            ImGui::EndChild();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

void App::StudioCommitAudioOffset(double from, double to) {
    StudioDoc& d = *studio_;
    if (from == to) return;
    d.audioOffset = from;  // the command applies `to` itself (end frame included)
    d.audioEndFrame = (float)((audio_.DurationSeconds() + from) * kMmdFps);
    d.history.Push(std::make_unique<AudioOffsetCommand>(d, from, to));
    StudioSeekAudio();
}

// The audio position lock (the timeline lane's lock button, the audio menu): a project setting, not an undo step.
void App::StudioSetAudioLocked(bool locked) {
    StudioDoc& d = *studio_;
    if (d.audioLocked == locked) return;
    d.audioLocked = locked;
    ++d.projectVersion;
}

// The audio menu (the outliner's audio row, a click on the timeline's audio lane): offset, placement shortcuts, the
// lane switch, replace / remove. Inside an open popup.
void App::DrawStudioAudioMenuItems() {
    using namespace ui;
    StudioDoc& d = *studio_;
    bool locked = d.audioLocked;
    if (Switch("##audiolock", Tr("음원 위치 고정"), &locked)) StudioSetAudioLocked(locked);
    Tooltip(Tr("켜면 타임라인에서 음원을 드래그해도 움직이지 않아요 (오프셋 변경도 막힘)"));
    Gap(6.0f);
    ImGui::BeginDisabled(d.audioLocked);
    SectionLabel(Tr("음원 오프셋 (초)"));
    float off = (float)d.audioOffset;
    ImGui::SetNextItemWidth(-1.0f);
    PushFont(Font::Regular, size::Small);
    if (ImGui::DragFloat("##audiooffset", &off, 1.0f / (float)kMmdFps, -600.0f, 600.0f, "%+.3f")) {
        d.audioOffset = off;
        d.audioEndFrame = (float)((audio_.DurationSeconds() + d.audioOffset) * kMmdFps);
        StudioSeekAudio();
    }
    if (ImGui::IsItemActivated()) studioAudioOffsetFrom_ = d.audioOffset;
    if (ImGui::IsItemDeactivatedAfterEdit()) StudioCommitAudioOffset(studioAudioOffsetFrom_, d.audioOffset);
    PopFont();
    Tooltip(Tr("음원이 타임라인의 이 시간에 시작해요 (양수: 늦게, 음수: 앞부분을 건너뜀)"));
    Gap(6.0f);
    if (MenuItemChip("##audioatplayhead", Tr("재생 헤드에서 시작"), icon::CaretLineRight)) {
        ImGui::CloseCurrentPopup();
        StudioCommitAudioOffset(d.audioOffset, d.Frame() / (double)kMmdFps);
    }
    ImGui::BeginDisabled(d.audioOffset == 0.0);
    if (MenuItemChip("##audiooffsetzero", Tr("오프셋 0으로"), icon::ArrowCcw)) {
        ImGui::CloseCurrentPopup();
        StudioCommitAudioOffset(d.audioOffset, 0.0);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();  // the lock
    Gap(6.0f);
    Switch("##showwaveform", Tr("타임라인에 음원 행 표시"), &d.showWaveform);
    Gap(8.0f);
    if (MenuItemChip("##audioreplace", Tr("음원 바꾸기…"), icon::FolderOpen)) {
        ImGui::CloseCurrentPopup();
        StudioAudioDialog();
    }
    if (MenuItemChip("##audioremove", Tr("음원 제거"), icon::Trash)) {
        ImGui::CloseCurrentPopup();
        StudioSetAudio({});
    }
}

void App::DrawStudioModelMenu(int index) {
    using namespace ui;
    StudioDoc& d = *studio_;
    const Palette& p = P();
    ImGui::SetNextWindowSize(ImVec2(Dp(index == -2 ? 280.0f : 240.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(12.0f), Dp(12.0f)));
    if (ImGui::BeginPopup("##modelmenu")) {
        if (index == -2) {
            DrawStudioAudioMenuItems();
        } else if (index >= 0 && index < (int)d.models.size()) {
            StudioModel& m = *d.models[(size_t)index];
            TextEllipsis(ImGui::GetWindowDrawList(), Font::Semibold, size::Small, ImGui::GetCursorScreenPos(),
                         ImGui::GetCursorScreenPos().x + Dp(216.0f), p.ink2, m.name.c_str());
            Gap(24.0f);
            if (MenuItemChip("##rename", Tr("이름 바꾸기"), icon::PencilSimple)) {
                studioRenameModel_ = index;
                std::snprintf(studioRenameBuf_, sizeof(studioRenameBuf_), "%s", m.name.c_str());
                ImGui::CloseCurrentPopup();
            }
            if (MenuItemChip("##mreplace", m.IsProp() ? Tr("모델 파일 바꾸기…") : Tr("모델 바꾸기…"), icon::ArrowCw)) {
                ImGui::CloseCurrentPopup();
                if (m.IsProp()) {
                    StudioAddModelDialog(ModelKind::Prop, m.uid);
                } else {  // the "+" popup's library list in replace mode (with its file button)
                    studioReplaceUid_ = m.uid;
                    studioAddPage_ = m.IsStage() ? 2 : 1;
                    studioOpenAdd_ = true;
                }
            }
            Tooltip(Tr("모션 키 · 배치 · 셰이더는 그대로 두고 모델만 바꿔요"));
            {   // stages take motions too (moving stage parts: keyed stages are re-posed every frame)
                if (MenuItemChip("##mimport", Tr("모션 VMD 불러오기…"), icon::DownloadSimple)) {
                    ImGui::CloseCurrentPopup();
                    StudioSelectModel(index);
                    StudioImportVmd();
                }
                if (MenuItemChip("##mexport", Tr("모션 VMD 내보내기…"), icon::Export)) {
                    ImGui::CloseCurrentPopup();
                    StudioSelectModel(index);
                    StudioExportVmd();
                }
                if (m.kind == ModelKind::Character &&
                    MenuItemChip("##mbake", Tr("물리 굽기…"), icon::Atom)) {
                    ImGui::CloseCurrentPopup();
                    StudioSelectModel(index);
                    StudioOpenBakeDialog();
                }
                if (m.kind == ModelKind::Character &&
                    MenuItemChip("##mrestpose", Tr("팔 레스트 포즈 보정…"), icon::Person)) {
                    ImGui::CloseCurrentPopup();
                    StudioSelectModel(index);
                    StudioOpenRestPoseDialog();
                }
            }
            if (MenuItemChip("##mexplore", Tr("탐색기에서 보기"), icon::FolderOpen) && !m.path.empty()) {
                const std::wstring args = L"/select,\"" + m.path.lexically_normal().wstring() + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                ImGui::CloseCurrentPopup();
            }
            MenuSeparator();
            if (MenuItemChip("##remove", Tr("제거…"), icon::Trash)) {
                studioRemoveModel_ = index;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    // rename
    if (studioRenameModel_ >= 0) {
        if (studioRenameModel_ >= (int)d.models.size()) studioRenameModel_ = -1;
        else if (!ImGui::IsPopupOpen("##renamemodel")) ImGui::OpenPopup("##renamemodel");
    }
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(Dp(380.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(22.0f), Dp(20.0f)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(p.surface));
    if (ImGui::BeginPopupModal("##renamemodel", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool enter = TextField("##renamefield", Tr("모델 이름"), studioRenameBuf_, sizeof(studioRenameBuf_), 336.0f) &&
                           ImGui::IsKeyPressed(ImGuiKey_Enter);
        Gap(12.0f);
        bool close = false;
        if (Button("##renamecancel", Tr("취소"), nullptr, ButtonKind::Secondary, ImVec2(162.0f, 38.0f))) close = true;
        ImGui::SameLine(0, Dp(12.0f));
        if (Button("##renameok", Tr("확인"), icon::Check, ButtonKind::Primary, ImVec2(162.0f, 38.0f)) || enter ||
            ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            if (studioRenameModel_ >= 0 && studioRenameModel_ < (int)d.models.size() && studioRenameBuf_[0] &&
                d.models[(size_t)studioRenameModel_]->name != studioRenameBuf_) {
                d.models[(size_t)studioRenameModel_]->name = studioRenameBuf_;
                ++d.projectVersion;
            }
            close = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) close = true;
        if (close) {
            studioRenameModel_ = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();

    // remove confirmation (removal cannot be undone: the history refers to models by index)
    if (studioRemoveModel_ >= 0) {
        if (studioRemoveModel_ >= (int)d.models.size()) studioRemoveModel_ = -1;
        else if (!ImGui::IsPopupOpen("##removemodel")) ImGui::OpenPopup("##removemodel");
    }
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(Dp(400.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(24.0f), Dp(22.0f)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(p.surface));
    if (ImGui::BeginPopupModal("##removemodel", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 c = ImGui::GetCursorScreenPos();
        const std::string name = studioRemoveModel_ >= 0 && studioRemoveModel_ < (int)d.models.size()
                                     ? d.models[(size_t)studioRemoveModel_]->name : std::string();
        TextEllipsis(dl, Font::Semibold, size::Title, c, c.x + Dp(352.0f), p.ink,
                     (std::string(Tr("모델 제거: ")) + name).c_str());
        Text(dl, Font::Regular, size::Small, ImVec2(c.x, c.y + Dp(30.0f)), p.ink2, Tr("모션도 함께 사라지고, 실행 취소 기록이 지워집니다."));
        ImGui::Dummy(ImVec2(0, Dp(64.0f)));
        bool close = false;
        if (Button("##removecancel", Tr("취소"), nullptr, ButtonKind::Secondary, ImVec2(170.0f, 40.0f))) close = true;
        ImGui::SameLine(0, Dp(12.0f));
        if (Button("##removeok", Tr("제거"), icon::Trash, ButtonKind::Danger, ImVec2(170.0f, 40.0f))) {
            StudioRemoveModel(studioRemoveModel_);
            close = true;
        }
        if (close) {
            studioRemoveModel_ = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// A prop field gesture whose field went away before it saw its end (DrawStudio, once no item is active; or another
// gesture starting): the non-key path wrote the attach live, so that change is one undo step; the key path writes
// its value so far into the key at the frame the gesture started on.
void App::StudioEndPropGesture() {
    if (!studioPropDragging_) return;
    studioPropDragging_ = false;
    StudioDoc& d = *studio_;
    const int i = d.IndexOfUid(studioPropDragModel_);
    if (i < 0) return;
    if (studioPropDragKey_) {
        if (!(studioPropDragValue_ == studioPropDragBefore_))
            StudioCommitPropKey(studioPropDragModel_, studioPropDragFrame_, studioPropDragValue_, Tr("소품 키 편집"));
        return;
    }
    const PropAttach& now = d.models[(size_t)i]->attach;
    if (!(studioPropDragBefore_ == now))
        d.history.Push(std::make_unique<PropAttachCommand>(d, studioPropDragModel_, studioPropDragBefore_, now));
}

void App::DrawStudioPropPanel(float w) {
    using namespace ui;
    StudioDoc& d = *studio_;
    StudioModel* m = d.Selected();
    if (!m || !m->IsProp()) return;
    const Palette& p = P();
    ImDrawList* cdl = ImGui::GetWindowDrawList();
    const bool keyed = !m->motion.accessory.empty();
    ImGui::Dummy(ImVec2(w, Dp(6.0f)));
    {
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Text(cdl, Font::Semibold, size::Caption, c, p.ink3, Tr("배치 (부모 본에 붙이기)"));
        if (keyed) {
            char kb[64];
            std::snprintf(kb, sizeof(kb), Tr("키 %d개"), (int)m->motion.accessory.size());
            const float tw = TextSize(Font::Semibold, size::Caption, Tr("배치 (부모 본에 붙이기)")).x;
            Text(cdl, Font::Regular, size::Caption, ImVec2(c.x + tw + Dp(8.0f), c.y + Dp(1.0f)), p.accent, kb);
        }
        ImGui::Dummy(ImVec2(w, Dp(20.0f)));
    }
    // A gesture of this prop keeps its path and frame to its end (the playhead may move meanwhile: playback, a key
    // jump), so it never writes the start frame's placement into another frame's key.
    const bool ownGesture = studioPropDragging_ && studioPropDragModel_ == m->uid;
    const int editFrame = ownGesture ? studioPropDragFrame_ : d.Frame();
    const bool keyHere = FindKey(m->motion.accessory, editFrame) != nullptr;
    // a keyed prop with auto-key: the fields edit the key at the playhead
    const bool editKey = ownGesture ? studioPropDragKey_ : keyed && (keyHere || d.autoKey);
    const PropAttach cur = AccessoryPlacement(*m, (float)editFrame);
    const PropAttach before = editKey ? cur : m->attach;
    // the key path writes nothing until the gesture ends: its fields keep the gesture's value so far
    PropAttach a = ownGesture && editKey ? studioPropDragValue_ : before;
    const int parentIndex = a.parent >= 0 ? d.IndexOfUid((uint32_t)a.parent) : -1;
    const StudioModel* parent = parentIndex >= 0 ? d.models[(size_t)parentIndex].get() : nullptr;
    bool commit = false;  // push one undo step now (combo picks, chips, the end of a drag)
    const auto row = [&](const char* label, auto&& widget) {
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Text(cdl, Font::Regular, size::Small, ImVec2(c.x, c.y + Dp(5.0f)), p.ink3, label);
        ImGui::SetCursorScreenPos(ImVec2(c.x + Dp(64.0f), c.y));
        ImGui::SetNextItemWidth(w - Dp(64.0f));
        PushFont(Font::Regular, size::Small);
        // combo arrow boxes take the button colours: keep them in the field's tone
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(p.sunken));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(Mix(p.sunken, p.lineStrong, 0.35f)));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink));
        widget();
        ImGui::PopStyleColor(3);
        PopFont();
        ImGui::Dummy(ImVec2(w, Dp(4.0f)));
    };
    row(Tr("부모"), [&] {
        if (ImGui::BeginCombo("##propparent", parent ? parent->name.c_str() : Tr("월드 (없음)"))) {
            if (ImGui::Selectable(Tr("월드 (없음)"), !parent)) { a.parent = -1; a.bone.clear(); commit = true; }
            for (int i = 0; i < (int)d.models.size(); ++i) {
                const StudioModel& o = *d.models[(size_t)i];
                if (o.IsProp()) continue;  // one level: props follow characters / stages
                ImGui::PushID(i);
                if (ImGui::Selectable(o.name.c_str(), parent == &o) && parent != &o) {
                    a.parent = (int)o.uid;
                    // a character's right wrist is the usual place for a hand-held prop
                    a.bone = o.kind == ModelKind::Character && o.pmx->FindBone("\xE5\x8F\xB3\xE6\x89\x8B\xE9\xA6\x96") >= 0
                                 ? "\xE5\x8F\xB3\xE6\x89\x8B\xE9\xA6\x96" : "";
                    commit = true;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    });
    if (parent) {
        row(Tr("본"), [&] {
            static char filter[64] = {};
            if (ImGui::BeginCombo("##propbone", a.bone.empty() ? Tr("원점") : a.bone.c_str(), ImGuiComboFlags_HeightLarge)) {
                if (ImGui::IsWindowAppearing()) {
                    filter[0] = 0;
                    ImGui::SetKeyboardFocusHere();
                }
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::InputTextWithHint("##bonefilter", Tr("본 검색"), filter, sizeof(filter));
                const std::string needle = ToLowerAscii(filter);
                if (needle.empty() && ImGui::Selectable(Tr("원점"), a.bone.empty())) { a.bone.clear(); commit = true; }
                for (size_t b = 0; b < parent->pmx->bones.size(); ++b) {
                    const std::string& bn = parent->pmx->bones[b].name;
                    if (!needle.empty() && ToLowerAscii(bn).find(needle) == std::string::npos) continue;
                    ImGui::PushID((int)b);
                    if (ImGui::Selectable(bn.c_str(), bn == a.bone)) { a.bone = bn; commit = true; }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        });
        // quick picks for characters (MMD's usual accessory parents)
        if (parent->kind == ModelKind::Character) {
            struct Pick { const char* label; const char* bone; };
            const Pick picks[] = {{Tr("오른손"), "\xE5\x8F\xB3\xE6\x89\x8B\xE9\xA6\x96"},
                                  {Tr("왼손"), "\xE5\xB7\xA6\xE6\x89\x8B\xE9\xA6\x96"},
                                  {Tr("머리"), "\xE9\xA0\xAD"}};
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + Dp(64.0f), ImGui::GetCursorScreenPos().y));
            const float chipW = ((w - Dp(64.0f)) / Dpi() - 8.0f) / 3.0f;
            for (int i = 0; i < 3; ++i) {
                if (parent->pmx->FindBone(picks[i].bone) < 0) continue;
                if (i) ImGui::SameLine(0, Dp(4.0f));
                ImGui::PushID(i);
                if (Chip("##bonepick", picks[i].label, nullptr, a.bone == picks[i].bone, chipW)) { a.bone = picks[i].bone; commit = true; }
                ImGui::PopID();
            }
            ImGui::Dummy(ImVec2(w, Dp(4.0f)));
        }
    }
    // a new parent / bone keeps the prop where it is in the world (the offset absorbs the new bone's transform)
    if (commit && (a.parent != before.parent || a.bone != before.bone)) a = StudioKeepWorldAttach(*m, before, a);
    // One undo step per drag / typed value: the gesture keeps the attach it started from (the non-key path writes the
    // attach live, so this frame's `before` is no longer the gesture's start) and ends after this frame's value is in.
    const auto beginGesture = [&] {
        if (studioPropDragging_ && studioPropDragModel_ == m->uid) return;
        StudioEndPropGesture();  // another prop's gesture still open: record it first
        studioPropDragging_ = true;
        studioPropDragKey_ = editKey;
        studioPropDragModel_ = m->uid;
        studioPropDragFrame_ = editFrame;
        studioPropDragBefore_ = before;
        studioPropDragValue_ = before;
    };
    bool dragEnded = false;
    const auto dragRow = [&](const char* label, auto&& widget) {
        row(label, [&] {
            widget();
            if (ImGui::IsItemActivated()) beginGesture();
            if (ItemEditEnded()) dragEnded = true;
        });
    };
    const PropAttach fieldsStart = a;
    dragRow(Tr("위치"), [&] { ImGui::DragFloat3("##propt", &a.translation.x, 0.02f, 0.0f, 0.0f, "%.2f"); });
    dragRow(Tr("회전"), [&] { ImGui::DragFloat3("##propr", &a.rotationDeg.x, 0.25f, 0.0f, 0.0f, "%.1f°"); });
    dragRow(Tr("크기"), [&] { ImGui::DragFloat("##props", &a.scale, 0.005f, 0.01f, 100.0f, "%.3f"); });
    a.scale = std::clamp(a.scale, 0.01f, 100.0f);
    // a change opens the gesture when none is open: a field activated as another field's gesture ends only joins it
    if (!(a == fieldsStart)) beginGesture();
    const bool gesture = studioPropDragging_ && studioPropDragModel_ == m->uid;
    if (gesture) studioPropDragValue_ = a;
    // a keyed prop with auto-key: a finished placement edit writes the accessory key at the playhead (undoable);
    // without keys (or with auto-key off) the static attach is edited, as before.
    const auto commitPlacement = [&](const PropAttach& from) {
        if (editKey) {
            StudioCommitPropKey(m->uid, editFrame, a, Tr("소품 키 편집"));
        } else {
            if (!(a == from)) d.history.Push(std::make_unique<PropAttachCommand>(d, m->uid, from, a));
        }
    };
    if (!editKey && !(a == m->attach)) m->attach = a;  // live while dragging (the non-key path); the undo step is pushed below
    if (commit) {
        commitPlacement(before);
    } else if (dragEnded && gesture) {
        studioPropDragging_ = false;
        commitPlacement(studioPropDragBefore_);
    }
    ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + Dp(64.0f), ImGui::GetCursorScreenPos().y));
    if (Button("##propreset", Tr("배치 초기화"), icon::ArrowCcw, ButtonKind::Ghost, ImVec2((w - Dp(64.0f)) / Dpi(), 32.0f))) {
        PropAttach reset;
        reset.parent = m->attach.parent;
        reset.bone = m->attach.bone;
        if (!(reset == m->attach)) d.history.Push(std::make_unique<PropAttachCommand>(d, m->uid, m->attach, reset));
    }
    ImGui::Dummy(ImVec2(w, Dp(4.0f)));
    DrawStudioAccessorySection(w);
}

void App::StudioCommitPlace(uint32_t uid, const PropAttach& before, const PropAttach& after) {
    if (before == after) return;
    studio_->history.Push(std::make_unique<PropAttachCommand>(*studio_, uid, before, after, true));
}

// A character's or stage's place in the world (Unity-style transform): position, rotation, scale. Live while
// dragging a field, one undo step per drag / typed value. The viewport gizmo (StudioViewportPose) edits the same data.
void App::DrawStudioPlacePanel(float w) {
    using namespace ui;
    StudioDoc& d = *studio_;
    StudioModel* m = d.Selected();
    if (!m || m->IsProp()) return;
    const Palette& p = P();
    ImDrawList* cdl = ImGui::GetWindowDrawList();
    ImGui::Dummy(ImVec2(w, Dp(6.0f)));
    {
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Text(cdl, Font::Semibold, size::Caption, c, p.ink3, Tr("트랜스폼"));
        ImGui::Dummy(ImVec2(w, Dp(20.0f)));
    }
    PropAttach a = m->place;
    bool dragEnded = false;
    // a gesture starts from this placement of this model (DrawStudio commits one whose field goes away)
    const auto beginGesture = [&] {
        if (studioPlaceDragging_) return;
        studioPlaceDragging_ = true;
        studioPlaceBefore_ = m->place;
        studioPlaceModel_ = m->uid;
    };
    const auto dragRow = [&](const char* label, auto&& widget) {
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Text(cdl, Font::Regular, size::Small, ImVec2(c.x, c.y + Dp(5.0f)), p.ink3, label);
        ImGui::SetCursorScreenPos(ImVec2(c.x + Dp(64.0f), c.y));
        ImGui::SetNextItemWidth(w - Dp(64.0f));
        PushFont(Font::Regular, size::Small);
        widget();
        PopFont();
        if (ImGui::IsItemActivated()) beginGesture();
        if (ItemEditEnded()) dragEnded = true;
        ImGui::Dummy(ImVec2(w, Dp(4.0f)));
    };
    dragRow(Tr("위치"), [&] { ImGui::DragFloat3("##placet", &a.translation.x, 0.05f, 0.0f, 0.0f, "%.2f"); });
    dragRow(Tr("회전"), [&] { ImGui::DragFloat3("##placer", &a.rotationDeg.x, 0.5f, 0.0f, 0.0f, "%.1f°"); });
    dragRow(Tr("크기"), [&] { ImGui::DragFloat("##places", &a.scale, 0.005f, 0.01f, 100.0f, "%.3f"); });
    a.scale = std::clamp(a.scale, 0.01f, 100.0f);
    if (!(a == m->place)) {
        // a change opens the gesture when none is open: a field activated as another field's gesture ends only joins it
        beginGesture();
        m->place = a;
    }
    if (dragEnded && studioPlaceDragging_ && studioViewDrag_ != 6) {
        studioPlaceDragging_ = false;
        StudioCommitPlace(m->uid, studioPlaceBefore_, m->place);
    }
    ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + Dp(64.0f), ImGui::GetCursorScreenPos().y));
    if (Button("##placereset", Tr("트랜스폼 초기화"), icon::ArrowCcw, ButtonKind::Ghost, ImVec2((w - Dp(64.0f)) / Dpi(), 32.0f))) {
        const PropAttach before = m->place;
        m->place = PropAttach{};
        StudioCommitPlace(m->uid, before, m->place);
    }
    ImGui::Dummy(ImVec2(w, Dp(4.0f)));
}

void App::DrawStudioUnsavedPrompt() {
    using namespace ui;
    if (!studioLeaveConfirm_ || !studio_) return;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::OpenPopup("##leavestudio");
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(Dp(460.0f), 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(24.0f), Dp(22.0f)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(P().surface));
    StudioAction run = StudioAction::None;
    bool save = false;
    if (ImGui::BeginPopupModal("##leavestudio", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Text(dl, Font::Semibold, size::Title, c, P().ink, Tr("저장하지 않은 편집이 있어요"));
        Text(dl, Font::Regular, size::Small, ImVec2(c.x, c.y + Dp(30.0f)), P().ink2,
             Tr("저장하지 않으면 마지막 저장 이후의 변경 사항이 사라집니다."));
        ImGui::Dummy(ImVec2(0, Dp(64.0f)));
        if (Button("##stay", Tr("계속 편집"), nullptr, ButtonKind::Secondary, ImVec2(128.0f, 40.0f)) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            studioLeaveConfirm_ = false;
            studioPending_ = StudioAction::None;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, Dp(10.0f));
        if (Button("##discard", Tr("저장 안 함"), nullptr, ButtonKind::Danger, ImVec2(128.0f, 40.0f))) {
            run = studioPending_;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, Dp(10.0f));
        if (Button("##saveleave", Tr("저장"), icon::FloppyDisk, ButtonKind::Primary, ImVec2(128.0f, 40.0f))) {
            save = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (save) {
        studioLeaveConfirm_ = false;
        if (StudioSave(false)) run = studioPending_;  // cancelled save dialog: stay in the studio
        else studioPending_ = StudioAction::None;
    }
    if (run != StudioAction::None) StudioRunAction(run, studioPendingFile_);
}

// The recent projects the project menu lists: every entry except the one open now (a .pmm import has no projectPath,
// so its recent .pmm entries are never the "current" file). Shared by the menu and the ribbon's 홈 tab.
std::vector<std::filesystem::path> App::StudioRecentProjects() const {
    std::vector<std::filesystem::path> out;
    const std::filesystem::path cur = studio_ ? studio_->projectPath : std::filesystem::path();
    for (const std::string& entry : settings_.recentProjects) {
        const std::filesystem::path rp = Utf8ToPath(entry);
        if (!cur.empty() && rp.lexically_normal() == cur.lexically_normal()) continue;
        out.push_back(rp);
    }
    return out;
}

} // namespace mmdx
