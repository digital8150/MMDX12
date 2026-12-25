// Offline ("non-real-time") GI render UI and job logic: high-quality stills and videos.
#include "app/App.h"
#include "studio/StudioProject.h"

#include <ShlObj.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>

#include "app/Icons.h"
#include "app/UiHelpers.h"
#include "app/UiKit.h"
#include "asset/ImageLoader.h"
#include "core/Log.h"
#include "core/SystemShutdown.h"
#include "core/TextUtil.h"
#include "core/Timecode.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace mmdx {

namespace {

OfflineJobDesc MakeJobDesc(const AppOptions& o, const AppSettings& st, const ScreenLook& look, const VideoRenderConfig& v,
                           bool video, bool prepass, float studioAspect = 0.0f) {
    OfflineJobDesc j;
    // Effects: a video takes the render dialog's; a still takes the ones chosen when entering the scene.
    j.bloom = video ? v.bloom : look.bloom;
    j.bloomConvolution = video ? v.bloomConvolution : look.bloomConvolution;
    j.bloomIntensity = look.bloomIntensity;
    j.bloomThreshold = look.bloomThreshold;
    j.bloomLook = look.bloomLook;
    j.drawEdges = look.drawEdges;
    j.exposure = look.exposure;
    j.lutIntensity = look.colorLut.empty() ? 0.0f : look.lutIntensity;
    j.volumetric = video ? v.volumetric : look.volumetric;
    j.volumetricDensity = video ? v.volumetricDensity : look.volumetricDensity;
    // S9c: the medium mode of the GI paths (--offline-volumetric overrides it for one run).
    j.volumetricFull = video ? v.volumetricFull : look.volumetricFull;
    if (o.offlineVolumetric >= 0) j.volumetricFull = o.offlineVolumetric != 0;
    j.volumetricAnisotropy = look.volumetricAnisotropy;
    j.dof = video ? v.dof : look.dof;
    j.dofAperture = video ? v.dofAperture : look.dofAperture;
    // Shader packs: the same effect stack as the real-time frame (a video's real-time renderers get it from VideoRealtimeSettings)
    j.effects = st.effectStack;
    // M6b: the MME post effects. --mme overrides for one run; else the saved play stack. A studio job overrides this
    // with the project's own stack at the call site.
    j.mmeEffects = o.mmeSet ? o.mmeEffects : st.mmeEffects;
    if (video) {
        const VideoQualityPreset& q = kVideoQualities[v.quality];
        if (studioAspect > 0.0f) {
            StudioVideoResolution(v.resolution, studioAspect, j.width, j.height);
        } else {
            const VideoResolution& r = kVideoResolutions[v.resolution];
            j.width = r.width;
            j.height = r.height;
        }
        j.minSamples = q.minSamples;
        j.maxSamples = q.maxSamples;
        j.errorThreshold = q.errorThreshold;
        j.prepassRays = q.prepassRays;
        j.maxBounces = q.maxBounces;
    } else if (studioAspect > 0.0f) {
        ComputeStudioRenderSize(1080, studioAspect, j.width, j.height);
    }
    if (o.offlineSize[0] > 0 && o.offlineSize[1] > 0) {
        j.width = (uint32_t)(o.offlineSize[0] & ~1);
        j.height = (uint32_t)(o.offlineSize[1] & ~1);
    }
    j.prepass = o.offlinePrepass >= 0 ? o.offlinePrepass == 1 : prepass;
    if (o.offlineSpp > 0) {
        j.maxSamples = (uint32_t)o.offlineSpp;
        j.minSamples = std::min(j.minSamples, j.maxSamples);
    }
    j.still = !video;
    j.effectDt = video ? (1.0f / (float)v.fps) : (1.0f / 60.0f);
    j.effectReset = !video;
    j.exportAlpha = video ? v.alpha : (o.offlineAlpha == 1);   // transparent PNG sequence / still
    j.debugView = (OfflineDebug)std::clamp(o.offlineDebug, 0, 5);
    j.lightDebugOff = (uint32_t)o.lightDebugOff &
                      (kLightOffSun | kLightOffPunctual | kLightOffEmissive | kLightOffSky);
    return j;
}

std::string Timestamp() {
    time_t t = time(nullptr);
    tm lt{};
    localtime_s(&lt, &t);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                  lt.tm_hour, lt.tm_min, lt.tm_sec);
    return buf;
}

// Replace characters Windows file names reject and control characters with '_', trim to
// 60 bytes without cutting a UTF-8 sequence.
std::string SanitizeFileName(std::string s) {
    const char* bad = "<>:\"/\\|?*";
    for (char& c : s)
        if (c < 0x20 || std::strchr(bad, c)) c = '_';
    if (s.size() > 60) {
        size_t n = 60;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) --n;  // keep whole UTF-8 sequences
        s.resize(n);
    }
    if (s.find_first_not_of(" \t_") == std::string::npos) s = "render";
    return s;
}

// Writes one straight-alpha PNG of a transparent export: "<dir>/<base>_00000.png".
bool WriteAlphaFrame(const std::filesystem::path& dir, const std::string& base, int index, const ImageRGBA8& img) {
    if (img.mips.empty() || img.mips[0].pixels.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "_%05d.png", index);
    const std::filesystem::path path = dir / Utf8ToPath(base + suffix);
    return SavePngRGBA8(path, img.Width(), img.Height(), img.mips[0].pixels.data(), img.Width() * 4);
}

// Width ui::Button gives itself for `label` (+ optional icon) with size.x == 0. UiUpdate.cpp
// carries the same local helper (UiHelpers.h stays free of UiKit includes).
float ButtonWidth(const char* label, bool withIcon) {
    return ui::Dp(32.0f) + (withIcon ? ui::Dp(18.0f + 8.0f) : 0.0f) +
           ui::TextSize(ui::Font::Semibold, ui::size::Body, label).x;
}

// "H:MM:SS" when >= 1 hour, else "M:SS" (MinSec).
std::string Hms(double seconds) {
    if (seconds < 0) seconds = 0;
    if (seconds < 3600.0) return ui::MinSec(seconds);
    const int t = (int)(seconds + 0.5);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    return buf;
}

// A VMD camera cut (or a character teleport) between two video frames is not motion: blurring across it smears the whole
// frame over the jump. Thresholds are per video frame at 30 fps and scale with the frame interval.
bool CameraJumped(const CameraParams& a, const CameraParams& b, double fps) {
    using namespace DirectX;
    const float scale = 30.0f / (float)std::max(fps, 1.0);
    const XMMATRIX ia = XMMatrixInverse(nullptr, XMLoadFloat4x4(&a.view));
    const XMMATRIX ib = XMMatrixInverse(nullptr, XMLoadFloat4x4(&b.view));
    const float cosAngle = XMVectorGetX(XMVector3Dot(XMVector3Normalize(ia.r[2]), XMVector3Normalize(ib.r[2])));
    const float angle = std::acos(std::clamp(cosAngle, -1.0f, 1.0f));
    const float shift = XMVectorGetX(XMVector3Length(XMVectorSubtract(ia.r[3], ib.r[3])));
    const float zoom = std::tan(a.fovYRadians * 0.5f) / std::max(std::tan(b.fovYRadians * 0.5f), 1e-4f);
    return angle > XMConvertToRadians(12.0f) * scale || shift > 40.0f * scale || zoom > 1.6f || zoom < 0.625f;
}

constexpr float kPoseJumpUnits = 15.0f;   // character centre bone travel per 30 fps frame treated as a teleport

// Studio viewport GI preview: FNV-1a 64 over the inputs that change the image (a changed key restarts the job).
uint64_t FnvBytes(uint64_t h, const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}
uint64_t FnvFloat(uint64_t h, float v) {
    const int64_t q = (int64_t)std::llround((double)v * 10000.0);   // quantised to 1e-4
    return FnvBytes(h, &q, sizeof(q));
}
uint64_t FnvInt(uint64_t h, int64_t v) { return FnvBytes(h, &v, sizeof(v)); }
uint64_t FnvString(uint64_t h, const std::string& s) {
    const uint64_t n = (uint64_t)s.size();
    h = FnvBytes(h, &n, sizeof(n));
    return FnvBytes(h, s.data(), s.size());
}
uint64_t FnvLight(uint64_t h, const LightParams& l) {
    h = FnvBytes(h, &l.direction, sizeof(l.direction));
    h = FnvBytes(h, &l.color, sizeof(l.color));
    h = FnvFloat(h, l.sunIntensity);
    h = FnvBytes(h, &l.skyZenith, sizeof(l.skyZenith));
    h = FnvBytes(h, &l.skyHorizon, sizeof(l.skyHorizon));
    h = FnvBytes(h, &l.groundColor, sizeof(l.groundColor));
    h = FnvFloat(h, l.hemiStrength);
    h = FnvFloat(h, l.rimStrength);
    h = FnvBytes(h, &l.rimColor, sizeof(l.rimColor));
    h = FnvInt(h, (int64_t)l.sunShadow);
    h = FnvFloat(h, l.sunShadowSoftness);
    h = FnvFloat(h, l.sunShadowDensity);
    h = FnvBytes(h, &l.sunShadowColor, sizeof(l.sunShadowColor));
    const uint64_t count = (uint64_t)l.punctual.size();
    h = FnvBytes(h, &count, sizeof(count));
    // Field by field: PunctualLight holds a std::string (the S7b gobo path), so its raw bytes carry a heap pointer that
    // differs every frame (the light list is rebuilt per frame) and padding; hashing them restarted the studio GI preview
    // on every frame of any scene with a punctual light (stuck at "prepass 2/6").
    for (const PunctualLight& p : l.punctual) {
        h = FnvBytes(h, &p.position, sizeof(p.position));
        h = FnvFloat(h, p.range);
        h = FnvBytes(h, &p.color, sizeof(p.color));
        h = FnvFloat(h, p.intensity);
        h = FnvBytes(h, &p.direction, sizeof(p.direction));
        h = FnvFloat(h, p.spotCosOuter);
        h = FnvFloat(h, p.spotCosInner);
        h = FnvInt(h, (int64_t)p.shadow);
        h = FnvFloat(h, p.shadowSoftness);
        h = FnvFloat(h, p.shadowDensity);
        h = FnvBytes(h, &p.shadowColor, sizeof(p.shadowColor));
        h = FnvInt(h, (int64_t)p.falloff);
        h = FnvInt(h, (p.affectDiffuse ? 1 : 0) | (p.affectSpecular ? 2 : 0) | (p.castPointShadow ? 4 : 0));
        h = FnvBytes(h, &p.areaSize, sizeof(p.areaSize));
        h = FnvFloat(h, p.volumetric);
        h = FnvFloat(h, p.volumetricG);
        h = FnvString(h, p.gobo);
        h = FnvFloat(h, p.goboRotation);
        h = FnvFloat(h, p.goboScale);
        h = FnvFloat(h, p.goboSpin);
        h = FnvFloat(h, p.goboFocus);
    }
    return h;
}
uint64_t FnvEffects(uint64_t h, const std::vector<EffectStackEntry>& stack) {
    const uint64_t count = (uint64_t)stack.size();
    h = FnvBytes(h, &count, sizeof(count));
    for (const EffectStackEntry& e : stack) {
        h = FnvString(h, e.pack);
        h = FnvInt(h, e.enabled ? 1 : 0);
        const uint64_t params = (uint64_t)e.params.size();
        h = FnvBytes(h, &params, sizeof(params));
        for (const auto& [k, v] : e.params) {
            h = FnvString(h, k);
            h = FnvFloat(h, v);
        }
    }
    return h;
}
// Pose of every visible studio model: skinning matrices + morph weights.
uint64_t FnvStudioPose(uint64_t h, const studio::StudioDoc& d) {
    for (const auto& m : d.models) {
        if (!m->visible || !m->inst) continue;
        for (const DirectX::XMFLOAT4X4& mx : m->inst->SkinMatrices())
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) h = FnvFloat(h, (&mx._11)[r * 4 + c]);
        const size_t morphs = m->pmx ? m->pmx->morphs.size() : 0;
        for (size_t i = 0; i < morphs; ++i) h = FnvFloat(h, m->inst->MorphWeight((int)i));
    }
    return h;
}

}  // namespace

// ---------------------------------------------------------------------------
// Offline output directory
// ---------------------------------------------------------------------------

