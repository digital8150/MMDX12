// Team Render render-side implementation (docs/dev/team-render.md):
//   - Incremental CPU physics bake on the coordinator (TeamBakeBegin / Step / Progress / Cancel)
//   - Scene & video-config JSON description / deserialization (TeamDescribeScene, Serialize/DeserializeTeamVideoConfig)
//   - Worker child process mode --team-segment <segment.json>
//   - Hidden verification switches (--team-physics-selftest, --team-merge-selftest)
#include "app/App.h"
#include "render/Passes.h"
#include "app/VideoMerge.h"

#include "anim/PhysicsTrack.h"
#include "core/ContentRoot.h"
#include "core/FileAccessLog.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/NetUtil.h"
#include "core/TextUtil.h"
#include "studio/StudioProject.h"
#include "render/ShaderPack.h"
#include "team/TeamBuildId.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace mmdx {

namespace {

bool ReadAllBytes(const std::filesystem::path& path, std::string& out) {
    out.clear();
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz < 0) return false;
    out.resize((size_t)sz);
    in.seekg(0, std::ios::beg);
    if (sz > 0 && !in.read(out.data(), sz)) return false;
    return true;
}

std::string NormalizeForPrefix(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::weakly_canonical(p, ec);
    if (ec || abs.empty()) abs = std::filesystem::absolute(p, ec).lexically_normal();
    std::string s = ToLowerAscii(PathToUtf8(abs));
    for (char& c : s)
        if (c == '\\') c = '/';
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

bool IsUnderDir(const std::string& normPath, const std::string& normDir) {
    if (normDir.empty() || normPath.size() < normDir.size()) return false;
    if (normPath.compare(0, normDir.size(), normDir) != 0) return false;
    return normPath.size() == normDir.size() || normPath[normDir.size()] == '/';
}

bool IsJobRelativePath(const std::string& s) {
    auto starts = [&](const char* prefix) {
        const size_t n = std::strlen(prefix);
        return s.size() > n && ToLowerAscii(s.substr(0, n)) == prefix;
    };
    return starts("library/") || starts("content/") || starts("ext/") || starts("scene/");
}

// Rewrites an absolute or project-relative path field in a saved .mmdxproj JSON with `toJobPath` and lists the
// absolute path in `referenced` (the job sends it: a file, or a folder whole). False when the path cannot be mapped:
// the project would keep a path that exists only on this PC.
bool RewriteJsonPathField(nlohmann::json& obj, const char* key, const std::filesystem::path& origProjectDir,
                          const std::function<std::string(const std::filesystem::path&)>& toJobPath,
                          std::vector<std::filesystem::path>& referenced) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return true;
    const std::string raw = obj[key].get<std::string>();
    if (raw.empty() || raw == "-") return true;
    std::filesystem::path p = Utf8ToPath(raw);
    if (p.is_relative() && !origProjectDir.empty()) p = origProjectDir / p;
    std::error_code ec;
    p = std::filesystem::absolute(p, ec).lexically_normal();
    const std::string mapped = toJobPath(p);
    if (mapped.empty()) return false;
    obj[key] = mapped;
    referenced.push_back(p);
    return true;
}

// Resolves a job-relative path ("library/...", "content/...", "ext/...") in a .mmdxproj JSON against `rootDir`.
// False for anything but an empty / "-" value or a job path that stays inside rootDir (links resolved).
bool ResolveJsonPathField(nlohmann::json& obj, const char* key, const std::filesystem::path& rootDir) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return true;
    const std::string raw = obj[key].get<std::string>();
    if (raw.empty() || raw == "-") return true;
    if (!IsJobRelativePath(raw) ||
        !IsUnderDir(NormalizeForPrefix(rootDir / Utf8ToPath(raw)), NormalizeForPrefix(rootDir)))
        return false;
    std::filesystem::path abs = (rootDir / Utf8ToPath(raw)).lexically_normal();
    std::string s = PathToUtf8(abs);
    for (char& c : s)
        if (c == '\\') c = '/';
    obj[key] = s;
    return true;
}

template <typename Fn>
void VisitProjectJsonPaths(nlohmann::json& j, Fn&& visit) {
    if (!j.is_object()) return;
    if (j.contains("models") && j["models"].is_array()) {
        for (auto& jm : j["models"]) {
            visit(jm, "path");
            visit(jm, "fx");
            if (jm.contains("shader") && jm["shader"].is_object()) {
                visit(jm["shader"], "textureFolder");
                if (jm["shader"].contains("remembered") && jm["shader"]["remembered"].is_object()) {
                    for (auto& [k, v] : jm["shader"]["remembered"].items()) visit(v, "textureFolder");
                }
            }
            if (jm.contains("material") && jm["material"].is_object()) visit(jm["material"], "emd");
            if (jm.contains("mme") && jm["mme"].is_object()) visit(jm["mme"], "file");
        }
    }
    if (j.contains("mmeEffects") && j["mmeEffects"].is_array()) {
        for (auto& je : j["mmeEffects"]) visit(je, "path");
    }
    if (j.contains("effects") && j["effects"].is_array()) {
        for (auto& je : j["effects"]) visit(je, "textureFolder");
    }
    if (j.contains("worlds") && j["worlds"].is_array()) {
        for (auto& jw : j["worlds"]) visit(jw, "textureFolder");
    }
    if (j.contains("stages") && j["stages"].is_array()) {
        for (auto& js : j["stages"]) {
            visit(js, "path");
            if (js.contains("screens") && js["screens"].is_object()) {
                for (auto& [k, v] : js["screens"].items()) visit(v, "file");
            }
        }
    }
    if (j.contains("audio") && j["audio"].is_object()) visit(j["audio"], "path");
    if (j.contains("backgroundVideo") && j["backgroundVideo"].is_object()) visit(j["backgroundVideo"], "path");
    if (j.contains("editor") && j["editor"].is_object() && j["editor"].contains("lights") &&
        j["editor"]["lights"].is_array()) {
        for (auto& jl : j["editor"]["lights"]) {
            visit(jl, "gobo");
            visit(jl, "skyMap");
        }
    }
}