std::filesystem::path App::OfflineOutputDir(bool video) const {
    std::filesystem::path dir;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(video ? FOLDERID_Videos : FOLDERID_Pictures, 0, nullptr, &p))) {
        dir = std::filesystem::path(p) / L"MMDX12";
        CoTaskMemFree(p);
    } else {
        dir = ExecutableDir() / (video ? L"videos" : L"screenshots");
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path App::AlphaSequenceDir(const std::filesystem::path& output) {
    std::filesystem::path dir = output.parent_path();
    const std::filesystem::path stem = output.stem().empty() ? std::filesystem::path(L"render") : output.stem();
    return dir / Utf8ToPath(PathToUtf8(stem) + "_frames");
}

// ---------------------------------------------------------------------------
// Job starts
// ---------------------------------------------------------------------------

void App::StartOfflineStill() {
    if (!scene_ || !renderer_.OfflineSupported() || offline_.mode != OfflineMode::None) return;
    const bool wasPlaying = playing_;
    SetPlaying(false);
    offline_ = OfflineJob{};
    offline_.mode = OfflineMode::Still;
    offline_.wasPlaying = wasPlaying;
    offline_.fromCli = !options_.offlineStill.empty();
    offline_.output = offline_.fromCli              ? options_.offlineStill
                      : !mcpOfflineOutput_.empty() ? mcpOfflineOutput_  // MCP render_still
                                                   : OfflineOutputDir(false) / Utf8ToPath("MMDX12_" + Timestamp() + ".png");
    offline_.startSeconds = playTime_;
    offline_.frame = 0;
    offline_.frameCount = 1;
    offline_.alpha = options_.offlineAlpha == 1;   // transparent PNG still (MakeJobDesc sets the job's exportAlpha)
    offline_.startWall = timeSeconds_;
    offline_.beginPending = true;
    screen_ = Screen::Offline;
    LOG_INFO("offline still: %s", PathToUtf8(offline_.output).c_str());
}

void App::StartOfflineVideo(double startSeconds, double endSeconds, bool fromLobby, bool probe, bool background) {
    // a studio job renders the open project (studio_; scene_ is not loaded in the studio)
    const bool studio = screen_ == Screen::Studio && studio_ && !probe && !background;
    if ((!scene_ && !studio) || offline_.mode != OfflineMode::None) return;
    const bool isTeamSeg = teamSeg_.active && !probe && !background;
    const VideoRenderConfig cfg = isTeamSeg ? teamSeg_.videoConfig : ActiveVideoConfig();
    const bool cli = isTeamSeg || !options_.offlineVideo.empty() || (probe && options_.offlineProbe);
    // Leaves a render that cannot start: back to the lobby (with the dialog open again after a probe).
    const auto abort = [&](const char* title, const std::string& detail) {
        if (background) {   // a sample render behind the dialog fails quietly; the estimate stays a rough one
            bgProbe_.failedKey = CurrentVideoProbeKey();
            offline_ = OfflineJob{};
            return;
        }
        if (isTeamSeg) {
            offline_ = OfflineJob{};
            TeamSegmentFinish(false, 0, detail.empty() ? std::string(title) : detail);
            return;
        }
        toast_ = {title, detail, {}, true, timeSeconds_ + 8.0};
        offline_ = OfflineJob{};
        if (fromLobby) {
            UnloadScene();
            screen_ = Screen::Select;
            videoDialogOpen_ = probe;
        }
        if (cli) running_ = false;
    };
    if (isTeamSeg && cfg.alpha) {
        abort(Tr("영상 렌더를 시작할 수 없습니다"), Tr("팀 렌더에서는 투명 배경(알파) 출력을 지원하지 않습니다"));
        return;
    }
    if (cfg.Gi() && !renderer_.OfflineSupported()) {
        abort(Tr("영상 렌더를 시작할 수 없습니다"), Tr("이 그래픽 카드에서는 오프라인 GI 렌더를 사용할 수 없습니다"));
        return;
    }
    if ((cfg.Renderer() == VideoRenderer::RayTraced || cfg.Renderer() == VideoRenderer::PathTraced) &&
        !renderer_.RayTracingSupported()) {
        abort(Tr("영상 렌더를 시작할 수 없습니다"), Tr("이 그래픽 카드에서는 레이 트레이싱을 사용할 수 없습니다"));
        return;
    }
    if (studio) StudioSetPlaying(false);
    else if (!background) SetPlaying(false);
    const double duration = studio ? studio_->EndFrame() / (double)kMmdFps : scene_->endFrame / scene_->motionFps;
    startSeconds = std::clamp(startSeconds, 0.0, duration);
    endSeconds = std::clamp(endSeconds, startSeconds, duration);
    offline_ = OfflineJob{};
    offline_.mode = probe ? OfflineMode::Probe : OfflineMode::Video;
    offline_.background = background;
    offline_.fromCli = cli;
    offline_.fromLobby = fromLobby;
    offline_.video = cfg;
    offline_.realtime = !cfg.Gi();
    if (studio) {
        offline_.studio = true;
        offline_.studioTime = studio_->time;
        offline_.studioMotionCamera = studio_->useMotionCamera;
    }
    const std::string song = studio ? (studio_->projectPath.empty() ? std::string("studio") : PathToUtf8(studio_->projectPath.stem()))
                             : selSong_ >= 0 ? library_.songs[selSong_].displayName : "render";
    if (probe)
        offline_.output = std::filesystem::temp_directory_path() / L"mmdx12_probe.mp4";
    else if (isTeamSeg)
        offline_.output = teamSeg_.outputPath;
    else
        offline_.output =
            offline_.fromCli              ? options_.offlineVideo
            : !mcpOfflineOutput_.empty() ? mcpOfflineOutput_  // MCP render_video
                : OfflineOutputDir(true) / Utf8ToPath("MMDX12_" + SanitizeFileName(song) + "_" + Timestamp() + ".mp4");
    offline_.startSeconds = startSeconds;
    offline_.jobStartSeconds = isTeamSeg ? teamSeg_.jobStartSeconds : startSeconds;
    offline_.frameOffset = isTeamSeg ? teamSeg_.renderStart : 0;
    offline_.skipEncodeFrames = isTeamSeg ? (teamSeg_.start - teamSeg_.renderStart) : 0;
    offline_.teamSegment = isTeamSeg;
    offline_.teamBitrateMbps = isTeamSeg ? teamSeg_.intermediateMbps : 0;
    offline_.frameCount =
        probe ? (offline_.realtime ? 3 : 1)
              : isTeamSeg ? std::max(1, teamSeg_.end - teamSeg_.renderStart)
                          : std::max(1, (int)std::floor((endSeconds - startSeconds) * offline_.video.fps + 1e-6));
    if (probe) offline_.probeKey = CurrentVideoProbeKey();
    OfflineJobDesc jd = MakeJobDesc(options_, settings_, Look(), offline_.video, true, false,
                                    studio ? studio_->AspectRatio() : 0.0f);
    if (isTeamSeg && teamSeg_.videoWidth > 0 && teamSeg_.videoHeight > 0) {
        jd.width = teamSeg_.videoWidth & ~1u;
        jd.height = teamSeg_.videoHeight & ~1u;
    }
    const bool alpha = offline_.video.alpha;
    if (!probe) {
        // transparent export: a straight-alpha RGBA8 PNG sequence in a folder next to the chosen output path
        offline_.alpha = alpha;
        offline_.alphaDir = AlphaSequenceDir(offline_.output);
        offline_.alphaBase = PathToUtf8(offline_.output.stem());
    }
    VideoEncoder::Desc d;
    d.width = jd.width;
    d.height = jd.height;
    d.fps = (uint32_t)offline_.video.fps;
    const int encMbps = (isTeamSeg && teamSeg_.intermediateMbps > 0) ? teamSeg_.intermediateMbps : offline_.video.bitrateMbps;
    d.videoBitrate = (uint32_t)encMbps * 1000000u;
    if (isTeamSeg) {
        // Team Render segment MP4: video only, no audio (audio is muxed once during MergeVideoSegments).
        d.audioPath.clear();
        d.audioStartSeconds = 0.0;
    } else if (studio) {
        // timeline time t plays audio position t - audioOffset (before the audio starts: silence)
        if (studio_->hasAudio) d.audioPath = studio_->audioPath;
        d.audioStartSeconds = startSeconds - studio_->audioOffset;
    } else {
        if (!probe && scene_->hasAudio && selSong_ >= 0) d.audioPath = library_.songs[selSong_].audioPath;
        d.audioStartSeconds = startSeconds;
    }
    if (alpha) {
        // the alpha sequence writes PNGs itself; the probe still uses an encoder to measure the frame time
        std::error_code ec;
        std::filesystem::create_directories(offline_.alphaDir, ec);
        if (!probe) {
            // a transparent render has no encoder; the worker writes the PNG sequence (same frame order)
            offline_.sink = std::make_unique<AsyncVideoSink>();
            const std::filesystem::path dir = offline_.alphaDir;
            const std::string base = offline_.alphaBase;
            offline_.sink->Open([dir, base](const ImageRGBA8& img, int index) {
                return WriteAlphaFrame(dir, base, index, img);
            });
        }
    }
    if (!alpha || probe) {
        auto encoder = std::make_unique<VideoEncoder>();
        std::string err;
        if (!encoder->Open(offline_.output, d, &err)) {
            abort(probe ? Tr("시간을 측정할 수 없습니다") : Tr("영상 렌더를 시작할 수 없습니다"), err);
            return;
        }
        offline_.sink = std::make_unique<AsyncVideoSink>();
        if (!offline_.sink->Open(std::move(encoder))) {
            abort(Tr("영상 렌더를 시작할 수 없습니다"), Tr("영상 인코더를 시작할 수 없습니다"));
            return;
        }
    }
    if (studio) {
        // the whole window shows the render (no studio panels): the image is not fitted into the viewport area
        RenderSettings rs = renderer_.Settings();
        rs.viewportX = rs.viewportY = rs.viewportW = rs.viewportH = 0;
        rs.shading = ViewShading::Lit;  // the studio shading mode is an editing view only
        renderer_.SetSettings(rs);
        // the project's camera motion when there is one, else the view the editor shows
        StudioPossess(false);   // a possessed stage-screen camera is an editing view: renders use the main camera
        if (studio_->HasCameraKeys()) studio_->useMotionCamera = true;   // StudioPoseForRender builds the evaluators
    }
    if (offline_.realtime) {
        // the real-time renderer produces the frames at the video's resolution; frame 0 is a warm-up frame
        RenderSettings rs = VideoRealtimeSettings(cfg);
        rs.fixedWidth = jd.width;
        rs.fixedHeight = jd.height;
        rs.headless = background;
        renderer_.SetSettings(rs);
        offline_.iterCount =
            cfg.Renderer() == VideoRenderer::PathTraced
                ? (int)(EffectiveVideoDlss(cfg) == 2
                            ? std::min(kVideoRrWarmupPasses, kVideoRealtimeQualities[cfg.quality].ptPasses)
                            : kVideoRealtimeQualities[cfg.quality].ptPasses)
                : (EffectiveVideoDlss(cfg) == 2 ? (int)kVideoRrWarmupPasses : 1);
        lastRenderedTime_ = -1.0;  // the first frame has no temporal history
    }
    // physics restarts from the animated pose at frame 0 of the video
    if (studio) studio_->physicsFrame = -1.0f;
    else scene_->physicsFrame = -1.0f;
    offline_.startWall = timeSeconds_;
    offline_.beginPending = true;
    if (background) {
        renderer_.SetOfflinePresent(false);   // nothing may reach the back buffer: the dialog is on screen
        return;
    }
    screen_ = Screen::Offline;
    LOG_INFO("offline %s: %s, %d frames -> %s", probe ? "probe" : "video", kVideoRenderers[cfg.renderer].label,
             offline_.frameCount, PathToUtf8(offline_.output).c_str());
}

// ---------------------------------------------------------------------------
// Pose ring for motion blur
// ---------------------------------------------------------------------------

void App::OfflinePose(float frame) {
    if (offline_.studio) StudioPoseForRender(frame);
    else UpdateScene(frame);
}

void App::OfflineView(float frame, FrameView& view) {
    if (offline_.studio) BuildStudioFrameView(view);   // StudioPoseForRender set the studio's time to `frame`
    else BuildFrameView(frame, view);
    // M8a: an offline render uses the scene clock (the rendered frame's time) for MME TIME, never the edit-mode
    // wall clock, so GI stills / videos are deterministic.
    view.mmeEditMode = false;
    // Background AVI: decode the screen.bmp video frame for the rendered time exactly (not the async ring).
    view.videoExact = true;
}

void App::SaveOfflinePose() {
    offline_.prevPose.clear();
    const auto save = [&](const ModelInstance& m) {
        offline_.prevPose.push_back({m.SkinMatrices(), m.VertexMorphDeltas(), m.MorphVersion()});
    };
    if (offline_.studio) {
        if (!studio_) return;
        for (const auto& m : studio_->models) save(*m->inst);
        offline_.prevCenter = StudioPerformerCenter();
        return;
    }
    if (!scene_) return;
    for (const auto& st : scene_->stages) save(*st);
    if (scene_->character) save(*scene_->character);
    for (const auto& extra : scene_->extras) {
        if (extra.instance) save(*extra.instance);
    }
    offline_.prevCenter = CharacterCenter();
}

DirectX::XMFLOAT3 App::CharacterCenter() const {
    if (offline_.studio) return StudioPerformerCenter();
    if (!scene_ || !scene_->character) return {};
    const int center = scene_->character->Model().FindBone("\xE3\x82\xBB\xE3\x83\xB3\xE3\x82\xBF\xE3\x83\xBC");
    return center >= 0 ? scene_->character->BoneWorldPosition(center) : DirectX::XMFLOAT3{};
}

void App::UploadOfflinePrevPose(uint64_t slot) {
    // materials are not motion-blurred: the entry gets the models' current material state
    const auto upload = [&](GpuModel& g, const OfflineJob::Pose& p, const ModelInstance& inst) {
        g.UpdateSkinning(slot, p.skin);
        g.UpdateMorphs(slot, p.morph, p.morphVersion);
        g.UpdateMaterials(slot, inst.MaterialMul(), inst.MaterialAdd(), inst.MaterialVersion());
    };
    if (offline_.studio) {
        if (!studio_ || offline_.prevPose.size() != studio_->models.size()) return;
        for (size_t i = 0; i < studio_->models.size(); ++i)
            upload(*studio_->models[i]->gpu, offline_.prevPose[i], *studio_->models[i]->inst);
        return;
    }
    if (!scene_) return;
    const size_t expected = scene_->stages.size() + (scene_->character ? 1 : 0) + scene_->extras.size();
    if (offline_.prevPose.size() != expected) return;
    size_t idx = 0;
    for (size_t i = 0; i < scene_->stages.size(); ++i)
        upload(*scene_->stageGpu[i], offline_.prevPose[idx++], *scene_->stages[i]);
    if (scene_->character && scene_->characterGpu)
        upload(*scene_->characterGpu, offline_.prevPose[idx++], *scene_->character);
    for (size_t i = 0; i < scene_->extras.size(); ++i) {
        if (scene_->extras[i].instance && scene_->extras[i].gpu)
            upload(*scene_->extras[i].gpu, offline_.prevPose[idx++], *scene_->extras[i].instance);
    }
}

// ---------------------------------------------------------------------------
// Per-frame job logic
// ---------------------------------------------------------------------------

void App::UpdateOffline() {
    if (screen_ == Screen::Play && !cliOfflineStarted_ && scene_ &&
        (!options_.offlineStill.empty() || !options_.offlineVideo.empty() || options_.offlineProbe)) {
        cliOfflineStarted_ = true;
        if (!options_.offlineStill.empty()) {
            if (!renderer_.OfflineSupported()) {
                LOG_ERROR("offline render unavailable (needs DXR)");
                running_ = false;
                return;
            }
            StartOfflineStill();
        } else if (options_.offlineVideo.empty()) {
            StartOfflineProbe();
        } else {
            const double duration = scene_->endFrame / scene_->motionFps;
            const double a = options_.offlineRange[0] >= 0 ? options_.offlineRange[0] : 0.0;
            const double b = options_.offlineRange[1] >= 0 ? options_.offlineRange[1] : duration;
            StartOfflineVideo(a, b);
        }
        return;
    }
    // the studio: once the project is open and its models are loaded (--project / --screen studio)
    if (screen_ == Screen::Studio && studio_ && !cliOfflineStarted_ && studioJobs_.empty() &&
        (!options_.offlineStill.empty() || !options_.offlineVideo.empty())) {
        cliOfflineStarted_ = true;
        if (!options_.offlineStill.empty() && !renderer_.OfflineSupported()) {
            LOG_ERROR("offline render unavailable (needs DXR)");
            running_ = false;
            return;
        }
        StartStudioRender(options_.offlineStill.empty());
        return;
    }
    if (screen_ == Screen::Offline && !ImGui::GetIO().WantCaptureKeyboard && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        LOG_INFO("offline render: Esc pressed, cancelling");
        offline_.cancelRequested = true;
    }
}

void App::RecordRealtimeVideoFrame(ID3D12GraphicsCommandList* cmd) {
    const bool newFrame = offline_.beginPending;
    const int absFrame = offline_.frameOffset + offline_.renderedFrame;
    if (newFrame) {
        // a new video frame: pose it once; its further passes (path tracer history) re-upload the same pose
        playTime_ = offline_.jobStartSeconds + (double)absFrame / offline_.video.fps;
        offline_.frameMmd = (float)(playTime_ * (offline_.studio ? kMmdFps : scene_->motionFps));
        if (offline_.teamSegment) TeamSegmentApplyPhysics(absFrame);
        OfflinePose(offline_.frameMmd);
        offline_.iter = 0;
        offline_.beginPending = false;
        offline_.readbackQueued = false;
        offline_.readbackFallback = false;
        offline_.imageStartWall = timeSeconds_;
        offline_.imageStartClock = std::chrono::steady_clock::now();
    } else {
        UploadOfflinePrevPose(ctx_.FrameNumber());
    }
    FrameView view;
    OfflineView(offline_.frameMmd, view);   // a camera cut (first frame, seek) discards temporal history
    if (newFrame) {
        const VideoRenderConfig& cfg = offline_.video;
        const bool isPt = cfg.Renderer() == VideoRenderer::PathTraced;
        const int dlss = EffectiveVideoDlss(cfg);
        // The jump-cut test is the PT's temporal reset; RT + DLSS and RT + traced GI need it too (their history
        // would run across a camera VMD cut), built-in RT does not and stays as it was.
        if (isPt || dlss > 0 || cfg.RtgiActive()) {
            const int q = std::clamp(cfg.quality, 0, kVideoQualityCount - 1);
            bool jumpCut = false;
            if (offline_.renderedFrame > 0) {
                if (CameraJumped(offline_.prevCamera, view.camera, cfg.fps)) jumpCut = true;
                const DirectX::XMFLOAT3 c = CharacterCenter();
                const DirectX::XMVECTOR d = DirectX::XMVectorSubtract(DirectX::XMLoadFloat3(&c),
                                                                      DirectX::XMLoadFloat3(&offline_.prevCenter));
                if (DirectX::XMVectorGetX(DirectX::XMVector3Length(d)) > kPoseJumpUnits * 30.0f / (float)cfg.fps) {
                    jumpCut = true;
                }
            }
            if (jumpCut) view.cameraCut = true;
            const bool warmUp = offline_.renderedFrame == 0 || view.cameraCut;
            if (dlss == 2) {   // RR: one pass per frame, a few on a reset so its history converges (RT too)
                offline_.iterCount = (int)(warmUp ? kVideoRrWarmupPasses : 1u);
                if (isPt) offline_.iterCount = (int)(warmUp ? std::min(kVideoRrWarmupPasses, kVideoRealtimeQualities[q].ptPasses) : 1u);
            } else if (isPt) {
                offline_.iterCount = (int)(warmUp ? kVideoRealtimeQualities[q].ptPasses
                                                  : kVideoRealtimeQualities[q].ptSteadyPasses);
            } else {
                offline_.iterCount = 1;
            }
        } else {
            offline_.iterCount = 1;
        }
        offline_.prevCamera = view.camera;
        SaveOfflinePose();
    }
    const VideoRenderConfig& cfg = offline_.video;
    view.effectDt = (cfg.fps > 0) ? (1.0f / (float)cfg.fps) : (1.0f / 60.0f);
    if (offline_.renderedFrame == 0 || view.cameraCut) {
        view.effectStateReset = true;
    }
    view.effectStateAdvance = (offline_.iter + 1 >= offline_.iterCount);
    view.ptFirstPass = (offline_.iter == 0) && cfg.Renderer() == VideoRenderer::PathTraced;
    view.ptStaticPass = (offline_.iter > 0) && cfg.Renderer() == VideoRenderer::PathTraced;
    view.ptPassIndex = offline_.iter;
    if (offline_.studio && studio_) {
        RenderSettings rs = renderer_.Settings();
        rs.packEffects = StudioEvaluatedEffects(offline_.frameMmd);
        renderer_.SetSettings(rs);
    }
    // Absolute-frame determinism: key jitter / temporal noise / screen frame index to the absolute job frame.
    {
        const int q = std::clamp(cfg.quality, 0, kVideoQualityCount - 1);
        const uint32_t stride = (cfg.Renderer() == VideoRenderer::PathTraced && EffectiveVideoDlss(cfg) != 2)
                                    ? std::max(1u, kVideoRealtimeQualities[q].ptSteadyPasses)
                                    : 1u;
        // A warm-up frame takes more passes than the stride, so its extra passes would repeat the next frames' jitter
        // and noise phases: they are shifted to another part of both cycles. Steady passes are unchanged.
        const uint32_t pass = (uint32_t)offline_.iter;
        renderer_.SetTemporalIndex((uint32_t)absFrame * stride + pass, pass >= stride ? 36u : 0u);
    }
    renderer_.Render(cmd, view);
    // The last pass of this video frame is recorded: queue its copy into the readback ring inside this command
    // list, so the frame can be encoded later without a GPU wait. A full ring falls back to a synchronous read
    // in AfterOfflineFrame (targets_.ldr still holds this frame there).
    if (offline_.iter + 1 >= offline_.iterCount) {
        offline_.readbackFallback = !renderer_.QueueFinalReadback(cmd, offline_.alpha);
        offline_.readbackQueued = true;
        offline_.pendingRenderSeconds.push_back(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - offline_.imageStartClock).count());
        ++offline_.renderedFrame;    }
}

bool App::WarmTeamWorlds(ID3D12GraphicsCommandList* cmd) {
    offline_.worldWarming = false;
    const int firstFrame = offline_.realtime ? offline_.renderedFrame : offline_.frame;
    if (!offline_.teamSegment || !offline_.beginPending || firstFrame != 0 || !TeamSceneHasWorlds()) return false;
    if (!offline_.realtime && renderer_.OfflineSupported() && !renderer_.OfflineReady()) return false;
    // The collider track is built in the background. Particles stepped before it arrives would be recomputed from the
    // job start with the arrival frame's inputs, so nothing is simulated (or drawn) until it is there.
    bool pending = false;
    if (offline_.studio) {
        StudioPumpColliders();
        pending = studio_ && !studio_->worlds.empty() &&
                  (studioColliderFuture_.valid() || studioColliderVersion_ != studioColliderPendingVersion_);
    } else {
        PumpColliderTrack();
        pending = scene_ && scene_->colliderFuture.valid();
    }
    if (pending) {
        if (timeSeconds_ - offline_.startWall > 120.0)
            TeamSegmentFinish(false, 0, Tr("월드 팩 렌더를 준비할 수 없습니다"));
        offline_.worldWarming = true;
        renderer_.ClearBackBuffer(cmd);
        return true;
    }
    if (offline_.worldWarmFrame >= offline_.frameOffset) return false;
    // particles are the only state carried from frame to frame: everything else a frame shows comes from its time
    constexpr int kFramesPerBatch = 32;
    const int end = std::min(offline_.frameOffset, offline_.worldWarmFrame + kFramesPerBatch);
    for (; offline_.worldWarmFrame < end; ++offline_.worldWarmFrame) {
        playTime_ = offline_.jobStartSeconds + (double)offline_.worldWarmFrame / offline_.video.fps;
        const float frame = (float)(playTime_ * (offline_.studio ? kMmdFps : scene_->motionFps));
        TeamSegmentApplyPhysics(offline_.worldWarmFrame);
        OfflinePose(frame);
        FrameView view;
        OfflineView(frame, view);
        view.worldsOnly = true;
        view.effectDt = 1.0f / (float)offline_.video.fps;
        if (offline_.realtime) renderer_.Render(cmd, view);
        else renderer_.SimulateOfflineWorlds(cmd, view, teamSeg_.videoWidth & ~1u, teamSeg_.videoHeight & ~1u);
        if (!renderer_.WorldsFrameSimulated()) {   // no render targets: the frame cannot be counted
            TeamSegmentFinish(false, 0, Tr("월드 팩 렌더를 준비할 수 없습니다"));
            break;
        }
        if (renderer_.WorldsFrameDrewGround()) {   // a moving stage: this pose stays until the batch is submitted
            ++offline_.worldWarmFrame;
            break;
        }
    }
    if (offline_.worldWarmFrame >= offline_.frameOffset) {
        LOG_INFO("team segment: world packs stepped through %d earlier frames", offline_.frameOffset);
        lastRenderedTime_ = -1.0;   // the first drawn frame has no temporal history, as before
        if (offline_.studio) studio_->physicsFrame = -1.0f;
        else scene_->physicsFrame = -1.0f;
    }
    offline_.worldWarming = true;
    renderer_.ClearBackBuffer(cmd);
    return true;
}

bool App::TeamSceneHasWorlds() const {
    if (offline_.studio) {
        if (!studio_) return false;
        if (!studio_->worlds.empty()) return true;
        for (const auto& stage : studio_->stages)
            if (stage.manifest && !stage.manifest->packs.empty()) return true;
        return false;
    }
    if (!settings_.worldStack.empty()) return true;
    return scene_ && scene_->stage && scene_->stage->Valid() && !scene_->stage->Manifest()->packs.empty();
}