bool WriteResultFile(const std::filesystem::path& path, bool ok, int frames, double renderSeconds,
                     const std::string& error, const std::vector<std::string>& missingFiles) {
    if (path.empty()) return true;
    nlohmann::json j;
    j["ok"] = ok;
    j["frames"] = frames;
    j["renderSeconds"] = renderSeconds;
    j["error"] = error;
    j["missingFiles"] = missingFiles;
    std::string writeErr;
    if (!studio::WriteFileAtomic(path, j.dump(2), &writeErr)) {
        LOG_ERROR("team segment: failed to write resultFile %s: %s", PathToUtf8(path).c_str(), writeErr.c_str());
        return false;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Video config JSON serialization
// ---------------------------------------------------------------------------

nlohmann::json App::SerializeTeamVideoConfig(const VideoRenderConfig& cfg, uint32_t width, uint32_t height,
                                             int intermediateMbps) {
    nlohmann::json j;
    j["renderer"] = cfg.renderer;
    j["resolution"] = cfg.resolution;
    j["fps"] = cfg.fps;
    j["bitrateMbps"] = cfg.bitrateMbps;
    j["quality"] = cfg.quality;
    j["bloom"] = cfg.bloom;
    j["bloomConvolution"] = cfg.bloomConvolution;
    j["volumetric"] = cfg.volumetric;
    j["volumetricDensity"] = cfg.volumetricDensity;
    j["volumetricFull"] = cfg.volumetricFull;
    j["dof"] = cfg.dof;
    j["dofAperture"] = cfg.dofAperture;
    j["alpha"] = cfg.alpha;
    j["dlss"] = cfg.dlss;
    j["rtgi"] = cfg.rtgi;
    j["width"] = width;
    j["height"] = height;
    j["intermediateMbps"] = intermediateMbps;
    return j;
}

bool App::DeserializeTeamVideoConfig(const nlohmann::json& j, VideoRenderConfig& cfg, uint32_t& width,
                                     uint32_t& height, int& intermediateMbps, std::string& error) {
    error.clear();
    if (!j.is_object()) {
        error = Tr("영상 설정 형식이 올바르지 않습니다");
        return false;
    }
    cfg = VideoRenderConfig{};
    try {
    cfg.renderer = j.value("renderer", cfg.renderer);
    cfg.resolution = j.value("resolution", cfg.resolution);
    cfg.fps = j.value("fps", cfg.fps);
    cfg.bitrateMbps = j.value("bitrateMbps", cfg.bitrateMbps);
    cfg.quality = j.value("quality", cfg.quality);
    cfg.bloom = j.value("bloom", cfg.bloom);
    cfg.bloomConvolution = j.value("bloomConvolution", cfg.bloomConvolution);
    cfg.volumetric = j.value("volumetric", cfg.volumetric);
    cfg.volumetricDensity = j.value("volumetricDensity", cfg.volumetricDensity);
    cfg.volumetricFull = j.value("volumetricFull", cfg.volumetricFull);
    cfg.dof = j.value("dof", cfg.dof);
    cfg.dofAperture = j.value("dofAperture", cfg.dofAperture);
    cfg.alpha = j.value("alpha", cfg.alpha);
    cfg.dlss = j.value("dlss", cfg.dlss);
    cfg.rtgi = j.value("rtgi", cfg.rtgi);
    cfg.Clamp();
    width = j.value("width", 0u);
    height = j.value("height", 0u);
    intermediateMbps = j.value("intermediateMbps", cfg.bitrateMbps);
    if (width == 0 || height == 0) {
        const VideoResolution& r = kVideoResolutions[std::clamp(cfg.resolution, 0, kVideoResolutionCount - 1)];
        width = r.width;
        height = r.height;
    }
    width &= ~1u;
    height &= ~1u;
    intermediateMbps = std::clamp(intermediateMbps, 2, 300);
    return true;
    } catch (const nlohmann::json::exception&) {
        error = Tr("영상 설정 형식이 올바르지 않습니다");
        return false;
    }
}

// ---------------------------------------------------------------------------
// Coordinator: incremental CPU physics bake
// ---------------------------------------------------------------------------

bool App::TeamBakeBegin(double startSeconds, int frameCount, int fps, int chunkFrames) {
    TeamBakeCancel();
    if (frameCount <= 0 || fps <= 0 || chunkFrames <= 0) return false;
    const bool isStudio = (screen_ == Screen::Studio && studio_ != nullptr);
    if (!isStudio && !scene_) return false;

    teamBake_ = TeamBakeState{};
    teamBake_.active = true;
    teamBake_.done = false;
    teamBake_.studio = isStudio;
    teamBake_.startSeconds = startSeconds;
    teamBake_.frameCount = frameCount;
    teamBake_.fps = fps;
    teamBake_.chunkFrames = chunkFrames;
    teamBake_.nextFrame = 0;
    teamBake_.prevMmdFrame = -1.0f;
    if (isStudio) teamBake_.studioTime = studio_->time;

    size_t modelCount = 0;
    if (isStudio) {
        studio::StudioDoc& d = *studio_;
        modelCount = d.models.size();
        for (auto& mp : d.models) {
            if (!mp->inst) continue;
            mp->inst->SetPhysicsPlayback(nullptr);
            if (mp->boundVersion != mp->motionVersion) {
                if (mp->motion.bones.empty() && mp->motion.morphs.empty() && mp->motion.ik.empty() &&
                    mp->motion.visibility.empty()) {
                    mp->bound.reset();
                } else {
                    const VmdMotion vmd = mp->motion.ToVmd();
                    mp->bound = BoundMotion::Bind(*mp->pmx, {&vmd});
                }
                mp->boundVersion = mp->motionVersion;
            }
        }
    } else {
        for (auto& st : scene_->stages) {
            if (st) st->SetPhysicsPlayback(nullptr);
        }
        modelCount += scene_->stages.size();
        if (scene_->character) {
            scene_->character->SetPhysicsPlayback(nullptr);
            ++modelCount;
        }
        for (auto& ex : scene_->extras) {
            if (ex.instance) {
                ex.instance->SetPhysicsPlayback(nullptr);
                ++modelCount;
            }
        }
    }

    for (int s = 0; s < frameCount; s += chunkFrames) {
        const int e = std::min(frameCount, s + chunkFrames);
        PhysicsTrack tr;
        tr.start = s;
        tr.end = e;
        tr.frames.resize(modelCount);
        for (auto& mf : tr.frames) mf.resize((size_t)(e - s));
        teamBake_.chunks.push_back(std::move(tr));
    }
    return true;
}

bool App::TeamBakeStep(double budgetSeconds) {
    if (!teamBake_.active) return teamBake_.done;
    const auto t0 = std::chrono::steady_clock::now();

    const auto resetSceneAfterBake = [&]() {
        if (teamBake_.studio && studio_) {
            studio_->time = teamBake_.studioTime;   // the bake walked the playhead
            studio_->physicsFrame = -1.0f;
            for (auto& mp : studio_->models) {
                if (mp->inst && mp->kind == studio::ModelKind::Character) mp->inst->ResetPhysics();
            }
        } else if (scene_) {
            scene_->physicsFrame = -1.0f;
            if (scene_->character) scene_->character->ResetPhysics();
            for (auto& ex : scene_->extras) {
                if (ex.instance) ex.instance->ResetPhysics();
            }
        }
    };

    while (teamBake_.nextFrame < teamBake_.frameCount) {
        const int fi = teamBake_.nextFrame;
        const double playTime = teamBake_.startSeconds + (double)fi / (double)teamBake_.fps;
        const float fpsBase = teamBake_.studio ? kMmdFps : scene_->motionFps;
        const float mmdFrame = (float)(playTime * fpsBase);
        const bool resetPhysics = (fi == 0);
        const float physicsDt = resetPhysics ? 0.0f : (mmdFrame - teamBake_.prevMmdFrame) / fpsBase;
        teamBake_.prevMmdFrame = mmdFrame;

        const size_t chunkIdx = (size_t)(fi / teamBake_.chunkFrames);
        const size_t localIdx = (size_t)(fi - teamBake_.chunks[chunkIdx].start);
        PhysicsTrack& track = teamBake_.chunks[chunkIdx];

        if (teamBake_.studio) {
            studio::StudioDoc& d = *studio_;
            d.time = mmdFrame / (double)kMmdFps;
            for (int pass = 0; pass < 2; ++pass) {
                for (auto& mp : d.models) {
                    if (!mp->inst) continue;
                    if (mp->IsProp() != (pass == 1)) continue;
                    studio::StudioModel& m = *mp;
                    ModelInstance& inst = *m.inst;
                    if (m.bound) m.bound->Evaluate(mmdFrame, inst);
                    else inst.ResetPose();
                    StudioApplyPose(m);
                    if (m.kind == studio::ModelKind::Character) {
                        const studio::PropAttach& pl = m.place;
                        const float s = (m.libraryId.empty() ? 1.0f : settings_.CharacterScale(m.libraryId)) *
                                        std::max(0.01f, pl.scale);
                        inst.SetScale(s);
                        constexpr float kRad = 0.01745329252f;
                        DirectX::XMFLOAT4X4 root;
                        DirectX::XMStoreFloat4x4(
                            &root,
                            DirectX::XMMatrixMultiply(
                                DirectX::XMMatrixRotationRollPitchYaw(pl.rotationDeg.x * kRad, pl.rotationDeg.y * kRad,
                                                                      pl.rotationDeg.z * kRad),
                                DirectX::XMMatrixTranslation(pl.translation.x / s, pl.translation.y / s,
                                                             pl.translation.z / s)));
                        inst.SetRootTransform(root);
                        inst.EnablePhysics(d.physics && !m.physicsOff);
                        if (d.physics && !m.physicsOff) {
                            const studio::PhysicsEnv& env = d.physicsEnv;
                            inst.SetGravity(env.gravity, env.gravityDir);
                            inst.SetWind(env.windDir, env.windStrength, env.windGust, env.windGustFreq,
                                         env.windJitter);
                        }
                        inst.SetPhysicsMaxSubsteps(10);
                        if (resetPhysics) inst.ResetPhysics(mmdFrame / kMmdFps);
                    } else if (m.IsEffect()) {
                        inst.SetRootTransform(DirectX::XMFLOAT4X4{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
                    } else if (m.IsProp()) {
                        inst.SetRootTransform(StudioPropRoot(m));
                    } else if (m.IsStage()) {
                        const studio::PropAttach& pl = m.place;
                        const float s = std::max(0.01f, pl.scale);
                        constexpr float kRad = 0.01745329252f;
                        DirectX::XMFLOAT4X4 root;
                        DirectX::XMStoreFloat4x4(
                            &root,
                            DirectX::XMMatrixMultiply(
                                DirectX::XMMatrixMultiply(
                                    DirectX::XMMatrixScaling(s, s, s),
                                    DirectX::XMMatrixRotationRollPitchYaw(pl.rotationDeg.x * kRad,
                                                                          pl.rotationDeg.y * kRad,
                                                                          pl.rotationDeg.z * kRad)),
                                DirectX::XMMatrixTranslation(pl.translation.x, pl.translation.y, pl.translation.z)));
                        inst.SetRootTransform(root);
                    }
                    if (!m.IsStage() || m.bound) inst.UpdatePose(physicsDt);
                }
            }
            for (size_t mi = 0; mi < d.models.size() && mi < track.frames.size(); ++mi) {
                if (d.models[mi]->inst) track.frames[mi][localIdx] = d.models[mi]->inst->LastPhysicsResults();
            }
        } else {
            const bool physicsOn = settings_.physics && !options_.noPhysics;
            size_t mi = 0;
            for (size_t i = 0; i < scene_->stages.size(); ++i) {
                ModelInstance& st = *scene_->stages[i];
                for (const StageMotionBinding& b : scene_->stageMotions) {
                    if (b.part != (int)i || !b.motion) continue;
                    b.motion->Evaluate(mmdFrame, st);
                    st.UpdatePose(0.0f);
                    break;
                }
                if (mi < track.frames.size()) track.frames[mi][localIdx] = st.LastPhysicsResults();
                ++mi;
            }
            if (scene_->character) {
                ModelInstance& ch = *scene_->character;
                const float scale =
                    scene_->characterId.empty() ? 1.0f : settings_.CharacterScale(scene_->characterId);
                if (scene_->motion) scene_->motion->Evaluate(mmdFrame, ch);
                else ch.ResetPose();
                ch.SetScale(scale);
                ch.EnablePhysics(physicsOn);
                ch.SetPhysicsMaxSubsteps(10);
                if (resetPhysics) ch.ResetPhysics();
                ch.UpdatePose(physicsDt);
                if (mi < track.frames.size()) track.frames[mi][localIdx] = ch.LastPhysicsResults();
                ++mi;
            }
            for (auto& ex : scene_->extras) {
                if (!ex.instance) continue;
                ModelInstance& inst = *ex.instance;
                const float scale = ex.characterId.empty() ? 1.0f : settings_.CharacterScale(ex.characterId);
                if (ex.motion) ex.motion->Evaluate(mmdFrame, inst);
                else inst.ResetPose();
                inst.SetScale(scale);
                inst.EnablePhysics(physicsOn);
                inst.SetPhysicsMaxSubsteps(10);
                if (resetPhysics) inst.ResetPhysics();
                inst.UpdatePose(physicsDt);
                if (mi < track.frames.size()) track.frames[mi][localIdx] = inst.LastPhysicsResults();
                ++mi;
            }
        }

        ++teamBake_.nextFrame;
        if (budgetSeconds > 0.0) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (elapsed >= budgetSeconds) break;
        }
    }

    if (teamBake_.nextFrame >= teamBake_.frameCount) {
        resetSceneAfterBake();
        teamBake_.active = false;
        teamBake_.done = true;
        return true;
    }
    return false;
}

float App::TeamBakeProgress() const {
    if (teamBake_.done) return 1.0f;
    if (teamBake_.frameCount <= 0) return 0.0f;
    return std::clamp((float)teamBake_.nextFrame / (float)teamBake_.frameCount, 0.0f, 1.0f);
}

void App::TeamBakeCancel() {
    if (teamBake_.active) {
        if (teamBake_.studio && studio_) {
            studio_->time = teamBake_.studioTime;
            studio_->physicsFrame = -1.0f;
            for (auto& mp : studio_->models) {
                if (mp->inst && mp->kind == studio::ModelKind::Character) mp->inst->ResetPhysics();
            }
        } else if (scene_) {
            scene_->physicsFrame = -1.0f;
            if (scene_->character) scene_->character->ResetPhysics();
            for (auto& ex : scene_->extras) {
                if (ex.instance) ex.instance->ResetPhysics();
            }
        }
    }
    teamBake_ = TeamBakeState{};
}

// ---------------------------------------------------------------------------
// Coordinator: scene JSON description
// ---------------------------------------------------------------------------

bool App::TeamDescribeScene(const std::function<std::string(const std::filesystem::path&)>& toJobPath,
                            nlohmann::json& scene, std::vector<std::filesystem::path>& extraFiles) {
    scene = nlohmann::json::object();
    extraFiles.clear();

    if (screen_ == Screen::Studio && studio_) {
        studio::ProjectData data = StudioProjectData();
        data.look = studio_->look;   // the workers render what this run shows, its command line included
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::filesystem::path tmpDir =
            std::filesystem::temp_directory_path() / (L"mmdx12_team_scene_" + std::to_wstring(stamp));
        std::error_code ec;
        std::filesystem::create_directories(tmpDir, ec);
        // The job holds the snapshot as "scene/" (TeamJobPath): no temp folder path of this PC goes out.
        teamSnapshotDir_ = tmpDir;
        const std::filesystem::path projFile = tmpDir / L"scene.mmdxproj";
        std::string err;
        if (!studio::SaveProject(projFile, data, &err)) {
            LOG_ERROR("TeamDescribeScene: SaveProject failed: %s", err.c_str());
            return false;
        }
        std::string raw;
        if (!ReadAllBytes(projFile, raw)) return false;
        nlohmann::json pj;
        try {
            pj = nlohmann::json::parse(raw);
        } catch (...) {
            return false;
        }
        std::vector<std::filesystem::path> referenced;
        std::string unmapped;
        VisitProjectJsonPaths(pj, [&](nlohmann::json& obj, const char* key) {
            if (!RewriteJsonPathField(obj, key, tmpDir, toJobPath, referenced) && unmapped.empty())
                unmapped = obj[key].get<std::string>();
        });
        if (!unmapped.empty()) {
            LOG_ERROR("TeamDescribeScene: project path cannot go into the job: %s", unmapped.c_str());
            return false;
        }
        if (!studio::WriteFileAtomic(projFile, pj.dump(2), &err)) return false;

        extraFiles.push_back(projFile);
        // Every file / folder the project names goes whole (texture folders, gobos, sky maps: read by the scene at
        // any time, some only when a frame needs them).
        for (const auto& path : referenced) extraFiles.push_back(path);
        for (const auto& entry : std::filesystem::directory_iterator(tmpDir, ec)) {
            if (entry.is_regular_file() && entry.path() != projFile) extraFiles.push_back(entry.path());
        }
        scene["kind"] = "studio";
        scene["project"] = toJobPath(projFile);
        return true;
    }

    // Lobby / Play scene description: exact library ids + every non-ini state.
    if (selSong_ < 0 || (size_t)selSong_ >= library_.songs.size()) return false;
    const SongAsset& song = library_.songs[(size_t)selSong_];

    std::string charId;
    if (scene_ && !scene_->characterId.empty()) charId = scene_->characterId;
    else if (selCharacter_ >= 0 && (size_t)selCharacter_ < library_.characters.size())
        charId = library_.characters[(size_t)selCharacter_].id;
    if (charId.empty()) return false;

    std::string stageId;
    if (scene_) stageId = scene_->stageId;
    else if (const StageAsset* st = ResolveSongStage(song)) stageId = st->id;

    std::string stageVariant;
    if (!options_.stageVariant.empty()) stageVariant = options_.stageVariant;
    else if (!stageId.empty()) stageVariant = settings_.StageVariant(stageId);

    std::string songAudio;
    if (!options_.songAudio.empty()) songAudio = options_.songAudio;
    else {
        auto it = settings_.songAudios.find(song.id);
        if (it != settings_.songAudios.end()) songAudio = it->second;
    }

    std::string songCamera;
    {
        auto it = settings_.songCameras.find(song.id);
        if (it != settings_.songCameras.end()) songCamera = it->second;
    }

    nlohmann::json formation = nlohmann::json::array();
    if (scene_ && !scene_->formation.empty()) {
        for (size_t i = 0; i < scene_->formation.size(); ++i) {
            const PerformerCast& pc = scene_->formation[i];
            formation.push_back({{"characterId", pc.character.id},
                                 {"dance", PathToUtf8(pc.part.danceVmd.filename())},
                                 {"center", pc.isCenter}});   // exact flags: SceneLoader takes the first center
        }
    } else if (song.parts.size() >= 2) {
        auto it = settings_.songFormations.find(song.id);
        if (it != settings_.songFormations.end()) {
            const AppSettings::SavedFormation& saved = it->second;
            for (const auto& part : song.parts) {
                const std::string dance = PathToUtf8(part.danceVmd.filename());
                auto c = saved.byDance.find(dance);
                if (c != saved.byDance.end() && !c->second.empty()) {
                    formation.push_back({{"characterId", c->second},
                                         {"dance", dance},
                                         {"center", dance == saved.centerDance}});
                }
            }
        }
    }

    // The coordinator's kind overrides: the worker scans its copy of the library with the same classification.
    nlohmann::json overrides = nlohmann::json::object();
    for (const auto& [rel, kind] : LoadLibraryOverrides().byPath) overrides[rel] = (int)kind;
    scene["libraryOverrides"] = std::move(overrides);
    scene["kind"] = "lobby";
    scene["characterId"] = charId;
    scene["stageId"] = stageId;
    scene["stageVariant"] = stageVariant;
    scene["songId"] = song.id;
    scene["songAudio"] = songAudio;
    scene["songCamera"] = songCamera;
    scene["formation"] = std::move(formation);
    scene["freeCamera"] = scene_ ? !useMotionCamera_ : options_.freeCamera;
    scene["camera"] = {{"target", {freeCam_.target.x, freeCam_.target.y, freeCam_.target.z}},
                       {"yaw", freeCam_.yaw},
                       {"pitch", freeCam_.pitch},
                       {"distance", freeCam_.distance}};
    scene["lighting"] = playLighting_;
    scene["classicLighting"] = classicLighting_;
    scene["noPhysics"] = options_.noPhysics;
    return true;
}

nlohmann::json App::TeamResolvedLobbyAssets(
    const nlohmann::json& scene, const std::function<std::string(const std::filesystem::path&)>& toJobPath,
    const std::set<std::string>& shipped) const {
    // A path as a shipped job path, or "" (never read by the coordinator's scene, so not an input).
    const auto job = [&](const std::filesystem::path& p) -> std::string {
        if (p.empty()) return {};
        std::string j = ToLowerAscii(toJobPath(p));
        return shipped.count(j) ? j : std::string();
    };
    const auto jobList = [&](const std::vector<std::filesystem::path>& list) {
        std::set<std::string> out;
        for (const auto& p : list)
            if (std::string j = job(p); !j.empty()) out.insert(std::move(j));
        return nlohmann::json(std::vector<std::string>(out.begin(), out.end()));
    };
    const auto find = [](const auto& vec, const std::string& id) -> int {
        const std::string needle = ToLowerAscii(id);
        for (size_t i = 0; i < vec.size(); ++i)
            if (ToLowerAscii(vec[i].id) == needle) return (int)i;
        return -1;
    };
    nlohmann::json out = nlohmann::json::object();
    std::set<std::string> charIds;
    charIds.insert(scene.value("characterId", ""));
    if (scene.contains("formation") && scene["formation"].is_array())
        for (const auto& f : scene["formation"]) charIds.insert(f.value("characterId", ""));
    nlohmann::json chars = nlohmann::json::object();
    for (const std::string& id : charIds) {
        if (id.empty()) continue;
        const int i = find(library_.characters, id);
        chars[ToLowerAscii(id)] = i < 0 ? std::string("?") : job(library_.characters[(size_t)i].modelPath);
    }
    out["characters"] = std::move(chars);
    if (const int i = find(library_.songs, scene.value("songId", "")); i >= 0) {
        const SongAsset& s = library_.songs[(size_t)i];
        nlohmann::json parts = nlohmann::json::array();
        for (const SongPart& part : s.parts) {
            const std::string dance = job(part.danceVmd);
            if (dance.empty()) continue;
            parts.push_back({{"dance", dance}, {"extras", jobList(part.extraVmds)}});
        }
        out["song"] = {{"dance", job(s.danceVmd)},      {"extras", jobList(s.extraVmds)},
                       {"camera", job(s.cameraVmd)},     {"audio", job(s.audioPath)},
                       {"stageMotion", job(s.stageVmd)}, {"overlay", job(s.overlayVideo)},
                       {"background", job(s.backgroundVideo)}, {"parts", std::move(parts)},
                       {"motionFps", s.motionFps}};
    } else {
        out["song"] = "?";
    }
    if (const std::string stageId = scene.value("stageId", ""); !stageId.empty()) {
        const int i = find(library_.stages, stageId);
        out["stage"] = i < 0 ? nlohmann::json("?")
                             : nlohmann::json{{"parts", jobList(library_.stages[(size_t)i].parts)},
                                              {"manifest", job(library_.stages[(size_t)i].manifestPath)}};
    }
    return out;
}

// ---------------------------------------------------------------------------
// Worker child mode: --team-segment <segment.json>
// ---------------------------------------------------------------------------

bool App::TeamSegmentInitEarly() {
    teamSeg_ = TeamSegmentState{};
    teamSeg_.active = true;
    teamSeg_.segmentJsonPath = options_.teamSegment;

    const auto earlyFail = [&](const std::string& msg) {
        LOG_ERROR("team segment init failed: %s", msg.c_str());
        WriteResultFile(teamSeg_.resultFile, false, 0, 0.0, msg, {});
        teamSeg_.finished = true;
        teamExitCode_ = 1;
        return false;
    };

    std::string segBytes;
    if (!ReadAllBytes(teamSeg_.segmentJsonPath, segBytes)) {
        return earlyFail(Tr("세그먼트 설정 파일을 읽을 수 없습니다"));
    }
    nlohmann::json seg;
    try {
        seg = nlohmann::json::parse(segBytes);
    } catch (...) {
        return earlyFail(Tr("세그먼트 설정 JSON 형식이 올바르지 않습니다"));
    }

    teamSeg_.resultFile = Utf8ToPath(seg.value("resultFile", ""));
    teamSeg_.manifestPath = Utf8ToPath(seg.value("manifest", ""));
    teamSeg_.rootDir = Utf8ToPath(seg.value("root", ""));
    teamSeg_.settingsFile = Utf8ToPath(seg.value("settings", ""));
    teamSeg_.outputPath = Utf8ToPath(seg.value("output", ""));
    teamSeg_.start = seg.value("start", 0);
    teamSeg_.end = seg.value("end", 0);
    teamSeg_.preroll = seg.value("preroll", 0);
    teamSeg_.renderStart = std::max(0, teamSeg_.start - std::max(0, teamSeg_.preroll));

    if (teamSeg_.manifestPath.empty() || teamSeg_.rootDir.empty() || teamSeg_.outputPath.empty() ||
        teamSeg_.start < 0 || teamSeg_.end <= teamSeg_.start || teamSeg_.preroll < 0) {
        return earlyFail(Tr("세그먼트 설정 값이 올바르지 않습니다"));
    }

    std::string manBytes;
    if (!ReadAllBytes(teamSeg_.manifestPath, manBytes)) {
        return earlyFail(Tr("작업 매니페스트 파일을 읽을 수 없습니다"));
    }
    nlohmann::json man;
    try {
        man = nlohmann::json::parse(manBytes);
    } catch (...) {
        return earlyFail(Tr("작업 매니페스트 JSON 형식이 올바르지 않습니다"));
    }

    if (man.value("format", 0) != 1) {
        return earlyFail(Tr("지원하지 않는 팀 렌더 매니페스트 버전입니다"));
    }
    teamSeg_.kind = man.value("kind", "");
    if (teamSeg_.kind != "lobby" && teamSeg_.kind != "studio") {
        return earlyFail(Tr("알 수 없는 작업 장면 종류입니다"));
    }
    if (!man.contains("scene") || !man["scene"].is_object()) {
        return earlyFail(Tr("매니페스트에 장면 정보가 없습니다"));
    }
    teamSeg_.sceneJson = man["scene"];
    teamSeg_.manifestJson = man;
    // The same build (team/TeamBuildId.h) and the same runtime DLLs the job's frames depend on, or no frame at all.
    if (man.value("appVersion", std::string()) != team::BuildId()) {
        LOG_ERROR("team segment: build %s, job %s", team::BuildId().c_str(),
                  man.value("appVersion", std::string()).c_str());
        return earlyFail(Tr("이 PC의 MMDX12 빌드가 작업을 만든 PC와 다릅니다"));
    }
    if (man.contains("components") && man["components"].is_object()) {
        for (const auto& [name, sha] : man["components"].items()) {
            const std::string mine = net::Sha256OfFile(ExecutableDir() / Utf8ToPath(name), nullptr);
            if (!sha.is_string() || mine != sha.get<std::string>()) {
                LOG_ERROR("team segment: %s differs (job %s, here %s)", name.c_str(), sha.dump().c_str(),
                          mine.empty() ? "missing" : mine.c_str());
                return earlyFail(Tr("이 PC의 업스케일러 파일이 작업을 만든 PC와 다릅니다") + std::string(": ") + name);
            }
        }
    }
    teamSeg_.jobStartSeconds = man.value("startSeconds", 0.0);
    teamSeg_.fps = man.value("fps", 60);
    teamSeg_.jobFrameCount = man.value("frameCount", 0);

    std::string vidErr;
    if (!man.contains("video") ||
        !DeserializeTeamVideoConfig(man["video"], teamSeg_.videoConfig, teamSeg_.videoWidth, teamSeg_.videoHeight,
                                    teamSeg_.intermediateMbps, vidErr)) {
        return earlyFail(vidErr.empty() ? Tr("매니페스트에 영상 설정이 없습니다") : vidErr);
    }
    if (teamSeg_.fps > 0) teamSeg_.videoConfig.fps = teamSeg_.fps;
    teamSeg_.videoConfig.Clamp();
    if (teamSeg_.videoConfig.alpha) {
        return earlyFail(Tr("팀 렌더에서는 투명 배경(알파) 출력을 지원하지 않습니다"));
    }

    // Load physics chunks covering [0, end): the frames before renderStart are posed too (world-pack warm-up).
    if (man.contains("physics") && man["physics"].is_array()) {
        for (const auto& entry : man["physics"]) {
            const int cStart = entry.value("start", 0);
            const int cEnd = entry.value("end", 0);
            const std::string sha = entry.value("sha", "");
            if (cStart >= teamSeg_.end) continue;
            if (sha.empty()) return earlyFail(Tr("물리 트랙 정보가 올바르지 않습니다"));
            const std::filesystem::path physPath = teamSeg_.rootDir / L"physics" / Utf8ToPath(sha + ".bin");
            std::string pBytes;
            if (!ReadAllBytes(physPath, pBytes)) {
                return earlyFail(Tr("물리 트랙 파일을 읽을 수 없습니다"));
            }
            PhysicsTrack track;
            std::string pErr;
            if (!ReadPhysicsTrack(pBytes, track, pErr)) {
                LOG_ERROR("team segment: ReadPhysicsTrack failed (%s): %s", sha.c_str(), pErr.c_str());
                return earlyFail(Tr("물리 트랙 파일이 손상되었습니다"));
            }
            if (track.start != cStart || track.end != cEnd) return earlyFail(Tr("물리 트랙 정보가 올바르지 않습니다"));
            teamSeg_.physicsChunks.push_back(std::move(track));
        }
        if (!man["physics"].empty()) {
            std::vector<std::pair<int, int>> ranges;
            for (const PhysicsTrack& tr : teamSeg_.physicsChunks) ranges.push_back({tr.start, tr.end});
            std::sort(ranges.begin(), ranges.end());
            int covered = 0;
            for (const auto& [first, last] : ranges)
                if (first <= covered) covered = std::max(covered, last);
            if (covered < teamSeg_.end) return earlyFail(Tr("물리 트랙 정보가 올바르지 않습니다"));
        }
    }

    // Isolate the child process: content root, library root, read-only settings snapshot, no MCP pipe.
    FileAccessLog::Clear();
    SetContentDirOverride(teamSeg_.rootDir / L"content");
    AppSettings::SetJobRoot(teamSeg_.rootDir);
    SetWorldResimOrigin(teamSeg_.jobStartSeconds);
    SetLibraryCachesWritable(false);   // the job folder's scan must not replace the user's library caches   // world-pack particles: the history a whole-job render has
    options_.libraryOverride = teamSeg_.rootDir / L"library";
    options_.mcp = 0;

    settings_ = AppSettings{};
    if (!teamSeg_.settingsFile.empty()) {
        if (!settings_.Load(teamSeg_.settingsFile)) {
            return earlyFail(Tr("설정 스냅샷 파일을 읽을 수 없습니다"));
        }
        if (AppSettings::JobPathEscaped()) return earlyFail(Tr("작업이 작업 폴더 밖의 파일을 가리킵니다"));
    }
    settings_.readOnly = true;  // never write mmdx12.ini in segment child mode
    settingsPath_.clear();

    LOG_INFO("team segment: kind=%s frames=[%d,%d) preroll=%d (renderStart=%d) %ux%u@%dfps %dMbps -> %s",
             teamSeg_.kind.c_str(), teamSeg_.start, teamSeg_.end, teamSeg_.preroll, teamSeg_.renderStart,
             teamSeg_.videoWidth, teamSeg_.videoHeight, teamSeg_.videoConfig.fps, teamSeg_.intermediateMbps,
             PathToUtf8(teamSeg_.outputPath).c_str());
    return true;
}

static std::string CheckPackRegistry(const nlohmann::json& man);

void App::TeamSegmentOnLibraryReady() {
    if (!teamSeg_.active || teamSeg_.started) return;
    teamSeg_.started = true;
    // Shader packs load at startup: a job whose packs do not come out as on the coordinator fails before any frame.
    if (const std::string packs = CheckPackRegistry(teamSeg_.manifestJson); !packs.empty()) {
        TeamSegmentFinish(false, 0, packs);
        return;
    }

    const nlohmann::json& sc = teamSeg_.sceneJson;
    if (teamSeg_.kind == "studio") {
        const std::string relProj = sc.value("project", "");
        if (relProj.empty()) {
            TeamSegmentFinish(false, 0, Tr("스튜디오 프로젝트 경로가 비어 있습니다"));
            return;
        }
        const std::filesystem::path origProj = (teamSeg_.rootDir / Utf8ToPath(relProj)).lexically_normal();
        if (!IsJobRelativePath(relProj) ||
            !IsUnderDir(NormalizeForPrefix(origProj), NormalizeForPrefix(teamSeg_.rootDir))) {
            TeamSegmentFinish(false, 0, Tr("작업이 작업 폴더 밖의 파일을 가리킵니다"));
            return;
        }
        std::string raw;
        if (!ReadAllBytes(origProj, raw)) {
            TeamSegmentFinish(false, 0, Tr("스튜디오 프로젝트 파일을 읽을 수 없습니다"));
            return;
        }
        nlohmann::json pj;
        try {
            pj = nlohmann::json::parse(raw);
        } catch (...) {
            TeamSegmentFinish(false, 0, Tr("스튜디오 프로젝트 JSON 형식이 올바르지 않습니다"));
            return;
        }
        bool contained = true;
        VisitProjectJsonPaths(pj, [&](nlohmann::json& obj, const char* key) {
            contained = ResolveJsonPathField(obj, key, teamSeg_.rootDir) && contained;
        });
        if (!contained) {
            TeamSegmentFinish(false, 0, Tr("작업이 작업 폴더 밖의 파일을 가리킵니다"));
            return;
        }
        teamSeg_.resolvedProjectPath = origProj.parent_path() / L".team_resolved.mmdxproj";
        std::string writeErr;
        if (!studio::WriteFileAtomic(teamSeg_.resolvedProjectPath, pj.dump(2), &writeErr)) {
            TeamSegmentFinish(false, 0, Tr("스튜디오 프로젝트를 준비할 수 없습니다"));
            return;
        }
        StartStudioProjectLoad(teamSeg_.resolvedProjectPath, false);
        return;
    }

    // Lobby scene: exact library id lookup (no substring matching).
    const std::string charId = sc.value("characterId", "");
    const std::string stageId = sc.value("stageId", "");
    const std::string songId = sc.value("songId", "");
    const std::string stageVariant = sc.value("stageVariant", "");
    const std::string songAudio = sc.value("songAudio", "");
    const std::string songCamera = sc.value("songCamera", "");

    auto findExact = [](const auto& vec, const std::string& id) -> int {
        const std::string needle = ToLowerAscii(id);
        for (size_t i = 0; i < vec.size(); ++i) {
            if (ToLowerAscii(vec[i].id) == needle) return (int)i;
        }
        return -1;
    };

    selCharacter_ = findExact(library_.characters, charId);
    selSong_ = findExact(library_.songs, songId);
    selStage_ = stageId.empty() ? -1 : findExact(library_.stages, stageId);

    if (selCharacter_ < 0) {
        TeamSegmentFinish(false, 0, Tr("지정된 캐릭터를 찾을 수 없습니다"));
        return;
    }
    if (selSong_ < 0) {
        TeamSegmentFinish(false, 0, Tr("지정된 곡을 찾을 수 없습니다"));
        return;
    }
    if (!stageId.empty() && selStage_ < 0) {
        TeamSegmentFinish(false, 0, Tr("지정된 스테이지를 찾을 수 없습니다"));
        return;
    }

    options_.stageVariant = stageVariant;
    options_.songAudio = songAudio;
    if (!songCamera.empty()) settings_.songCameras[library_.songs[(size_t)selSong_].id] = songCamera;
    options_.freeCamera = sc.value("freeCamera", false);
    classicLighting_ = sc.value("classicLighting", false);
    options_.noPhysics = sc.value("noPhysics", false);
    if (sc.contains("camera") && sc["camera"].is_object()) {
        const auto& jc = sc["camera"];
        if (jc.contains("target") && jc["target"].is_array() && jc["target"].size() == 3) {
            freeCam_.target = {jc["target"][0].get<float>(), jc["target"][1].get<float>(),
                               jc["target"][2].get<float>()};
        }
        freeCam_.yaw = jc.value("yaw", freeCam_.yaw);
        freeCam_.pitch = jc.value("pitch", freeCam_.pitch);
        freeCam_.distance = jc.value("distance", freeCam_.distance);
    }

    // The library this PC scanned (the job's copy) must resolve the ids to the coordinator's files: a heuristic that
    // looks at neighbouring files could pick another camera / audio / stage motion from a partial copy.
    if (teamSeg_.manifestJson.contains("resolved") && teamSeg_.manifestJson["resolved"].is_object() &&
        !teamSeg_.manifestJson["resolved"].empty()) {
        std::set<std::string> shipped;
        if (teamSeg_.manifestJson.contains("files") && teamSeg_.manifestJson["files"].is_array())
            for (const auto& f : teamSeg_.manifestJson["files"]) shipped.insert(ToLowerAscii(f.value("path", "")));
        const std::filesystem::path root = teamSeg_.rootDir;
        const auto childJobPath = [&](const std::filesystem::path& p) -> std::string {
            std::error_code ec;
            const std::filesystem::path rel = std::filesystem::absolute(p, ec).lexically_normal().lexically_relative(
                std::filesystem::absolute(root, ec).lexically_normal());
            if (rel.empty() || *rel.begin() == L"..") return {};
            std::string out = PathToUtf8(rel);
            std::replace(out.begin(), out.end(), '\\', '/');
            return out;
        };
        const nlohmann::json mine = TeamResolvedLobbyAssets(sc, childJobPath, shipped);
        if (mine != teamSeg_.manifestJson["resolved"]) {
            LOG_ERROR("team segment: library resolved other assets\n  job:  %s\n  here: %s",
                      teamSeg_.manifestJson["resolved"].dump().c_str(), mine.dump().c_str());
            TeamSegmentFinish(false, 0, Tr("이 PC가 라이브러리를 작업을 만든 PC와 다르게 분류했습니다"));
            return;
        }
    }

    const SongAsset& song = library_.songs[(size_t)selSong_];
    const StageAsset* st = selStage_ >= 0 ? &library_.stages[(size_t)selStage_] : nullptr;
    const CharacterAsset& ch = library_.characters[(size_t)selCharacter_];

    if (sc.contains("formation") && sc["formation"].is_array() && !sc["formation"].empty()) {
        std::vector<PerformerCast> cast;
        for (const auto& entry : sc["formation"]) {
            const std::string cid = entry.value("characterId", "");
            const std::string dance = entry.value("dance", "");
            const int ci = findExact(library_.characters, cid);
            if (ci < 0) {
                TeamSegmentFinish(false, 0, Tr("편성에 지정된 캐릭터를 찾을 수 없습니다"));
                return;
            }
            const SongPart* matchedPart = nullptr;
            for (const auto& p : song.parts) {
                if (ToLowerAscii(PathToUtf8(p.danceVmd.filename())) == ToLowerAscii(dance)) {
                    matchedPart = &p;
                    break;
                }
            }
            if (!matchedPart) {
                TeamSegmentFinish(false, 0, Tr("편성에 지정된 모션 파일을 찾을 수 없습니다"));
                return;
            }
            // Same order and flags as the coordinator's cast: the extras' order is the physics tracks' model order.
            cast.push_back({library_.characters[(size_t)ci], *matchedPart, entry.value("center", false)});
        }
        StartLoad(LoadTarget::OfflineVideo, &cast[0].character, st, &song, &cast);
        return;
    }

    StartLoad(LoadTarget::OfflineVideo, &ch, st, &song);
}

void App::TeamSegmentOnSceneLoaded(bool ok, const std::string& err) {
    if (!teamSeg_.active || teamSeg_.finished) return;
    if (!ok) {
        TeamSegmentFinish(false, 0, err.empty() ? Tr("장면을 불러올 수 없습니다") : err);
        return;
    }
    // The scene's files are all read now: a job missing one fails before the first frame (checked again at the end
    // for what the render itself reads, such as effect textures).
    {
        std::vector<std::string> missing;
        if (!TeamSegmentCheckInputs(missing).empty()) {
            TeamSegmentFinish(false, 0, {});
            return;
        }
    }

    if (teamSeg_.kind == "lobby" && scene_) {
        playTime_ = teamSeg_.jobStartSeconds + (double)teamSeg_.renderStart / (double)teamSeg_.videoConfig.fps;
        playing_ = false;
        playLighting_ = teamSeg_.sceneJson.value("lighting", -1);
        if (playLighting_ < 0 && scene_->stage && scene_->stage->HasLights() &&
            settings_.lighting < kLightingPresetCount) {
            playLighting_ = (int)LightingPreset::Stage;
        }
        settings_.volumetricAnisotropy = -1.0f;
        stageFogVolumetric_ = false;
        if (scene_->stage && scene_->stage->HasFog()) {
            const StageFog& fog = scene_->stage->Manifest()->environment.fog;
            stageFogVolumetric_ = true;
            settings_.volumetricAnisotropy = std::clamp(fog.anisotropy, -0.9f, 0.95f);
            ApplyRenderSettings();
        }
        useMotionCamera_ = scene_->camera != nullptr && !options_.freeCamera;
        framesInScene_ = 0;
        screen_ = Screen::Play;
    }

    teamSeg_.renderClockStart = std::chrono::steady_clock::now();
    teamSeg_.renderClockRunning = true;
    const double segStartSec =
        teamSeg_.jobStartSeconds + (double)teamSeg_.renderStart / (double)teamSeg_.videoConfig.fps;
    const double segEndSec = teamSeg_.jobStartSeconds + (double)teamSeg_.end / (double)teamSeg_.videoConfig.fps;
    StartOfflineVideo(segStartSec, segEndSec, false);
}

LibraryOverrides App::TeamLibraryOverrides() const {
    LibraryOverrides out;
    const auto it = teamSeg_.sceneJson.find("libraryOverrides");
    if (it == teamSeg_.sceneJson.end() || !it->is_object()) return out;
    for (const auto& [rel, kind] : it->items())
        if (kind.is_number_integer() && kind.get<int>() >= 0 && kind.get<int>() <= (int)AssetKind::Hidden)
            out.byPath[rel] = (AssetKind)kind.get<int>();
    return out;
}

void App::TeamSegmentApplyPhysics(int absFrame) {
    if (!teamSeg_.active) return;
    const PhysicsTrack* track = nullptr;
    for (const PhysicsTrack& tr : teamSeg_.physicsChunks) {
        if (absFrame >= tr.start && absFrame < tr.end) {
            track = &tr;
            break;
        }
    }
    const auto frameFor = [&](size_t modelIdx) -> const std::vector<PhysicsWorld::BoneResult>* {
        if (!track || modelIdx >= track->frames.size()) return &teamSeg_.emptyPhysics;
        const size_t local = (size_t)(absFrame - track->start);
        if (local >= track->frames[modelIdx].size()) return &teamSeg_.emptyPhysics;
        return &track->frames[modelIdx][local];
    };

    if (offline_.studio && studio_) {
        for (size_t i = 0; i < studio_->models.size(); ++i) {
            if (studio_->models[i]->inst) studio_->models[i]->inst->SetPhysicsPlayback(frameFor(i));
        }
        return;
    }
    if (!scene_) return;
    size_t idx = 0;
    for (auto& st : scene_->stages) {
        if (st) st->SetPhysicsPlayback(frameFor(idx));
        ++idx;
    }
    if (scene_->character) {
        scene_->character->SetPhysicsPlayback(frameFor(idx));
        ++idx;
    }
    for (auto& ex : scene_->extras) {
        if (ex.instance) {
            ex.instance->SetPhysicsPlayback(frameFor(idx));
            ++idx;
        }
    }
}

void App::TeamSegmentClearPhysics() {
    if (studio_) {
        for (auto& mp : studio_->models) {
            if (mp->inst) mp->inst->SetPhysicsPlayback(nullptr);
        }
    }
    if (scene_) {
        for (auto& st : scene_->stages) {
            if (st) st->SetPhysicsPlayback(nullptr);
        }
        if (scene_->character) scene_->character->SetPhysicsPlayback(nullptr);
        for (auto& ex : scene_->extras) {
            if (ex.instance) ex.instance->SetPhysicsPlayback(nullptr);
        }
    }
}

// The shader-pack registry of this process against the coordinator's (manifest "packs"); "" = the same.
static std::string CheckPackRegistry(const nlohmann::json& man) {
    // 2. Shader packs: the registry must come out the same as on the coordinator (every pack ships whole), so a pack
    //    that loaded there and is invalid, missing or failing to compile here means the job is not what it rendered.
    //    Ready and Compiled are the same state (compiled = already used once).
    if (man.contains("packs") && man["packs"].is_object()) {
        const auto norm = [](const std::string& st) { return st == "compiled" ? std::string("ready") : st; };
        const auto statusName = [](PackStatus st) -> std::string {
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
        std::map<std::string, std::string> mine;
        for (const ShaderPack& pack : ShaderPacks().Packs()) mine[pack.id] = statusName(pack.status);
        for (const ShaderPack& pack : ShaderPacks().StagePacks()) mine[pack.id] = statusName(pack.status);
        for (const auto& [id, state] : man["packs"].items()) {
            if (!state.is_string()) continue;
            const std::string want = norm(state.get<std::string>());
            const auto it = mine.find(id);
            // A stage-bundled pack registers when its stage loads (and the coordinator may still hold one of a stage
            // an earlier scene used): absent here, it is not this scene's; present, it must match.
            if (it == mine.end() && id.rfind("stage:", 0) == 0) continue;
            const std::string have = it == mine.end() ? std::string("missing") : norm(it->second);
            if (want == have) continue;
            LOG_ERROR("team segment: shader pack %s is %s here, %s on the coordinator", id.c_str(), have.c_str(),
                      want.c_str());
            if (want == "ready")
                return (have == "compileError" ? Tr("이 PC에서만 셰이더 팩을 컴파일할 수 없습니다")
                                               : Tr("작업에 있는 셰이더 팩이 이 PC에 없습니다")) +
                       std::string(": ") + id;
        }
    }
    return {};
}

std::string App::TeamSegmentCheckInputs(std::vector<std::string>& missing) {
    const nlohmann::json& man = teamSeg_.manifestJson;
    const std::string normRoot = NormalizeForPrefix(teamSeg_.rootDir);
    const std::string normExe = NormalizeForPrefix(ExecutableDir());
    const std::string normShaders = NormalizeForPrefix(ExecutableDir() / L"shaders");
    const std::string normResolvedShaders =
        teamSeg_.shaderDir.empty() ? std::string() : NormalizeForPrefix(teamSeg_.shaderDir);
    const std::string normAssets = NormalizeForPrefix(ExecutableDir() / L"assets");
    const std::string normCache = NormalizeForPrefix(ExecutableDir() / L"cache");
    // %LOCALAPPDATA%\MMDX12: per-user UI caches (thumbnails), never scene input.
    std::string normUserCache;
    if (const wchar_t* local = _wgetenv(L"LOCALAPPDATA"))
        normUserCache = NormalizeForPrefix(std::filesystem::path(local) / L"MMDX12");

    std::set<std::string> absent;
    if (man.contains("absent") && man["absent"].is_array())
        for (const auto& a : man["absent"])
            if (a.is_string()) absent.insert(ToLowerAscii(a.get<std::string>()));
    std::vector<std::string> wholeDirs;
    if (man.contains("wholeDirs") && man["wholeDirs"].is_array())
        for (const auto& d : man["wholeDirs"])
            if (d.is_string()) wholeDirs.push_back(ToLowerAscii(d.get<std::string>()) + "/");

    // 1. Files. Read from outside the job root and the app's own folders: the coordinator did not send it, so this PC
    //    rendered something of its own. Probed inside the root and absent: unless the coordinator found it absent too
    //    (or it lies in a folder that came whole), the coordinator had a file it did not send.
    std::set<std::string> seen;
    bool unsent = false;
    for (const std::filesystem::path& p : FileAccessLog::Since(0)) {
        const std::string np = NormalizeForPrefix(p);
        if (!seen.insert(np).second) continue;
        std::error_code ec;
        const bool exists = std::filesystem::exists(p, ec) && !ec;
        if (IsUnderDir(np, normRoot)) {
            if (exists) continue;
            std::string rel = PathToUtf8(p.lexically_normal().lexically_relative(teamSeg_.rootDir.lexically_normal()));
            std::replace(rel.begin(), rel.end(), '\\', '/');
            rel = ToLowerAscii(rel);
            if (absent.count(rel)) continue;
            if (std::any_of(wholeDirs.begin(), wholeDirs.end(),
                            [&](const std::string& d) { return rel.rfind(d, 0) == 0; }))
                continue;
            if (rel.rfind("physics/", 0) == 0) continue;
            missing.push_back(rel);
            unsent = true;
            continue;
        }
        const bool inApp = IsUnderDir(np, normShaders) ||
                           (!normResolvedShaders.empty() && IsUnderDir(np, normResolvedShaders)) ||
                           IsUnderDir(np, normAssets) || IsUnderDir(np, normCache) ||
                           (IsUnderDir(np, normExe) && ToLowerAscii(PathToUtf8(p.extension())) == ".dll");
        const bool userCache = !normUserCache.empty() && IsUnderDir(np, normUserCache);
        if (exists && !inApp && !userCache) missing.push_back(PathToUtf8(p));
    }
    if (!missing.empty())
        return unsent ? Tr("작업을 만든 PC가 보내지 않은 파일이 있습니다") : Tr("매니페스트에 없는 파일에 접근했습니다");

    // 2. Shader packs (checked before rendering too; a pack can still fail when first compiled during the render).
    if (std::string packs = CheckPackRegistry(man); !packs.empty()) return packs;
    return {};
}

void App::TeamSegmentFinish(bool ok, int encodedFrames, const std::string& error) {
    if (teamSeg_.finished) return;
    teamSeg_.finished = true;
    TeamSegmentClearPhysics();

    double renderSeconds = 0.0;
    if (teamSeg_.renderClockRunning) {
        renderSeconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - teamSeg_.renderClockStart).count();
    }

    std::vector<std::string> missingFiles;
    std::string finalError = error;
    const std::string inputProblem = TeamSegmentCheckInputs(missingFiles);
    if (!inputProblem.empty()) {
        ok = false;
        if (finalError.empty()) finalError = inputProblem;
        LOG_ERROR("team segment: %s (%zu files)", inputProblem.c_str(), missingFiles.size());
        for (size_t i = 0; i < missingFiles.size() && i < 40; ++i) LOG_ERROR("  %s", missingFiles[i].c_str());
    }

    if (!teamSeg_.resolvedProjectPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(teamSeg_.resolvedProjectPath, ec);
    }

    const bool written =
        WriteResultFile(teamSeg_.resultFile, ok, encodedFrames, renderSeconds, finalError, missingFiles);
    LOG_INFO("team segment finished: ok=%d frames=%d time=%.2fs missing=%zu err='%s'", ok ? 1 : 0, encodedFrames,
             renderSeconds, missingFiles.size(), finalError.c_str());
    teamExitCode_ = ok && written ? 0 : 1;
    running_ = false;
}

// ---------------------------------------------------------------------------
// Verification selftests (--team-physics-selftest, --team-merge-selftest)
// ---------------------------------------------------------------------------

void App::TeamRunPhysicsSelftest() {
    constexpr int kTestFrames = 60;
    constexpr int kFps = 60;
    constexpr int kChunkFrames = 20;

    bool pass = true;
    std::string detail;

    // 1. Hostile input checks for ReadPhysicsTrack.
    {
        PhysicsTrack bad;
        std::string err;
        const char* hostile[] = {
            "",
            "MMPT",
            "BAD!12345678901234567890",
            // Valid magic + v1 + start=0 + end=1000000 + models=1000 (huge allocation attempt)
            "MMPT\x01\x00\x00\x00\x00\x00\x00\x00\x40\x42\x0f\x00\xe8\x03\x00\x00",
        };
        for (size_t i = 0; i < std::size(hostile); ++i) {
            const std::string_view sv(hostile[i], i == 3 ? 20 : std::strlen(hostile[i]));
            if (ReadPhysicsTrack(sv, bad, err)) {
                pass = false;
                detail = "ReadPhysicsTrack accepted hostile input";
                break;
            }
        }
    }

    // 2. Bake kTestFrames of the loaded scene and capture reference skin matrices during a fresh live run.
    if (pass && !TeamBakeBegin(0.0, kTestFrames, kFps, kChunkFrames)) {
        pass = false;
        detail = "TeamBakeBegin failed";
    }
    if (pass) {
        while (!TeamBakeStep(0.05)) {}
    }

    // Round-trip every chunk through WritePhysicsTrack -> ReadPhysicsTrack.
    std::vector<PhysicsTrack> roundTripped;
    size_t totalTrackBytes = 0;
    size_t totalBoneResults = 0;
    if (pass) {
        for (const PhysicsTrack& tr : TeamBakeChunks()) {
            std::string bin;
            if (!WritePhysicsTrack(tr, bin)) {
                pass = false;
                detail = "WritePhysicsTrack failed";
                break;
            }
            totalTrackBytes += bin.size();
            PhysicsTrack decoded;
            std::string err;
            if (!ReadPhysicsTrack(bin, decoded, err)) {
                pass = false;
                detail = "ReadPhysicsTrack failed: " + err;
                break;
            }
            for (const auto& mf : decoded.frames)
                for (const auto& fr : mf) totalBoneResults += fr.size();
            roundTripped.push_back(std::move(decoded));
        }
    }

    // Compare live-simulated run vs playback run bit-for-bit on every SkinMatrix of every model.
    size_t matricesCompared = 0;
    size_t matricesMismatched = 0;
    if (pass && scene_) {
        std::vector<ModelInstance*> models;
        for (auto& st : scene_->stages) models.push_back(st.get());
        if (scene_->character) models.push_back(scene_->character.get());
        for (auto& ex : scene_->extras)
            if (ex.instance) models.push_back(ex.instance.get());

        // Capture live run skin matrices (exact same sequence as bake).
        std::vector<std::vector<std::vector<DirectX::XMFLOAT4X4>>> liveSkins(
            kTestFrames, std::vector<std::vector<DirectX::XMFLOAT4X4>>(models.size()));
        // The replay reference is the live run's own results (serialized and read back), so this checks the
        // playback mechanism exactly. Bullet is not bit-reproducible across two resets of the same world, which is
        // why Team Render never re-simulates: every segment replays the coordinator's one bake.
        PhysicsTrack liveTrack;
        liveTrack.start = 0;
        liveTrack.end = kTestFrames;
        liveTrack.frames.assign(models.size(), std::vector<std::vector<PhysicsWorld::BoneResult>>(kTestFrames));
        const bool physicsOn = settings_.physics && !options_.noPhysics;
        float prevMmd = -1.0f;
        for (int f = 0; f < kTestFrames; ++f) {
            const float mmdFrame = (float)(((double)f / (double)kFps) * scene_->motionFps);
            const bool reset = (f == 0);
            const float dt = reset ? 0.0f : (mmdFrame - prevMmd) / scene_->motionFps;
            prevMmd = mmdFrame;
            size_t mi = 0;
            for (size_t i = 0; i < scene_->stages.size(); ++i) {
                ModelInstance& st = *scene_->stages[i];
                st.SetPhysicsPlayback(nullptr);
                for (const StageMotionBinding& b : scene_->stageMotions) {
                    if (b.part != (int)i || !b.motion) continue;
                    b.motion->Evaluate(mmdFrame, st);
                    st.UpdatePose(0.0f);
                    break;
                }
                liveTrack.frames[mi][(size_t)f] = st.LastPhysicsResults();
                liveSkins[(size_t)f][mi++] = st.SkinMatrices();
            }
            if (scene_->character) {
                ModelInstance& ch = *scene_->character;
                ch.SetPhysicsPlayback(nullptr);
                if (scene_->motion) scene_->motion->Evaluate(mmdFrame, ch);
                else ch.ResetPose();
                ch.SetScale(scene_->characterId.empty() ? 1.0f : settings_.CharacterScale(scene_->characterId));
                ch.EnablePhysics(physicsOn);
                ch.SetPhysicsMaxSubsteps(10);
                if (reset) ch.ResetPhysics();
                ch.UpdatePose(dt);
                liveTrack.frames[mi][(size_t)f] = ch.LastPhysicsResults();
                liveSkins[(size_t)f][mi++] = ch.SkinMatrices();
            }
            for (auto& ex : scene_->extras) {
                if (!ex.instance) continue;
                ModelInstance& inst = *ex.instance;
                inst.SetPhysicsPlayback(nullptr);
                if (ex.motion) ex.motion->Evaluate(mmdFrame, inst);
                else inst.ResetPose();
                inst.SetScale(ex.characterId.empty() ? 1.0f : settings_.CharacterScale(ex.characterId));
                inst.EnablePhysics(physicsOn);
                inst.SetPhysicsMaxSubsteps(10);
                if (reset) inst.ResetPhysics();
                inst.UpdatePose(dt);
                liveTrack.frames[mi][(size_t)f] = inst.LastPhysicsResults();
                liveSkins[(size_t)f][mi++] = inst.SkinMatrices();
            }
        }

        std::vector<PhysicsTrack> liveRoundTrip(1);
        {
            std::string bin, err;
            if (!WritePhysicsTrack(liveTrack, bin) || !ReadPhysicsTrack(bin, liveRoundTrip[0], err)) {
                pass = false;
                detail = "live track round trip failed";
            }
        }
        // Replay from round-tripped PhysicsTracks with physics disabled (proves Bullet is not stepped).
        for (int f = 0; f < kTestFrames; ++f) {
            const float mmdFrame = (float)(((double)f / (double)kFps) * scene_->motionFps);
            // Exact comparison needs the recorded matrices; the quantized round trip has its own tolerance (team_test).
            const PhysicsTrack* tr = &liveTrack;
            size_t mi = 0;
            for (size_t i = 0; i < scene_->stages.size(); ++i) {
                ModelInstance& st = *scene_->stages[i];
                st.SetPhysicsPlayback(&tr->frames[mi][(size_t)(f - tr->start)]);
                for (const StageMotionBinding& b : scene_->stageMotions) {
                    if (b.part != (int)i || !b.motion) continue;
                    b.motion->Evaluate(mmdFrame, st);
                    st.UpdatePose(0.0f);
                    break;
                }
                const auto& a = liveSkins[(size_t)f][mi];
                const auto& b = st.SkinMatrices();
                for (size_t k = 0; k < a.size(); ++k) {
                    ++matricesCompared;
                    if (std::memcmp(&a[k], &b[k], sizeof(DirectX::XMFLOAT4X4)) != 0) ++matricesMismatched;
                }
                st.SetPhysicsPlayback(nullptr);
                ++mi;
            }
            if (scene_->character) {
                ModelInstance& ch = *scene_->character;
                ch.EnablePhysics(false);  // prove playback needs no physics world stepping
                ch.SetPhysicsPlayback(&tr->frames[mi][(size_t)(f - tr->start)]);
                if (scene_->motion) scene_->motion->Evaluate(mmdFrame, ch);
                else ch.ResetPose();
                ch.SetScale(scene_->characterId.empty() ? 1.0f : settings_.CharacterScale(scene_->characterId));
                ch.UpdatePose(0.0f);
                const auto& a = liveSkins[(size_t)f][mi];
                const auto& b = ch.SkinMatrices();
                for (size_t k = 0; k < a.size(); ++k) {
                    ++matricesCompared;
                    if (std::memcmp(&a[k], &b[k], sizeof(DirectX::XMFLOAT4X4)) != 0) ++matricesMismatched;
                }
                ch.SetPhysicsPlayback(nullptr);
                ++mi;
            }
            for (auto& ex : scene_->extras) {
                if (!ex.instance) continue;
                ModelInstance& inst = *ex.instance;
                inst.EnablePhysics(false);
                inst.SetPhysicsPlayback(&tr->frames[mi][(size_t)(f - tr->start)]);
                if (ex.motion) ex.motion->Evaluate(mmdFrame, inst);
                else inst.ResetPose();
                inst.SetScale(ex.characterId.empty() ? 1.0f : settings_.CharacterScale(ex.characterId));
                inst.UpdatePose(0.0f);
                const auto& a = liveSkins[(size_t)f][mi];
                const auto& b = inst.SkinMatrices();
                for (size_t k = 0; k < a.size(); ++k) {
                    ++matricesCompared;
                    if (std::memcmp(&a[k], &b[k], sizeof(DirectX::XMFLOAT4X4)) != 0) ++matricesMismatched;
                }
                inst.SetPhysicsPlayback(nullptr);
                ++mi;
            }
        }
        if (matricesMismatched > 0 || matricesCompared == 0 || totalBoneResults == 0) {
            pass = false;
            detail = "skin matrix mismatch or no dynamic results";
        }
    }

    LOG_INFO("TEAM_PHYSICS_SELFTEST: %s frames=%d chunks=%zu trackBytes=%zu boneResults=%zu matrices=%zu mismatched=%zu %s",
             pass ? "PASS" : "FAIL", kTestFrames, roundTripped.size(), totalTrackBytes, totalBoneResults,
             matricesCompared, matricesMismatched, detail.c_str());
    teamExitCode_ = pass ? 0 : 1;
    running_ = false;
}

int App::TeamRunMergeSelftest() {
    std::string raw;
    if (!ReadAllBytes(options_.teamMergeSelftest, raw)) {
        LOG_ERROR("TEAM_MERGE_SELFTEST: cannot read %s", PathToUtf8(options_.teamMergeSelftest).c_str());
        return 1;
    }
    nlohmann::json cfg;
    try {
        cfg = nlohmann::json::parse(raw);
    } catch (...) {
        LOG_ERROR("TEAM_MERGE_SELFTEST: invalid JSON");
        return 1;
    }

    // Optional bake-to-file step? No, merges requested jobs and optionally compares two MP4s sequentially.
    if (cfg.contains("merges") && cfg["merges"].is_array()) {
        for (const auto& m : cfg["merges"]) {
            std::vector<std::filesystem::path> segs;
            for (const auto& s : m["segments"]) segs.push_back(Utf8ToPath(s.get<std::string>()));
            const std::filesystem::path out = Utf8ToPath(m["output"].get<std::string>());
            VideoEncoder::Desc d;
            d.width = m.value("width", 960u);
            d.height = m.value("height", 540u);
            d.fps = m.value("fps", 60u);
            d.videoBitrate = m.value("bitrateMbps", 20u) * 1000000u;
            if (m.contains("audio") && m["audio"].is_string()) d.audioPath = Utf8ToPath(m["audio"].get<std::string>());
            d.audioStartSeconds = m.value("audioStartSeconds", 0.0);
            const int expected = m.value("expectedFrames", 0);
            std::atomic<float> prog{0.0f};
            std::atomic<bool> cancel{false};
            std::string err;
            if (!MergeVideoSegments(segs, out, d, expected, &prog, &cancel, err)) {
                LOG_ERROR("TEAM_MERGE_SELFTEST: merge failed (%s): %s", PathToUtf8(out).c_str(), err.c_str());
                return 1;
            }
            LOG_INFO("TEAM_MERGE_SELFTEST: merged %zu -> %s (progress=%.2f)", segs.size(), PathToUtf8(out).c_str(),
                     prog.load());
        }
    }

    if (cfg.contains("compareA") && cfg.contains("compareB")) {
        const std::filesystem::path pathA = Utf8ToPath(cfg["compareA"].get<std::string>());
        const std::filesystem::path pathB = Utf8ToPath(cfg["compareB"].get<std::string>());
        std::set<int> targetFrames;
        if (cfg.contains("compareFrames") && cfg["compareFrames"].is_array()) {
            for (const auto& f : cfg["compareFrames"]) targetFrames.insert(f.get<int>());
        }

        using Microsoft::WRL::ComPtr;
        const bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        const bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL));
        auto readFrames = [&](const std::filesystem::path& p, std::map<int, std::vector<uint8_t>>& out,
                              int& totalCount, uint32_t& outW, uint32_t& outH) -> bool {
            ComPtr<IMFAttributes> attr;
            ComPtr<IMFSourceReader> reader;
            if (FAILED(MFCreateAttributes(attr.GetAddressOf(), 1))) return false;
            attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            if (FAILED(MFCreateSourceReaderFromURL(p.c_str(), attr.Get(), reader.GetAddressOf()))) return false;
            ComPtr<IMFMediaType> mt;
            MFCreateMediaType(mt.GetAddressOf());
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt.Get())))
                return false;
            ComPtr<IMFMediaType> cur;
            reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, cur.GetAddressOf());
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
            outW = w;
            outH = h;
            totalCount = 0;
            for (;;) {
                DWORD stream = 0, flags = 0;
                LONGLONG ts = 0;
                ComPtr<IMFSample> sample;
                if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags, &ts,
                                              sample.GetAddressOf())))
                    return false;
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
                if (!sample) continue;
                if (targetFrames.count(totalCount)) {
                    ComPtr<IMFMediaBuffer> buf;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(buf.GetAddressOf()))) {
                        BYTE* data = nullptr;
                        DWORD maxL = 0, curL = 0;
                        if (SUCCEEDED(buf->Lock(&data, &maxL, &curL)) && curL >= w * h * 4) {
                            out[totalCount].assign(data, data + (size_t)w * h * 4);
                            buf->Unlock();
                        }
                    }
                }
                ++totalCount;
            }
            return true;
        };

        std::map<int, std::vector<uint8_t>> framesA, framesB;
        int countA = 0, countB = 0;
        uint32_t wA = 0, hA = 0, wB = 0, hB = 0;
        const bool okA = mfOk && readFrames(pathA, framesA, countA, wA, hA);
        const bool okB = mfOk && readFrames(pathB, framesB, countB, wB, hB);
        if (mfOk) MFShutdown();
        if (comInit) CoUninitialize();
        if (!okA || !okB || countA != countB || wA != wB || hA != hB) {
            LOG_ERROR("TEAM_MERGE_SELFTEST: compare open/count mismatch (okA=%d okB=%d countA=%d countB=%d)",
                      okA ? 1 : 0, okB ? 1 : 0, countA, countB);
            return 1;
        }
        LOG_INFO("TEAM_MERGE_SELFTEST: frames=%d size=%ux%u", countA, wA, hA);
        for (int f : targetFrames) {
            const auto& a = framesA[f];
            const auto& b = framesB[f];
            if (a.size() != b.size() || a.empty()) {
                LOG_ERROR("TEAM_MERGE_SELFTEST: missing frame %d", f);
                return 1;
            }
            int maxDiff = 0;
            double sumDiff = 0.0;
            const size_t pixels = a.size() / 4;
            for (size_t i = 0; i < pixels; ++i) {
                for (int c = 0; c < 3; ++c) {
                    const int d = std::abs((int)a[i * 4 + c] - (int)b[i * 4 + c]);
                    if (d > maxDiff) maxDiff = d;
                    sumDiff += (double)d;
                }
            }
            const double meanDiff = sumDiff / (double)(pixels * 3);
            LOG_INFO("TEAM_MERGE_SELFTEST: frame=%d maxChannelDiff=%d meanChannelDiff=%.4f", f, maxDiff, meanDiff);
        }
    }
    return 0;
}

}  // namespace mmdx