void App::RecordOfflineFrame(ID3D12GraphicsCommandList* cmd) {
    if (WarmTeamWorlds(cmd)) return;
    if (offline_.realtime) {
        // every frame was recorded; the readback ring / encoder is draining (AfterOfflineFrame finishes the job).
        // Keep the current back buffer (UI only) until it does.
        if (offline_.renderedFrame >= offline_.frameCount && offline_.frameCount > 0) {
            renderer_.ClearBackBuffer(cmd);   // UI-only surface for the progress overlay while the ring drains
            return;
        }
        RecordRealtimeVideoFrame(cmd);
        return;
    }
    if (!offline_.beginPending) {
        renderer_.RenderOffline(cmd);
        return;
    }
    // The offline GI renderer may still be in its background creation (Renderer::Initialize: seconds after a start,
    // longer with a cold shader cache): the job stays pending ("장면 준비 중…") instead of blocking the window in
    // BeginOffline.
    if (renderer_.OfflineSupported() && !renderer_.OfflineReady()) {
        renderer_.ClearBackBuffer(cmd);
        return;
    }
    const bool probe = offline_.mode == OfflineMode::Probe;
    const bool video = offline_.mode == OfflineMode::Video || probe;
    const int absFrame = offline_.frameOffset + offline_.frame;
    playTime_ = video ? (offline_.jobStartSeconds + (double)absFrame / offline_.video.fps) : offline_.startSeconds;
    const float frame = (float)(playTime_ * (offline_.studio ? kMmdFps : scene_->motionFps));
    if (probe) {
        // a sample frame from the middle of a video: the shutter opens at the previous video frame's pose
        const float prevFrame = frame - (offline_.studio ? kMmdFps : scene_->motionFps) / (float)offline_.video.fps;
        UpdateScene(prevFrame);
        FrameView pv;
        BuildFrameView(prevFrame, pv);
        offline_.prevCamera = pv.camera;
        SaveOfflinePose();
    }
    // Motion blur opens the shutter at the previous pose, held in the models' previous ring entry:
    // video re-uploads the previous video frame's pose there; a still taken during playback finds
    // the last live frame there already.
    const bool blur = video ? (offline_.frame > 0 || probe) : (offline_.wasPlaying && haveLastLiveCamera_);
    if (video && blur) {
        ctx_.WaitForGpu();   // the ring entry may still be read by in-flight offline work
        UploadOfflinePrevPose(ctx_.FrameNumber() - 1);
    }
    if (offline_.teamSegment) TeamSegmentApplyPhysics(absFrame);
    OfflinePose(frame);
    FrameView view;
    OfflineView(frame, view);
    view.motionBlur = blur;
    view.prevCamera = !blur ? view.camera : (video ? offline_.prevCamera : lastLiveCamera_);
    bool jumpCut = false;
    if (video && blur && !probe) {
        // camera cut / teleport since the previous video frame: no blur across the jump
        if (CameraJumped(view.prevCamera, view.camera, offline_.video.fps)) {
            view.prevCamera = view.camera;
            jumpCut = true;
        }
        const DirectX::XMFLOAT3 c = CharacterCenter();
        const DirectX::XMVECTOR d = DirectX::XMVectorSubtract(DirectX::XMLoadFloat3(&c),
                                                              DirectX::XMLoadFloat3(&offline_.prevCenter));
        if (DirectX::XMVectorGetX(DirectX::XMVector3Length(d)) > kPoseJumpUnits * 30.0f / (float)offline_.video.fps) {
            SaveOfflinePose();                         // the shutter opens at the new pose
            UploadOfflinePrevPose(ctx_.FrameNumber() - 1);
            jumpCut = true;
        }
    }
    if (video) {
        SaveOfflinePose();
        offline_.prevCamera = view.camera;
    }
    OfflineJobDesc jd = MakeJobDesc(options_, settings_, Look(), offline_.video, video, true,
                                    (offline_.studio && studio_) ? studio_->AspectRatio() : 0.0f);
    if (offline_.teamSegment && teamSeg_.videoWidth > 0 && teamSeg_.videoHeight > 0) {
        jd.width = teamSeg_.videoWidth & ~1u;
        jd.height = teamSeg_.videoHeight & ~1u;
    }
    if (!video && stageFogVolumetric_ && !studio_) jd.volumetric = true;   // S9: a still keeps the fog stage's haze
    // M6b: while the studio is open its own MME post stack replaces the play-mode one (unless --mme overrides);
    // a project's stack is what offline renders from the studio use.
    if (offline_.studio && studio_ && !options_.mmeSet) jd.mmeEffects = StudioMmeEntries();
    if (offline_.studio && studio_) jd.effects = StudioEvaluatedEffects((float)view.frame);
    if (video) {
        jd.effectReset = (offline_.frame == 0) || jumpCut || view.cameraCut;   // GI images count in frame (renderedFrame is the real-time renderers')
        // Absolute-frame determinism: key GI RNG seeds and temporal index to the absolute job frame.
        renderer_.SetTemporalIndex((uint32_t)absFrame);
        jd.hasFrameSeed = true;
        jd.frameSeed = (uint32_t)absFrame;
        jd.stableSampleSeeds = offline_.teamSegment;
    }
    jd.sceneTime = view.sceneTime;   // effect time = the rendered frame's timeline seconds
    // the irradiance cache prepass is the render's GI: every image, video frames included
    if (!renderer_.BeginOffline(cmd, view, jd)) {
        LOG_ERROR("offline render: could not start (ray tracing scene not built: %zu models)", view.models.size());
        if (!offline_.background) {
            renderer_.Render(cmd, view);  // keep this frame valid
            toast_ = {Tr("고품질 렌더를 시작할 수 없습니다"), Tr("레이 트레이싱 장면을 만들지 못했습니다"), {}, true,
                      timeSeconds_ + 8.0};
        }
        offline_.cancelRequested = true;  // AfterOfflineFrame finishes the job
        offline_.beginPending = false;
        return;
    }
    offline_.beginPending = false;
    offline_.imageStartWall = timeSeconds_;
    offline_.imageStartClock = std::chrono::steady_clock::now();
}

bool App::StudioGiActive() const {
    if (!studio_ || screen_ != Screen::Studio) return false;
    if ((ViewShading)std::clamp(studio_->shading, 0, 2) != ViewShading::Lit) return false;
    if (studio_->viewLayout != 0) return false;
    if (std::clamp(settings_.studioRenderer, 0, 3) != 3) return false;
    // ready, not only supported: while the offline renderer is still created in the background the viewport stays on
    // the real-time renderer (BeginOffline would block the window until then)
    return renderer_.OfflineReady();
}

void App::ResetStudioGi() {
    if (studioGi_.active) renderer_.CancelOffline();
    studioGi_ = StudioGiState{};
}

void App::RecordStudioGiViewport(ID3D12GraphicsCommandList* cmd, FrameView& view) {
    studio::StudioDoc& d = *studio_;
    view.motionBlur = false;
    const RenderSettings& rs = renderer_.Settings();
    const float viewScale = std::clamp(rs.renderScale, 0.25f, 1.0f);   // the viewport's resolution choice
    const uint32_t baseW = std::max(64u, (uint32_t)((float)rs.viewportW * viewScale));
    const uint32_t baseH = std::max(64u, (uint32_t)((float)rs.viewportH * viewScale));
    const auto scaled = [](uint32_t base, float scale) {
        uint32_t v = (uint32_t)std::floor((float)base * scale) & ~1u;   // rounded down to even
        return std::max(64u, v);
    };

    OfflineJobDesc job = MakeJobDesc(options_, settings_, Look(), offline_.video, /*video*/ false, /*prepass*/ true,
                                     d.AspectRatio());
    if (!options_.mmeSet) job.mmeEffects = StudioMmeEntries();
    job.effects = StudioEvaluatedEffects((float)(d.time * kMmdFps));
    job.sceneTime = view.sceneTime;   // effect time = the edited timeline frame
    job.minSamples = 16;
    job.maxSamples = 512;
    job.errorThreshold = 2.0f * kOfflineErrorThreshold;
    job.prepassRays = 128;
    job.maxBounces = 6;
    job.frameBudgetMs = 30.0f;
    // The key uses the unscaled viewport size: the 0.5 -> 1.0 promotion must not itself count as a change.
    job.width = baseW;
    job.height = baseH;

    uint64_t key = 14695981039346656037ull;
    key = FnvBytes(key, &view.camera.view, sizeof(view.camera.view));
    key = FnvBytes(key, &view.camera.eye, sizeof(view.camera.eye));
    key = FnvFloat(key, view.camera.fovYRadians);
    key = FnvFloat(key, view.camera.nearZ);
    key = FnvFloat(key, view.camera.farZ);
    key = FnvFloat(key, (float)d.time);
    key = FnvInt(key, (int64_t)d.history.Version());
    key = FnvInt(key, (int64_t)d.projectVersion);
    key = FnvLight(key, view.light);
    key = FnvInt(key, (int64_t)job.width);
    key = FnvInt(key, (int64_t)job.height);
    key = FnvInt(key, job.bloom ? 1 : 0);
    key = FnvInt(key, job.bloomConvolution ? 1 : 0);
    key = FnvFloat(key, job.bloomIntensity);
    key = FnvFloat(key, job.bloomThreshold);
    key = FnvFloat(key, job.bloomLook.radius);
    key = FnvInt(key, job.bloomLook.blend);
    key = FnvFloat(key, job.bloomLook.depthMask);
    key = FnvInt(key, job.drawEdges ? 1 : 0);
    key = FnvFloat(key, job.exposure);
    key = FnvFloat(key, job.lutIntensity);
    key = FnvInt(key, (int64_t)std::hash<std::string>{}(Look().colorLut));
    key = FnvFloat(key, job.volumetricAnisotropy);
    key = FnvInt(key, job.dof ? 1 : 0);
    key = FnvFloat(key, job.dofAperture);
    key = FnvInt(key, job.volumetric ? 1 : 0);
    key = FnvFloat(key, job.volumetricDensity);
    key = FnvInt(key, job.volumetricFull ? 1 : 0);
    key = FnvInt(key, (int64_t)job.debugView);
    key = FnvInt(key, (int64_t)job.lightDebugOff);
    key = FnvFloat(key, view.focusDistance);
    key = FnvFloat(key, view.apertureScale);
    key = FnvEffects(key, job.effects);
    key = FnvStudioPose(key, d);

    StudioGiState& g = studioGi_;
    const bool keyChanged = !g.valid || key != g.key;
    if (keyChanged) {
        g.key = key;
        g.valid = true;
        g.keySince = timeSeconds_;
        g.scale = 0.5f;
        job.width = scaled(baseW, g.scale);
        job.height = scaled(baseH, g.scale);
        if (renderer_.BeginOffline(cmd, view, job)) {
            g.active = true;
            g.warned = false;
            return;
        }
        g.active = false;
        if (!g.warned) {
            LOG_WARN("studio GI preview: could not start (ray tracing scene not built: %zu models)", view.models.size());
            g.warned = true;
        }
        renderer_.Render(cmd, view);
        return;
    }

    // the view held still: the full-resolution job (also after a fast half-resolution job already finished)
    if (g.active && g.scale == 0.5f && timeSeconds_ - g.keySince >= 0.3) {
        g.scale = 1.0f;
        job.width = scaled(baseW, g.scale);
        job.height = scaled(baseH, g.scale);
        if (renderer_.BeginOffline(cmd, view, job)) {
            g.active = true;
            return;
        }
        g.active = false;
        if (!g.warned) {
            LOG_WARN("studio GI preview: could not start (ray tracing scene not built: %zu models)", view.models.size());
            g.warned = true;
        }
    }
    if (g.active && renderer_.OfflineStatus().phase != OfflinePhase::Idle) renderer_.RenderOffline(cmd);
    else renderer_.Render(cmd, view);
}

void App::AfterOfflineFrame() {
    if (offline_.mode == OfflineMode::None) return;
    if (offline_.cancelRequested) {
        renderer_.CancelOffline();
        FinishOffline(true);
        return;
    }
    if (offline_.beginPending) return;
    ImageRGBA8 img;
    const bool alpha = offline_.alpha;
    if (offline_.realtime) {
        renderer_.EndFrameReadback();   // the frame just submitted is queued for its readback
        if (offline_.iter < offline_.iterCount) ++offline_.iter;
        // The ring was full when the frame completed: read the final image synchronously (targets_.ldr still
        // holds it), after draining the older readbacks so the frame order stays exact.
        if (offline_.readbackFallback) {
            offline_.readbackFallback = false;
            ImageRGBA8 older;
            while (renderer_.PollFinalReadback(older, true)) {
                const double r = offline_.pendingRenderSeconds.empty() ? 0.0 : offline_.pendingRenderSeconds.front();
                if (!offline_.pendingRenderSeconds.empty()) offline_.pendingRenderSeconds.pop_front();
                if (!older.Empty()) EncodeOfflineImage(std::move(older), r);
                if (offline_.mode == OfflineMode::None) return;
            }
            if (!renderer_.ReadFinalImage(img, alpha)) {
                LOG_ERROR("offline render: could not read the frame");
                toast_ = {Tr("렌더 결과를 읽을 수 없습니다"), "", {}, true, timeSeconds_ + 8.0};
                FinishOffline(true);
                return;
            }
            const double r = offline_.pendingRenderSeconds.empty() ? 0.0 : offline_.pendingRenderSeconds.front();
            if (!offline_.pendingRenderSeconds.empty()) offline_.pendingRenderSeconds.pop_front();
            EncodeOfflineImage(std::move(img), r);
            if (offline_.mode == OfflineMode::None) return;
        }
        // release every readback whose GPU work has finished, in the order the frames were recorded
        ImageRGBA8 ready;
        while (renderer_.PollFinalReadback(ready, false)) {
            const double r = offline_.pendingRenderSeconds.empty() ? 0.0 : offline_.pendingRenderSeconds.front();
            if (!offline_.pendingRenderSeconds.empty()) offline_.pendingRenderSeconds.pop_front();
            if (!ready.Empty()) EncodeOfflineImage(std::move(ready), r);
            if (offline_.mode == OfflineMode::None) return;   // failed while encoding
        }
        if (offline_.iter < offline_.iterCount) {
            // more passes accumulate into this video frame (PT): keep it
        } else if (offline_.renderedFrame < offline_.frameCount) {
            offline_.beginPending = true;
        } else if (renderer_.PendingReadbacks() == 0) {
            FinishOffline(false);   // every rendered frame is encoded
        }
        return;
    }
    if (renderer_.OfflineStatus().phase != OfflinePhase::Done) return;
    if (!renderer_.ReadOfflineImage(img, alpha)) {
        LOG_ERROR("offline render: could not read the result image");
        toast_ = {Tr("렌더 결과를 읽을 수 없습니다"), "", {}, true, timeSeconds_ + 8.0};
        FinishOffline(true);
        return;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - offline_.imageStartClock).count();
    if (offline_.mode == OfflineMode::Still) {
        offline_.avgImageSeconds = secs;
        std::error_code ec;
        std::filesystem::create_directories(offline_.output.parent_path(), ec);
        const bool ok = SavePngRGBA8(offline_.output, img.Width(), img.Height(), img.mips[0].pixels.data(), img.Width() * 4);
        if (!ok) LOG_ERROR("offline render: could not write %s", PathToUtf8(offline_.output).c_str());
        toast_ = ok ? Toast{Tr("고품질 스크린샷을 저장했습니다"), PathToUtf8(offline_.output.filename()), offline_.output,
                            false, timeSeconds_ + 8.0}
                    : Toast{Tr("스크린샷을 저장할 수 없습니다"), PathToUtf8(offline_.output), {}, true, timeSeconds_ + 8.0};
        offline_.frame = 1;
        FinishOffline(!ok);
        return;
    }
    EncodeOfflineImage(std::move(img), secs);
    if (offline_.mode == OfflineMode::None) return;   // failed while encoding
    if (offline_.frame >= offline_.frameCount)
        FinishOffline(false);
    else
        offline_.beginPending = true;
}

// Hands one finished video image to the async sink. Keeps the preview (every 5th frame), the per-frame log line
// and the timings; advances offline_.frame in rendered order.
void App::EncodeOfflineImage(ImageRGBA8&& img, double renderSeconds) {
    const int index = offline_.frame;
    if (index < offline_.skipEncodeFrames) {
        // Team Render preroll frame: rendered to warm up temporal state, discarded without encoding.
        LOG_INFO("offline video: preroll frame %d/%d (%.3f s)", index + 1, offline_.skipEncodeFrames, renderSeconds);
        ++offline_.frame;
        return;
    }
    const int encodeIndex = index - offline_.skipEncodeFrames;
    // The window preview is the exact image the encoder receives, at its final resolution.
    if (!offline_.background && (encodeIndex == 0 || encodeIndex % 5 == 0) && !img.Empty()) {
        offline_.previewFrame = encodeIndex;
        offline_.previewW = img.Width();
        offline_.previewH = img.Height();
        renderer_.SetOfflinePreviewImage(img);
    }
    // Team Render segment child: the worker app that started it shows this preview (every 5th frame, at most twice a
    // second) in its render screen (DrawTeamWorkerOverlay). Downscaled PNG, replaced atomically.
    if (offline_.teamSegment && (encodeIndex == 0 || encodeIndex % 5 == 0) && !img.Empty()) {
        static auto lastPreview = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (encodeIndex == 0 || std::chrono::duration<double>(now - lastPreview).count() >= 0.5) {
            lastPreview = now;
            uint32_t pw = 0, ph = 0;
            const std::vector<uint8_t> thumb =
                DownscaleRgba8(img.Width(), img.Height(), img.mips[0].pixels.data(), 1280, pw, ph);
            std::vector<uint8_t> png;
            if (EncodePngRGBA8(pw, ph, thumb.data(), pw * 4, png)) {
                const std::filesystem::path dir = teamSeg_.outputPath.parent_path().parent_path();
                std::string bytes(png.begin(), png.end());
                std::string err;
                if (studio::WriteFileAtomic(dir / L"preview.png", bytes, &err)) {
                    const nlohmann::json pj = {{"frame", encodeIndex}, {"width", img.Width()}, {"height", img.Height()}};
                    studio::WriteFileAtomic(dir / L"preview.json", pj.dump(), &err);
                }
            }
        }
    }
    const bool added = offline_.sink && offline_.sink->Push(std::move(img), encodeIndex);
    const auto acceptedAt = std::chrono::steady_clock::now();   // after the sink's back-pressure
    const double encodeSecs = offline_.sink ? offline_.sink->AverageEncodeSeconds() : 0.0;
    offline_.avgEncodeSeconds = encodeSecs;
    if (!added) {
        if (!offline_.finishing) {
            toast_ = {Tr("영상 인코딩에 실패했습니다"), "", {}, true, timeSeconds_ + 8.0};
            FinishOffline(true);
        }
        return;
    }
    double interval = 0.0;   // real-time renderers: wall time since the previous image was accepted
    if (offline_.realtime) {
        // Recording, GPU work (the next frame's BeginFrame fence wait), the readback ring and the encoder overlap,
        // so renderSeconds (CPU record time only) says nothing about the rate. The frame period is the mean
        // interval between accepted images over a sliding window: readback bursts (several ring slots released
        // in one poll) average out, and the window follows the song's heavier / lighter parts.
        constexpr size_t kPeriodWindow = 120;   // intervals
        if (!offline_.doneClock.empty())
            interval = std::chrono::duration<double>(acceptedAt - offline_.doneClock.back()).count();
        offline_.doneClock.push_back(acceptedAt);
        if (offline_.doneClock.size() > kPeriodWindow + 1) offline_.doneClock.pop_front();
        const size_t n = offline_.doneClock.size();
        offline_.avgImageSeconds =
            n >= 2 ? std::chrono::duration<double>(offline_.doneClock.back() - offline_.doneClock.front()).count() /
                         (double)(n - 1)
                   : std::max(0.0, timeSeconds_ - offline_.startWall);   // image 0: the warm-up, conservative
    } else {
        offline_.avgImageSeconds =
            index == 0 ? renderSeconds : (offline_.avgImageSeconds * index + renderSeconds) / (index + 1);
    }
    // a sample render measures the frames after the first of the real-time renderers (the first one warms
    // the GPU up); the GI renderer's single image is long enough that warming up does not matter.
    // Real-time: the throughput interval, at least the encode time (3 sample frames never fill the encoder's
    // queue, so its back-pressure cannot show in the intervals yet; the slowest stage sets the rate).
    if (offline_.mode == OfflineMode::Probe && (!offline_.realtime || index >= 1)) {
        offline_.probeSum += offline_.realtime ? std::max(interval, encodeSecs) : renderSeconds + encodeSecs;
        ++offline_.probeN;
    }
    LOG_INFO("offline video: frame %d/%d (%.3f s, encode %.3f s)", index + 1, offline_.frameCount, renderSeconds,
             encodeSecs);
    ++offline_.frame;
    if (offline_.teamSegment) {
        static auto lastProgressWrite = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (lastProgressWrite.time_since_epoch().count() == 0 ||
            std::chrono::duration<double>(now - lastProgressWrite).count() >= 1.0) {
            const std::filesystem::path progressPath = teamSeg_.outputPath.parent_path().parent_path() / L"progress.txt";
            const int total = std::max(1, teamSeg_.end - teamSeg_.start);
            const int encoded = std::clamp(offline_.frame - offline_.skipEncodeFrames, 0, total);
            std::string progressError;
            studio::WriteFileAtomic(progressPath,
                                    std::to_string(static_cast<float>(encoded) / static_cast<float>(total)),
                                    &progressError);
            // The worker's render screen: frames, preroll and the measured frame time.
            const double elapsed = std::chrono::duration<double>(now - teamSeg_.renderClockStart).count();
            const nlohmann::json pj = {{"encoded", encoded},
                                       {"total", total},
                                       {"preroll", offline_.skipEncodeFrames},
                                       {"rendered", offline_.frame},
                                       {"elapsed", elapsed},
                                       {"avgFrameSeconds", offline_.avgImageSeconds},
                                       {"renderer", offline_.video.renderer}};
            std::string err;
            studio::WriteFileAtomic(progressPath.parent_path() / L"progress.json", pj.dump(), &err);
            lastProgressWrite = now;
        }
    }
}

void App::FinishOffline(bool cancelled) {
    if (offline_.background) {
        // a sample render behind the dialog: keep the measurement, leave the screen and the scene alone
        if (!cancelled && offline_.probeN >= 1) {
            const double perFrame = offline_.probeSum / offline_.probeN;
            settings_.SetVideoProbe(offline_.probeKey, perFrame);
            settings_.Save(settingsPath_);
            LOG_INFO("VIDEO PROBE %s: %.3f s per frame (%d measured)", kVideoRenderers[offline_.video.renderer].label,
                     perFrame, offline_.probeN);
        } else {
            bgProbe_.failedKey = offline_.probeKey;
        }
        CancelBackgroundProbe();
        return;
    }
    const bool probe = offline_.mode == OfflineMode::Probe;
    const bool video = offline_.mode == OfflineMode::Video;
    const bool cli = offline_.fromCli;
    const bool isTeamSeg = offline_.teamSegment;
    const bool lobby = (video || probe) && offline_.fromLobby;
    bool delivered = offline_.mode == OfflineMode::Still && !cancelled;   // the file the user waits for is on disk
    uint32_t teamEncodedFrames = 0;
    offline_.finishing = true;
    if (isTeamSeg) TeamSegmentClearPhysics();
    if (offline_.realtime) ApplyRenderSettings();   // back from the video's fixed-resolution settings
    renderer_.EndFrameReadback();                   // the last recorded frame may not have been signalled yet
    if (offline_.alpha && !probe) {
        // transparent export: the PNG sequence is written by the sink's worker thread
        if (offline_.sink) {
            if (cancelled) offline_.sink->Abort();
            else delivered = offline_.sink->Finish();
            offline_.sink.reset();
        }
        const int written = offline_.frame;
        delivered = delivered && written > 0;
        if (written == 0) {
            if (!toast_.error || toast_.until < timeSeconds_)
                toast_ = {Tr("영상 렌더를 취소했습니다"), "", {}, false, timeSeconds_ + 6.0};
        } else if (cancelled) {
            if (!toast_.error || toast_.until < timeSeconds_)
                toast_ = {Tr("영상 렌더를 중단했습니다"),
                          std::to_string(written) + Tr("프레임까지 저장했습니다 · ") + PathToUtf8(offline_.alphaDir.filename()),
                          offline_.alphaDir, false, timeSeconds_ + 10.0};
        } else {
            toast_ = {Tr("고품질 영상 프레임을 저장했습니다"), PathToUtf8(offline_.alphaDir.filename()), offline_.alphaDir,
                      false, timeSeconds_ + 10.0};
        }
    } else if ((video || probe) && offline_.sink) {
        // drain the remaining readbacks (the last 1-2 frames) before the sink finalizes; a cancelled render
        // discards them so the next job starts with an empty ring
        {
            ImageRGBA8 img;
            while (renderer_.PollFinalReadback(img, true)) {
                const double r = offline_.pendingRenderSeconds.empty() ? 0.0 : offline_.pendingRenderSeconds.front();
                if (!offline_.pendingRenderSeconds.empty()) offline_.pendingRenderSeconds.pop_front();
                if (!cancelled && !img.Empty()) EncodeOfflineImage(std::move(img), r);
            }
        }
        const bool sinkOk = cancelled ? (offline_.sink->Abort(), true) : offline_.sink->Finish();
        // Count after Finish / Abort: the worker encodes behind this thread, so before the drain a short render
        // could still read 0 here and the finished file was deleted below.
        const uint32_t written = offline_.sink->FramesWritten();
        teamEncodedFrames = written;
        delivered = video && !cancelled && sinkOk && written > 0;
        if (!sinkOk && !cancelled) {
            if (!toast_.error) toast_ = {Tr("영상 인코딩에 실패했습니다"), "", {}, true, timeSeconds_ + 8.0};
        }
        offline_.sink.reset();
        std::error_code ec;
        if (probe) {
            std::filesystem::remove(offline_.output, ec);   // the sample frame is only measured, never kept
        } else if (written == 0) {
            std::filesystem::remove(offline_.output, ec);
            if (!toast_.error || toast_.until < timeSeconds_)  // keep an error toast set just before
                toast_ = {Tr("영상 렌더를 취소했습니다"), "", {}, false, timeSeconds_ + 6.0};
        } else if (cancelled) {
            if (!toast_.error || toast_.until < timeSeconds_)
                toast_ = {Tr("영상 렌더를 중단했습니다"),
                          std::to_string(written) + Tr("프레임까지 저장했습니다 · ") + PathToUtf8(offline_.output.filename()),
                          offline_.output, false, timeSeconds_ + 10.0};
        } else if (!toast_.error || toast_.until < timeSeconds_) {
            toast_ = {Tr("고품질 영상을 저장했습니다"), PathToUtf8(offline_.output.filename()), offline_.output, false,
                      timeSeconds_ + 10.0};
        }
    } else if (!video && !probe && cancelled && (!toast_.error || toast_.until < timeSeconds_)) {
        toast_ = {Tr("스크린샷 렌더를 취소했습니다"), "", {}, false, timeSeconds_ + 5.0};
    }
    if (probe) {
        if (!cancelled && offline_.probeN >= 1) {
            const double perFrame = offline_.probeSum / offline_.probeN;
            settings_.SetVideoProbe(offline_.probeKey, perFrame);
            settings_.Save(settingsPath_);
            LOG_INFO("VIDEO PROBE %s: %.3f s per frame (%d measured)", kVideoRenderers[offline_.video.renderer].label,
                     perFrame, offline_.probeN);
            if (!toast_.error || toast_.until < timeSeconds_) {
                char detail[96];
                std::snprintf(detail, sizeof(detail), Tr("프레임당 %.1f초 기준으로 예상 시간을 계산했습니다"), perFrame);
                toast_ = {Tr("시간 측정을 마쳤습니다"), detail, {}, false, timeSeconds_ + 6.0};
            }
        } else if (!toast_.error || toast_.until < timeSeconds_) {
            toast_ = {Tr("시간 측정을 취소했습니다"), "", {}, false, timeSeconds_ + 5.0};
        }
    }
    LOG_INFO("offline render %s: %s", cancelled ? "cancelled" : "finished", PathToUtf8(offline_.output).c_str());
    // A cancelled or failed render never powers the PC off: the user has to see why there is no file. A job that ends
    // behind the open dialog (an MCP render) is not the one its switch was set for.
    if (!videoDialogOpen_) {
        if (shutdownAfterRender_ && delivered) BeginShutdownCountdown(cli);
        shutdownAfterRender_ = false;
    }
    lastRenderedTime_ = -1.0;  // next real-time frame is a camera cut (no stale history)
    if (isTeamSeg) {
        const int expected = std::max(0, teamSeg_.end - teamSeg_.start);
        const bool ok = delivered && (int)teamEncodedFrames == expected;
        std::string err;
        if (!ok) {
            if (cancelled) err = Tr("구간 렌더가 취소되었습니다");
            else if ((int)teamEncodedFrames != expected) err = Tr("구간 렌더 프레임 수가 일치하지 않습니다");
            else err = Tr("영상 인코딩에 실패했습니다");
        }
        offline_ = OfflineJob{};
        TeamSegmentFinish(ok, (int)teamEncodedFrames, err);
        return;
    }
    if (offline_.studio) {
        StudioRestoreAfterRender();   // reads offline_ (the editor's time and camera mode)
        offline_ = OfflineJob{};
        screen_ = studio_ ? Screen::Studio : Screen::Select;
        if (cli && !shutdownPending_) running_ = false;
        return;
    }
    playTime_ = offline_.startSeconds;
    if (scene_ && scene_->hasAudio) audio_.Seek(playTime_);
    offline_ = OfflineJob{};
    if (lobby) {
        UnloadScene();   // a render started from the select screen goes back to it
        screen_ = Screen::Select;
        if (probe) videoDialogOpen_ = true;   // the measurement answers the dialog it came from
    } else {
        screen_ = Screen::Play;
    }
    if (cli && !shutdownPending_) running_ = false;
}

void App::DrawShutdownSwitch(const char* id, float width) {
    const std::string child = std::string(id) + "_area";
    ImGui::BeginChild(child.c_str(), ImVec2(width, ui::Dp(34.0f)), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ui::Switch(id, Tr("완료 후 시스템 종료"), &shutdownAfterRender_);
    if (ImGui::IsItemHovered()) ui::Tooltip(Tr("저장이 끝나면 60초 뒤 PC 전원을 끕니다 (이번 렌더만)"));
    ImGui::EndChild();
}

void App::BeginShutdownCountdown(bool quitIfCancelled) {
    // Automated runs never touch the machine (ExecuteSystemShutdown) and must not wait a minute for it either.
    constexpr double kCountdownSeconds = 60.0, kHeadlessCountdownSeconds = 3.0;
    shutdownPending_ = true;
    shutdownQuitIfCancelled_ = quitIfCancelled;
    shutdownDeadline_ = timeSeconds_ + (HeadlessRun() ? kHeadlessCountdownSeconds : kCountdownSeconds);
    LOG_INFO("SYSTEM SHUTDOWN countdown started");
}

void App::CancelShutdownCountdown() {
    if (!shutdownPending_) return;
    shutdownPending_ = false;
    LOG_INFO("SYSTEM SHUTDOWN countdown cancelled");
    if (shutdownQuitIfCancelled_) running_ = false;
}

void App::ExecuteSystemShutdown() {
    shutdownPending_ = false;
    if (HeadlessRun()) {
        LOG_INFO("SYSTEM SHUTDOWN dry run: an automated run never powers the machine off");
        if (shutdownQuitIfCancelled_) running_ = false;
        return;
    }
    // Before Windows is told: the session may end at any moment after that.
    settings_.Save(settingsPath_);
    StudioCommitLookEdit(true);
    if (studio_ && studio_->Dirty() && !StudioAutosave(true, true)) {
        LOG_ERROR("system shutdown stopped: the recovery file could not be written");
        toast_ = {Tr("시스템을 종료하지 못했습니다"), Tr("저장하지 않은 스튜디오 작업을 복구 파일에 쓰지 못했습니다"), {}, true,
                  timeSeconds_ + 10.0};
        return;
    }
    std::string error;
    if (RequestSystemShutdown(&error)) {
        LOG_INFO("SYSTEM SHUTDOWN requested");
        running_ = false;
        return;
    }
    LOG_ERROR("system shutdown failed: %s", error.c_str());
    toast_ = {Tr("시스템을 종료하지 못했습니다"), error, {}, true, timeSeconds_ + 10.0};
    if (shutdownQuitIfCancelled_) running_ = false;
}

void App::DrawShutdownCountdown() {
    using namespace ui;
    // Armed in a dialog whose job never started (cancelled, or the lobby's scene failed to load): do not carry it over
    // to some later render. A unit song's formation modal and the scene load still lead to the job.
    if (shutdownAfterRender_ && !videoDialogOpen_ && !formationModal_.open && offline_.mode == OfflineMode::None &&
        screen_ != Screen::Loading)
        shutdownAfterRender_ = false;
    if (!shutdownPending_) return;
    if (timeSeconds_ >= shutdownDeadline_) {
        ExecuteSystemShutdown();
        return;
    }
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::OpenPopup("##shutdowncountdown");
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(Dp(420.0f), 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(24.0f), Dp(22.0f)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(P().surface));
    if (ImGui::BeginPopupModal("##shutdowncountdown", nullptr,
                               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const Palette& p = P();
        const ImVec2 c = ImGui::GetCursorScreenPos();
        Text(dl, Font::Semibold, size::Title, c, p.ink, Tr("렌더를 마쳤습니다"));
        char line[96];
        std::snprintf(line, sizeof(line), Tr("%d초 후 시스템을 종료합니다"),
                      (int)std::ceil(std::max(0.0, shutdownDeadline_ - timeSeconds_)));
        Text(dl, Font::Regular, size::Body, ImVec2(c.x, c.y + Dp(32.0f)), p.ink2, line);
        ImGui::Dummy(ImVec2(Dp(372.0f), Dp(64.0f)));
        const bool cancel = Button("##shutdowncancel", Tr("종료 취소"), icon::X, ButtonKind::Primary, ImVec2(180, 40));
        ImGui::SameLine(0.0f, Dp(10.0f));
        const bool now = Button("##shutdownnow", Tr("지금 종료"), nullptr, ButtonKind::Secondary, ImVec2(180, 40));
        if (cancel || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
            CancelShutdownCountdown();
        } else if (now) {
            ImGui::CloseCurrentPopup();
            shutdownDeadline_ = timeSeconds_;
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

void App::DrawOfflineOverlay() {
    using namespace ui;
    ImGuiIO& io = ImGui::GetIO();
    if (!scene_ && !offline_.studio) return;
    OfflineProgress pr = renderer_.OfflineStatus();
    const Palette& p = P();
    const bool video = offline_.mode == OfflineMode::Video;
    const bool probe = offline_.mode == OfflineMode::Probe;
    if (offline_.realtime) {   // the real-time renderers report their own progress
        pr = {};
        pr.phase = OfflinePhase::Render;
        pr.width = renderer_.Stats().outputWidth;
        pr.height = renderer_.Stats().outputHeight;
        pr.fraction = offline_.iterCount > 0 ? (float)offline_.iter / (float)offline_.iterCount : 0.0f;
    }

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##offlineoverlay", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 ds = io.DisplaySize;

    // ---- preview: the exact image handed to the encoder, letterboxed (the live viewport is hidden)
    const bool hasPreview = video && offline_.previewFrame >= 0 && offline_.previewW > 0 && offline_.previewH > 0;
    const uint64_t previewTex = hasPreview ? renderer_.OfflinePreviewTexture() : 0;
    // the shutdown switch's row; not on a sample render (it delivers no file) or a plain command-line job (which never
    // powers the machine off, ExecuteSystemShutdown)
    const bool shutdownRow = !probe && (!HeadlessRun() || !options_.uiScript.empty());
    const float panelH = Dp((video ? 168.0f : 128.0f) + (shutdownRow ? 36.0f : 0.0f));
    const ImVec2 panelTop((ds.x - std::min(ds.x - Dp(40.0f), Dp(720.0f))) * 0.5f, ds.y - Dp(24.0f) - panelH);
    if (previewTex) {
        dl->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(0, 0, 0, 255));
        const float availW = ds.x - Dp(40.0f), availH = ds.y - Dp(40.0f);
        const float scale = std::min(availW / (float)offline_.previewW, availH / (float)offline_.previewH);
        const float iw = (float)offline_.previewW * scale, ih = (float)offline_.previewH * scale;
        const ImVec2 p0((ds.x - iw) * 0.5f, (ds.y - ih) * 0.5f), p1(p0.x + iw, p0.y + ih);
        dl->AddImage((ImTextureID)previewTex, p0, p1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE);
        const std::string caption = Tr("미리보기 · 프레임 ") + std::to_string(offline_.previewFrame + 1) + " / " +
                                    std::to_string(offline_.frameCount);
        const ImVec2 ts = TextSize(Font::Semibold, size::Caption, caption.c_str());
        // top right: the top-left corner holds the render status pill
        const ImVec2 c1(p1.x - Dp(12.0f), p0.y + Dp(12.0f) + ts.y + Dp(10.0f)),
            c0(c1.x - ts.x - Dp(20.0f), p0.y + Dp(12.0f));
        dl->AddRectFilled(c0, c1, IM_COL32(0, 0, 0, 170), Dp(8.0f));
        Text(dl, Font::Semibold, size::Caption, ImVec2(c0.x + Dp(10.0f), c0.y + Dp(5.0f)), IM_COL32(255, 255, 255, 235),
             caption.c_str());
    }

    // ---- bottom-centred progress panel
    const float w = std::min(ds.x - Dp(40.0f), Dp(720.0f));
    const float h = panelH;
    const ImVec2 a(panelTop.x, panelTop.y), b(a.x + w, a.y + h);
    const float rect0[4] = {0, 0, 0, 0};
    FrostedPanel(dl, a, b, Dp(20.0f), (ImTextureID)0, rect0);
    const float x0 = a.x + Dp(20.0f), x1 = b.x - Dp(20.0f);
    const float cx = (a.x + b.x) * 0.5f;

    // row 1: icon + title, cancel button on the right
    const float y = a.y;
    {
        const float cancelW = ButtonWidth(Tr("취소"), true);
        ImGui::SetCursorScreenPos(ImVec2(x1 - cancelW, y + Dp(14.0f)));
        if (Button("##offcancel", Tr("취소"), icon::X, ButtonKind::Secondary, ImVec2(0, 34))) {
            LOG_INFO("offline render: cancel button");
            offline_.cancelRequested = true;
        }
        Icon(dl, video ? icon::FilmStrip : icon::Image, Dp(20.0f), ImVec2(x0 + Dp(10.0f), y + Dp(28.0f)), p.accent);
        Text(dl, Font::Semibold, size::Title, ImVec2(x0 + Dp(30.0f), y + Dp(18.0f)), p.ink,
             video ? Tr("고품질 영상 렌더링") : probe ? Tr("샘플 렌더링으로 시간 측정 중") : Tr("고품질 스크린샷 렌더링"));
    }

    // row 2: status + elapsed
    std::string status;
    if (offline_.realtime) {
        // real-time renderers have no offline phase: the frame loop never waits for a scene preparation
        status = offline_.renderedFrame >= offline_.frameCount && offline_.frameCount > 0 ? Tr("마무리 중…")
                 : offline_.iterCount > 1 ? Tr("프레임 렌더링 · 패스 ") +
                                                std::to_string(std::min(offline_.iter + 1, offline_.iterCount)) + "/" +
                                                std::to_string(offline_.iterCount)
                                          : Tr("프레임 렌더링 중");
    } else if (offline_.beginPending || pr.phase == OfflinePhase::Idle) {
        status = Tr("장면 준비 중…");
    } else if (pr.phase == OfflinePhase::Prepass) {
        status = Tr("이래디언스 캐시 프리패스 · 메인 패스 (") + std::to_string(pr.prepassStep + 1) + "/" +
                 std::to_string(pr.prepassSteps) + ")";
    } else if (pr.phase == OfflinePhase::Render) {
        status = Tr("패스 트레이싱 · ") + std::to_string(pr.samples) + Tr(" spp · 수렴 ") +
                 std::to_string((int)(100.0f * (1.0f - pr.activeFraction))) + "%";
    } else {
        status = Tr("마무리 중…");
    }
    Text(dl, Font::Regular, size::Body, ImVec2(x0, y + Dp(56.0f)), p.ink2, status.c_str());
    {
        const double elapsed = timeSeconds_ - offline_.startWall;
        char fpsText[48];
        std::snprintf(fpsText, sizeof(fpsText), "%.1f", elapsed > 0.5 ? offline_.frame / elapsed : 0.0);
        const std::string right = video && offline_.realtime ? std::string(fpsText) + " fps"
                                  : video ? Tr("이번 프레임 ") + MinSec(timeSeconds_ - offline_.imageStartWall)
                                      : Tr("경과 ") + MinSec(timeSeconds_ - offline_.startWall);
        const ImVec2 ts = TextSize(Font::Regular, size::Caption, right.c_str());
        Text(dl, Font::Regular, size::Caption, ImVec2(x1 - ts.x, y + Dp(57.0f)), p.ink3, right.c_str());
    }

    // row 3: per-image progress bar
    ProgressBar(dl, ImVec2(x0, y + Dp(84.0f)), ImVec2(x1, y + Dp(90.0f)), pr.fraction);

    // rows 4/5 (video only): frame counts, total ETA, overall bar
    if (video) {
        const std::string left =
            Tr("프레임 ") + std::to_string(std::min(offline_.frame + 1, offline_.frameCount)) + " / " +
            std::to_string(offline_.frameCount);
        Text(dl, Font::Semibold, size::Body, ImVec2(x0, y + Dp(102.0f)), p.ink, left.c_str());
        const double elapsed = timeSeconds_ - offline_.startWall;
        // real-time renderers: avgImageSeconds is the measured frame period of the overlapping stages, the encoder
        // bounds it until its queue fills; GI: one image renders, then encodes
        const double perImage = offline_.realtime ? std::max(offline_.avgImageSeconds, offline_.avgEncodeSeconds)
                                                  : offline_.avgImageSeconds + offline_.avgEncodeSeconds;
        const double eta = perImage * (offline_.frameCount - offline_.frame - (double)pr.fraction);
        const std::string right = Tr("경과 ") + Hms(elapsed) + Tr(" · 남은 시간 ") +
                                  (offline_.frame >= 1 ? Tr("약 ") + Hms(eta) : Tr("계산 중"));
        const ImVec2 ts = TextSize(Font::Regular, size::Caption, right.c_str());
        Text(dl, Font::Regular, size::Caption, ImVec2(x1 - ts.x, y + Dp(104.0f)), p.ink3, right.c_str());
        const float frac = offline_.frameCount > 0
                               ? (float)((offline_.frame + (double)pr.fraction) / offline_.frameCount)
                               : 0.0f;
        ProgressBar(dl, ImVec2(x0, y + Dp(128.0f)), ImVec2(x1, y + Dp(134.0f)), frac);
    }

    if (shutdownRow) {
        ImGui::SetCursorScreenPos(ImVec2(x0, b.y - Dp(64.0f)));
        DrawShutdownSwitch("##offshutdown", x1 - x0);
    }

    // last line: format + output file name
    {
        std::string line = std::to_string(pr.width) + "×" + std::to_string(pr.height) + " · ";
        if (video)
            line += std::to_string(offline_.video.fps) + " fps · " + std::to_string(offline_.video.bitrateMbps) + " Mbps · ";
        line += PathToUtf8(offline_.output.filename());
        const ImVec2 ts = TextSize(Font::Regular, size::Caption, line.c_str());
        Text(dl, Font::Regular, size::Caption, ImVec2(cx - ts.x * 0.5f, b.y - Dp(26.0f)), p.ink3, line.c_str());
    }

    // ---- top-left pill
    {
        const std::string labelText =
            offline_.realtime ? std::string(Tr("영상 렌더 · ")) + Tr(kVideoRenderers[offline_.video.renderer].label) + Tr(" · Esc 취소")
                              : Tr("비실시간 렌더 · 전역 조명(GI) · Esc 취소");
        const char* label = labelText.c_str();
        const ImVec2 ts = TextSize(Font::Semibold, size::Caption, label);
        const float pw = ts.x + Dp(28.0f), ph = Dp(30.0f);
        const ImVec2 pa(Dp(20.0f), Dp(20.0f)), pb(pa.x + pw, pa.y + ph);
        FrostedPanel(dl, pa, pb, ph * 0.5f, (ImTextureID)0, rect0);
        Text(dl, Font::Semibold, size::Caption, ImVec2(pa.x + Dp(14.0f), pa.y + (ph - ts.y) * 0.5f), p.ink2, label);
    }

    ImGui::End();
}

VideoRenderConfig App::ActiveVideoConfig() const {
    VideoRenderConfig c = settings_.video;
    // Studio: the project's screen effects (the effects panel) are the one source of the render's effects (issue #12).
    if ((screen_ == Screen::Studio || offline_.studio) && studio_) {
        c.bloom = Look().bloom;
        c.bloomConvolution = Look().bloomConvolution;
        c.volumetric = Look().volumetric;
        c.volumetricDensity = Look().volumetricDensity;
        c.volumetricFull = Look().volumetricFull;
        c.dof = Look().dof;
        c.dofAperture = Look().dofAperture;
        c.rtgi = Look().rtgi > 0;
    }
    if (options_.rtgi >= 0) c.rtgi = options_.rtgi > 0;
    if (options_.offlineFps == 24 || options_.offlineFps == 30 || options_.offlineFps == 60) c.fps = options_.offlineFps;
    if (options_.offlineBitrate > 0) c.bitrateMbps = options_.offlineBitrate;
    if (options_.offlineQuality >= 0) c.quality = options_.offlineQuality;
    if (options_.offlineRenderer >= 0) c.renderer = options_.offlineRenderer;
    if (options_.offlineAlpha >= 0) c.alpha = options_.offlineAlpha != 0;
    if (options_.offlineDlss >= 0) c.dlss = options_.offlineDlss;
    if (options_.dof >= 0) c.dof = options_.dof != 0;
    if (options_.volumetric >= 0) c.volumetric = options_.volumetric != 0;
    if (options_.volumetricDensity > 0.0f) c.volumetricDensity = options_.volumetricDensity;
    if (options_.offlineVolumetric >= 0) c.volumetricFull = options_.offlineVolumetric != 0;
    if (options_.bloomConv >= 0) c.bloomConvolution = options_.bloomConv != 0;
    c.Clamp();
    c.dlss = EffectiveVideoDlss(c);   // what will really run: the time estimate and the probe key follow it
    return c;
}

RenderSettings App::VideoRealtimeSettings(const VideoRenderConfig& cfg) const {
    const VideoResolution& res = kVideoResolutions[std::clamp(cfg.resolution, 0, kVideoResolutionCount - 1)];
    const VideoRealtimeQuality& q = kVideoRealtimeQualities[std::clamp(cfg.quality, 0, kVideoQualityCount - 1)];
    RenderSettings rs = renderer_.Settings();
    rs.fixedResolution = true;
    const bool studio = (screen_ == Screen::Studio || offline_.studio) && studio_ != nullptr;
    if (studio) {
        StudioVideoResolution(cfg.resolution, studio_->AspectRatio(), rs.fixedWidth, rs.fixedHeight);
    } else {
        rs.fixedWidth = res.width;
        rs.fixedHeight = res.height;
    }
    if (options_.offlineSize[0] > 0 && options_.offlineSize[1] > 0) {
        rs.fixedWidth = (uint32_t)(options_.offlineSize[0] & ~1);
        rs.fixedHeight = (uint32_t)(options_.offlineSize[1] & ~1);
    }
    rs.vsync = false;                    // frames are rendered as fast as they complete
    rs.upscaler = UpscalerKind::None;
    rs.renderScale = 1.0f;
    rs.taa = false;
    // DLSS in the real-time video: native AA (DLAA) or Ray Reconstruction, at the video's own resolution
    const int dlss = EffectiveVideoDlss(cfg);
    if (dlss > 0) {
        rs.upscaler = UpscalerKind::DLSS;
        rs.upscalerQuality = UpscalerQuality::NativeAA;
        rs.dlssRayReconstruction = dlss == 2;
    } else {
        rs.dlssRayReconstruction = false;
    }
    rs.renderPath = cfg.Renderer() == VideoRenderer::PathTraced  ? RenderPath::PathTraced
                    : cfg.Renderer() == VideoRenderer::RayTraced ? RenderPath::RayTraced
                                                                  : RenderPath::Raster;
    rs.msaaSamples = q.msaa;
    rs.shadows = studio ? Look().shadows : true;
    rs.shadowMapSize = q.shadowMapSize;
    rs.ssao = studio ? Look().ssao : true;
    rs.ssr = studio ? Look().ssr : true;
    rs.rtaoRays = q.rtaoRays;
    rs.rtaoHistoryMax = 48.0f;
    rs.rtgiPaths = cfg.RtgiActive() ? q.rtgiPaths : 0u;
    rs.rtgiCutPaths = 16;   // a frame without history (the first, a cut) has to look finished on its own
    rs.ptSamples = q.ptSamples;
    rs.ptBounces = q.ptBounces;
    rs.ptHistoryMax = q.historyMax;
    rs.ptHistoryMinAlpha = q.historyMinAlpha;
    rs.ptHistoryCarry = q.historyCarry;
    rs.ptAccumAlbedo = cfg.Renderer() == VideoRenderer::PathTraced;
    // PBR (work unit P2/P5): per-model records drive the look; the debug view is a raster lit-only aid.
    rs.pbrDebug = (PbrDebug)std::clamp(options_.pbrDebug, 0, 7);
    rs.ptDebug = (PtDebug)std::clamp(options_.ptDebug, 0, 3);
    rs.lightDebugOff = (uint32_t)options_.lightDebugOff &
                       (kLightOffSun | kLightOffPunctual | kLightOffEmissive | kLightOffSky);
    rs.bloom = cfg.bloom;
    rs.bloomConvolution = cfg.bloomConvolution;
    rs.bloomIntensity = Look().bloomIntensity;
    rs.bloomThreshold = Look().bloomThreshold;
    rs.bloomLook = Look().bloomLook;
    rs.volumetric = cfg.volumetric;
    rs.volumetricDensity = cfg.volumetricDensity;
    rs.volumetricAnisotropy = Look().volumetricAnisotropy;
    rs.dof = cfg.dof;
    rs.dofAperture = cfg.dofAperture;
    rs.exportAlpha = cfg.alpha;   // transparent export: sky writes alpha 0 and the frame is read as straight RGBA
    rs.packEffects = (offline_.studio && studio_) ? StudioEvaluatedEffects(offline_.frameMmd) : settings_.effectStack;
    return rs;
}

void App::StartVideoRenderLoad() {
    if (selCharacter_ < 0 || selSong_ < 0 || !VideoRendererAvailable(settings_.video.Renderer())) return;
    settings_.video.Clamp();
    settings_.Save(settingsPath_);
    if (videoRangeCustom_) {
        lobbyVideoRange_[0] = videoRangeSec_[0];
        lobbyVideoRange_[1] = videoRangeSec_[1];
    } else {
        lobbyVideoRange_[0] = -1.0;   // whole song
        lobbyVideoRange_[1] = -1.0;
    }
    videoDialogOpen_ = false;
    StartLobbyLoad(LoadTarget::OfflineVideo);
}

void App::ResetVideoRange() {
    videoRangeCustom_ = false;
    videoRangeSec_[0] = 0.0;
    videoRangeSec_[1] = 0.0;
    std::memset(videoRangeText_, 0, sizeof(videoRangeText_));
}

void App::StartOfflineProbe() {
    if (!scene_) return;
    const double t = scene_->endFrame / scene_->motionFps * 0.45;   // a representative moment: neither the intro nor the outro
    StartOfflineVideo(t, t + 1.0 / std::max(1, ActiveVideoConfig().fps), /*fromLobby*/ false, /*probe*/ true);
}

// ---------------------------------------------------------------------------
// Background sample render for the time estimate of the render dialog
// ---------------------------------------------------------------------------

void App::CancelBackgroundProbe() {
    if (!offline_.background) return;
    const bool realtime = offline_.realtime;
    if (!realtime) renderer_.CancelOffline();
    if (offline_.sink) {
        offline_.sink->Abort();
        offline_.sink.reset();
        std::error_code ec;
        std::filesystem::remove(offline_.output, ec);   // the sample frame is only measured, never kept
    }
    // release the readbacks of the sample frames still in flight
    ImageRGBA8 img;
    while (renderer_.PollFinalReadback(img, true)) {}
    offline_ = OfflineJob{};
    renderer_.SetOfflinePresent(true);
    if (realtime) {
        RenderSettings rs = renderer_.Settings();
        rs.headless = false;
        renderer_.SetSettings(rs);
        ApplyRenderSettings();
    }
    lastRenderedTime_ = -1.0;
}

void App::StopVideoProbe(bool unloadScene) {
    CancelBackgroundProbe();
    bgProbe_.pendingKey = 0;
    if (unloadScene && scene_ && bgProbe_.sceneKey != 0 && screen_ == Screen::Select) UnloadScene();
    if (!scene_) bgProbe_.sceneKey = 0;
}

void App::PollProbeScene() {
    if (!bgProbe_.loading || !bgProbe_.loadFuture.valid()) return;
    if (bgProbe_.loadFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    bool ok = bgProbe_.loadFuture.get();
    bgProbe_.loading = false;
    const bool wanted = videoDialogOpen_ && screen_ == Screen::Select && !scene_;
    if (ok && wanted) {
        bgProbe_.package->audioPath.clear();   // the sample render needs no sound
        ok = BuildSceneRuntime(*bgProbe_.package);
        if (ok) {
            bgProbe_.sceneKey = bgProbe_.loadingSceneKey;
            playing_ = false;
            useMotionCamera_ = scene_->camera != nullptr && !options_.freeCamera;
        }
    } else if (!wanted) {
        ok = true;   // nobody waits for it any more: just drop the package
    }
    if (!ok) {
        LOG_WARN("video probe: scene unavailable (%s)", bgProbe_.error.c_str());
        bgProbe_.failedKey = CurrentVideoProbeKey();
    }
    bgProbe_.package.reset();
}

void App::StartBackgroundProbe(uint64_t key) {
    (void)key;
    if (!scene_ || offline_.mode != OfflineMode::None) return;
    useMotionCamera_ = scene_->camera != nullptr && !options_.freeCamera;
    const double t = scene_->endFrame / scene_->motionFps * 0.45;
    StartOfflineVideo(t, t + 1.0 / std::max(1, ActiveVideoConfig().fps), /*fromLobby*/ false, /*probe*/ true,
                      /*background*/ true);
}

void App::UpdateVideoProbe() {
    const bool want = videoDialogOpen_ && screen_ == Screen::Select && selCharacter_ >= 0 && selSong_ >= 0;
    if (!want) {
        if (offline_.background || bgProbe_.sceneKey != 0) StopVideoProbe(true);
        bgProbe_.pendingKey = 0;
        return;
    }
    if (offline_.mode != OfflineMode::None && !offline_.background) return;   // a real render owns the renderer
    if (!VideoRendererAvailable(ActiveVideoConfig().Renderer())) {
        CancelBackgroundProbe();
        bgProbe_.pendingKey = 0;
        return;
    }
    const uint64_t key = CurrentVideoProbeKey();
    if (settings_.FindVideoProbe(key)) {   // this combination was measured before: reuse it
        CancelBackgroundProbe();
        bgProbe_.pendingKey = 0;
        return;
    }
    if (offline_.background) {
        if (offline_.probeKey == key) return;   // already measuring exactly this
        CancelBackgroundProbe();                // the settings changed meanwhile: start over
    }
    if (bgProbe_.failedKey == key) return;

    // the scene is loaded once, at the first combination that needs measuring
    const CharacterAsset& ch = library_.characters[(size_t)selCharacter_];
    const SongAsset songRaw = library_.songs[(size_t)selSong_];
    const SongAsset song = SongAsChosen(songRaw);
    const StageAsset* stage = ResolveSongStage(songRaw);
    const std::string stageId = stage ? stage->id : std::string();
    const uint64_t sceneKey = VideoProbeKey(VideoRenderConfig{}, ch.id, stageId, song.id) | 1u;
    if (!scene_ || bgProbe_.sceneKey != sceneKey) {
        if (scene_ && bgProbe_.sceneKey != 0) UnloadScene();
        if (bgProbe_.loading || scene_) return;
        bgProbe_.package = std::make_unique<ScenePackage>();
        bgProbe_.error.clear();
        bgProbe_.progress.fraction.store(0.0f, std::memory_order_relaxed);
        bgProbe_.loadingSceneKey = sceneKey;
        bgProbe_.loading = true;
        const CharacterAsset c = ch;
        const bool hasStage = stage != nullptr;
        const StageAsset st = hasStage ? *stage : StageAsset{};
        const SongAsset so = song;
        bgProbe_.loadFuture = std::async(std::launch::async, [=, pkg = bgProbe_.package.get(), this] {
            return LoadScenePackage(c, hasStage ? &st : nullptr, so, *pkg, &bgProbe_.progress, &bgProbe_.error,
                                    nullptr, MaterialChoiceResolver());
        });
        return;
    }

    // let a slider drag or a quick series of clicks settle before spending GPU time on a sample
    if (key != bgProbe_.pendingKey) {
        bgProbe_.pendingKey = key;
        bgProbe_.pendingSince = timeSeconds_;
        return;
    }
    if (timeSeconds_ - bgProbe_.pendingSince < 0.8) return;
    StartBackgroundProbe(key);
}

App::VideoProbeStatus App::ProbeStatus() const {
    VideoProbeStatus st;
    if (!videoDialogOpen_ || screen_ != Screen::Select || selCharacter_ < 0 || selSong_ < 0) return st;
    if (offline_.background) {
        st.phase = VideoProbeStatus::Phase::Measuring;
        const double image = offline_.realtime
                                 ? (offline_.iterCount > 0 ? (double)offline_.iter / offline_.iterCount : 0.0)
                                 : (double)renderer_.OfflineStatus().fraction;
        st.fraction = offline_.frameCount > 0
                          ? (float)std::clamp((offline_.frame + image) / offline_.frameCount, 0.0, 1.0)
                          : 0.0f;
        return st;
    }
    const uint64_t key = CurrentVideoProbeKey();
    if (settings_.FindVideoProbe(key) || bgProbe_.failedKey == key) return st;
    if (!VideoRendererAvailable(ActiveVideoConfig().Renderer())) return st;
    st.phase = VideoProbeStatus::Phase::Preparing;
    return st;
}

int App::EffectiveVideoDlss(const VideoRenderConfig& cfg) const {
    const VideoRenderer r = cfg.Renderer();
    if (cfg.dlss <= 0 || cfg.alpha) return 0;   // a transparent export keeps the built-in path (alpha through DLSS is unverified)
    if (r != VideoRenderer::PathTraced && r != VideoRenderer::RayTraced) return 0;
    if (!renderer_.UpscalerAvailable(UpscalerKind::DLSS)) return 0;
    if (cfg.dlss == 2 && !renderer_.RayReconstructionAvailable()) return 0;
    return std::clamp(cfg.dlss, 0, 2);
}

bool App::VideoRendererAvailable(VideoRenderer r) const {
    switch (r) {
    case VideoRenderer::Raster: return true;
    case VideoRenderer::RayTraced:
    case VideoRenderer::PathTraced: return renderer_.RayTracingSupported();
    case VideoRenderer::OfflineGI: return renderer_.OfflineSupported();
    }
    return false;
}

uint64_t App::CurrentVideoProbeKey() const {
    const std::string ch = selCharacter_ >= 0 ? library_.characters[(size_t)selCharacter_].id : std::string();
    const StageAsset* stage = selSong_ >= 0 && (size_t)selSong_ < library_.songs.size()
                                  ? ResolveSongStage(library_.songs[(size_t)selSong_])
                                  : (selStage_ >= 0 ? &library_.stages[(size_t)selStage_] : nullptr);
    const std::string st = stage ? stage->id : std::string();
    const std::string so = selSong_ >= 0 ? library_.songs[(size_t)selSong_].id : std::string();
    return VideoProbeKey(ActiveVideoConfig(), ch, st, so);
}

App::VideoEstimate App::EstimateVideoRender() const {
    VideoEstimate e;
    const VideoRenderConfig cfg = ActiveVideoConfig();
    // the studio's project has no sample render (rough estimate only)
    const bool studio = screen_ == Screen::Studio && studio_ != nullptr;
    double duration = selSong_ >= 0 ? library_.songs[(size_t)selSong_].durationSec : 0.0;
    if (studio) {
        double a = 0, b = 0;
        StudioRenderRange(a, b);
        duration = b - a;
    } else if (videoRangeCustom_) {
        // the dialog's custom range (clamped); an empty range falls back to the whole song
        const double songDur = duration;
        const double a = std::clamp(videoRangeSec_[0], 0.0, songDur);
        const double b = std::clamp(videoRangeSec_[1], 0.0, songDur);
        duration = b > a ? b - a : songDur;
    }
    e.frames = std::max(1, (int)std::floor(duration * cfg.fps + 1e-6));
    const VideoProbe* probe = studio ? nullptr : settings_.FindVideoProbe(CurrentVideoProbeKey());
    e.measured = probe != nullptr;
    e.secondsPerFrame = probe ? probe->secondsPerFrame : EstimatedSecondsPerFrame(cfg, studio ? studio_->AspectRatio() : 0.0f);
    e.totalSeconds = e.frames * e.secondsPerFrame;
    e.fileGigabytes = (double)cfg.bitrateMbps * duration / 8.0 / 1000.0;
    return e;
}

void App::DrawToast() {
    using namespace ui;
    CheckShaderPackErrors();
    if (toast_.title.empty()) return;
    const bool visible = timeSeconds_ < toast_.until;
    const float vis = Anim(ImGui::GetID("##toast"), visible, 8.0f);
    if (vis < 0.01f) {
        if (!visible) toast_ = Toast{};  // clear after fading out
        return;
    }
    const Palette& p = P();
    const ImVec2 tS = TextSize(Font::Semibold, size::Body, toast_.title.c_str());
    const ImVec2 dS = toast_.detail.empty() ? ImVec2(0, 0) : TextSize(Font::Regular, size::Caption, toast_.detail.c_str());
    const float openW = toast_.path.empty() ? 0.0f : ButtonWidth(Tr("폴더 열기"), true);
    const float contentW = std::max(tS.x, dS.x);
    float w = contentW + Dp(16.0f + 24.0f + 12.0f + 20.0f);
    if (!toast_.path.empty()) w += openW + Dp(16.0f);
    const float h = Dp(toast_.detail.empty() ? 52.0f : 66.0f);
    // the studio's ribbon and the viewport's overlay row own the top edge: the toast drops below both
    const float top = screen_ == Screen::Studio && studio_
                          ? Dp(kRibbonHeaderH + (studioRibbonCollapsed_ ? 0.0f : kRibbonToolsH)) + Dp(84.0f)
                          : Dp(20.0f);
    const float y = top - Dp(30.0f) * (1.0f - vis);
    const ImVec2 a((ImGui::GetIO().DisplaySize.x - w) * 0.5f, y), b(a.x + w, y + h);
    const float rect0[4] = {0, 0, 0, 0};

    ImGui::SetNextWindowPos(a);
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::Begin("##toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav |
                     // a toast without its folder button lets clicks through (it sits over the studio viewport)
                     (toast_.path.empty() ? ImGuiWindowFlags_NoInputs : 0));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // The window is exactly the card: its clip rect cut the soft shadow (which spreads past the rounded corners) into
    // a hard rectangle, visible on the light theme. Draw the card unclipped.
    dl->PushClipRectFullScreen();
    FrostedPanel(dl, a, b, Dp(16.0f), (ImTextureID)0, rect0);
    dl->PopClipRect();
    Icon(dl, toast_.error ? icon::Warning : icon::Check, Dp(20.0f), ImVec2(a.x + Dp(20.0f) + Dp(10.0f), (a.y + b.y) * 0.5f),
         toast_.error ? p.danger : p.accent);
    const float tx = a.x + Dp(16.0f + 24.0f + 12.0f);
    Text(dl, Font::Semibold, size::Body, ImVec2(tx, a.y + Dp(8.0f)), p.ink, toast_.title.c_str());
    if (!toast_.detail.empty())
        Text(dl, Font::Regular, size::Caption, ImVec2(tx, a.y + Dp(34.0f)), p.ink2, toast_.detail.c_str());
    if (!toast_.path.empty()) {
        ImGui::SetCursorScreenPos(ImVec2(b.x - Dp(14.0f) - openW, (a.y + b.y - Dp(34.0f)) * 0.5f));
        if (Button("##toastopen", Tr("폴더 열기"), icon::FolderOpen, ButtonKind::Ghost, ImVec2(0, 34))) {
            const std::wstring arg = L"/select,\"" + toast_.path.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        }
    }
    // M6b: the MME suggestion toast offers "적용" (the model's own MME materials); never applied automatically.
    if (!mmeSuggestApply_.empty() && !toast_.error) {
        const char* applyLabel = Tr("MME 켜기");
        const float bw = ButtonWidth(applyLabel, true);
        ImGui::SetCursorScreenPos(ImVec2(b.x - Dp(14.0f) - bw, (a.y + b.y - Dp(34.0f)) * 0.5f));
        if (Button("##toastmme", applyLabel, icon::Sparkle, ButtonKind::Primary, ImVec2(0, 34))) {
            const std::string id = mmeSuggestApply_;
            mmeSuggestApply_.clear();
            settings_.SetCharacterMme(id, MmeChoice{MmeChoice::Auto, {}});
            settings_.Save(settingsPath_);
            toast_ = Toast{Tr("MME 재질을 켰어요"), Tr("다음 재생부터 적용돼요"), {}, false, timeSeconds_ + 4.0};
        }
    }
    ImGui::End();
}

}  // namespace mmdx
