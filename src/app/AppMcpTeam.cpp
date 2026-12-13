// MCP tools for Team Render (docs/mcp.md "Team Render"): set up this PC's team, join another team as a worker, start
// / cancel a team render of the current scene and read both sides' state. Thin wrappers over the App::Team* entry
// points the UI uses (UiTeam.cpp); the protocol is in docs/dev/team-render.md.
#include "app/App.h"

#include <string>

#include "app/TeamSession.h"
#include "core/Log.h"
#include "core/TextUtil.h"
#include "core/Timecode.h"

namespace mmdx {

namespace {

const char* PhaseName(TeamRenderPhase ph) {
    switch (ph) {
    case TeamRenderPhase::Idle: return "idle";
    case TeamRenderPhase::Preparing: return "preparing";
    case TeamRenderPhase::Baking: return "baking";
    case TeamRenderPhase::Hashing: return "hashing";
    case TeamRenderPhase::Confirming: return "confirming";
    case TeamRenderPhase::Verifying: return "verifying";
    case TeamRenderPhase::Uploading: return "uploading";
    case TeamRenderPhase::Rendering: return "rendering";
    case TeamRenderPhase::Merging: return "merging";
    case TeamRenderPhase::Done: return "done";
    case TeamRenderPhase::Failed: return "failed";
    case TeamRenderPhase::Cancelled: return "cancelled";
    }
    return "unknown";
}

const char* WorkerPhaseName(TeamWorkerPhase ph) {
    switch (ph) {
    case TeamWorkerPhase::Off: return "off";
    case TeamWorkerPhase::Joining: return "joining";
    case TeamWorkerPhase::Waiting: return "waiting";
    case TeamWorkerPhase::Downloading: return "downloading";
    case TeamWorkerPhase::Rendering: return "rendering";
    case TeamWorkerPhase::Uploading: return "uploading";
    case TeamWorkerPhase::Error: return "error";
    }
    return "unknown";
}

bool Running(TeamRenderPhase ph) {
    return ph != TeamRenderPhase::Idle && ph != TeamRenderPhase::Done && ph != TeamRenderPhase::Failed &&
           ph != TeamRenderPhase::Cancelled;
}

const char* kNoticeText =
    "Team Render sends the scene's files (models, motions, stages, effects, audio), the render settings and the "
    "physics recording to the team server, where team members' PCs download them to render segments. Files are kept "
    "on the server for up to 30 days after their last use. Pass accept_notice: true once the user has agreed.";

} // namespace

bool App::ExecuteMcpTeam(const std::string& tool, const nlohmann::json& args, std::shared_ptr<McpPromise> promise) {
    if (tool.rfind("team_", 0) != 0) return false;

    // Every tool that sends or receives job data needs the data notice; accept_notice: true is the user's consent.
    const auto needNotice = [&]() -> bool {
        if (TeamNoticeAccepted()) return true;
        if (args.value("accept_notice", false)) {
            TeamAcceptNotice();
            return true;
        }
        promise->Reject(std::string("The Team Render data notice is not accepted yet. ") + kNoticeText);
        return false;
    };

    if (tool == "team_status") {
        const TeamConfig& tc = TeamSettings();
        const TeamRenderStatus& st = TeamRenderState();
        nlohmann::json render = {{"phase", PhaseName(st.phase)},
                                 {"progress", st.progress},
                                 {"bytes_done", st.bytesDone},
                                 {"bytes_total", st.bytesTotal},
                                 {"files_done", st.filesDone},
                                 {"files_total", st.filesTotal},
                                 {"send", {{"files", st.send.files}, {"bytes", st.send.bytes},
                                           {"skip_files", st.send.skipFiles}, {"skip_bytes", st.send.skipBytes}}},
                                 {"elapsed_seconds", st.phase == TeamRenderPhase::Idle ? 0.0 : st.elapsedSeconds},
                                 {"error", st.error},
                                 {"output", PathToUtf8(st.output)}};
        nlohmann::json items = nlohmann::json::array();
        for (const TeamRenderStatus::SendItem& it : st.items)
            items.push_back({{"kind", it.kind}, {"name", it.name}, {"files", it.files}, {"bytes", it.bytes},
                             {"send_bytes", it.sendBytes}});
        render["send"]["items"] = std::move(items);
        nlohmann::json segments = nlohmann::json::array();
        for (const TeamSegmentStatus& s : st.segments)
            segments.push_back({{"index", s.index}, {"start", s.start}, {"end", s.end}, {"state", s.state},
                                {"worker", s.workerName}, {"progress", s.progress}});
        render["segments"] = std::move(segments);
        nlohmann::json workers = nlohmann::json::array();
        for (const TeamWorkerInfo& w : st.workers)
            workers.push_back({{"name", w.name}, {"gpu", w.gpu}, {"online", w.online}, {"busy", w.busy},
                               {"compatible", w.compatible}});
        const TeamWorkerStatus& ws = TeamWorkerState();
        promise->Resolve({
            {"server", tc.server},
            {"notice_accepted", TeamNoticeAccepted()},
            {"team", {{"ready", !tc.teamId.empty() && !tc.ownerToken.empty()},
                      {"join_code", tc.joinCode},
                      {"render_here", tc.renderHere},
                      {"workers", std::move(workers)}}},
            {"render", std::move(render)},
            {"worker", {{"phase", WorkerPhaseName(ws.phase)},
                        {"joined_code", tc.workerJoinCode},
                        {"progress", ws.progress},
                        {"bytes_done", ws.bytesDone},
                        {"bytes_total", ws.bytesTotal},
                        {"segments_done", ws.segmentsDone},
                        {"error", ws.error}}},
        });
        return true;
    }

    if (tool == "team_setup") {
        if (!needNotice()) return true;
        if (args.contains("render_here")) TeamSetRenderHere(args["render_here"].get<bool>());
        const TeamConfig& tc = TeamSettings();
        const bool ready = !tc.teamId.empty() && !tc.ownerToken.empty();
        if (args.value("rotate_code", false)) {
            if (!ready) {
                promise->Reject("This PC has no team yet: call team_setup without rotate_code first");
                return true;
            }
            if (!TeamRotateCode()) {
                promise->Reject("Another team call is still running: call team_setup with rotate_code again shortly");
                return true;
            }
            promise->Resolve({{"status", "rotating"}, {"hint", "poll team_status for the new join_code"}});
            return true;
        }
        if (!ready) {
            TeamEnsureTeam();
            promise->Resolve({{"status", "creating"}, {"hint", "poll team_status until team.ready is true"}});
            return true;
        }
        promise->Resolve({{"status", "ready"}, {"join_code", tc.joinCode}, {"render_here", tc.renderHere}});
        return true;
    }

    if (tool == "team_join") {
        const std::string code = args.value("code", std::string());
        if (code.empty()) {
            promise->Reject("team_join needs the team's join code (code)");
            return true;
        }
        if (!needNotice()) return true;
        const TeamWorkerStatus& ws = TeamWorkerState();
        if (ws.phase != TeamWorkerPhase::Off && ws.phase != TeamWorkerPhase::Error) {
            promise->Reject("This PC already works for a team: call team_leave first");
            return true;
        }
        LOG_INFO("team worker: joining over MCP");
        if (!TeamWorkerStart(code)) {
            promise->Reject("The previous worker is still stopping: call team_join again in a few seconds");
            return true;
        }
        promise->Resolve({{"status", "joining"}, {"hint", "poll team_status (worker.phase becomes waiting)"}});
        return true;
    }

    if (tool == "team_leave") {
        TeamWorkerStop();
        promise->Resolve({{"status", "stopped"}});
        return true;
    }

    if (tool == "team_render") {
        if (Running(TeamRenderState().phase)) {
            promise->Reject("A team render is already running: poll team_status or call team_cancel");
            return true;
        }
        if (offline_.mode != OfflineMode::None) {
            promise->Reject("A local render is running");
            return true;
        }
        const bool studio = screen_ == Screen::Studio && studio_;
        if (!studio && selCharacter_ < 0) {
            promise->Reject("A team render needs the studio or a scene picked in the lobby (load_scene)");
            return true;
        }
        if (!needNotice()) return true;
        const TeamConfig& tc = TeamSettings();
        if (tc.teamId.empty() || tc.ownerToken.empty()) {
            promise->Reject("This PC has no team yet: call team_setup first");
            return true;
        }
        if (args.contains("renderer")) {
            const std::string r = args["renderer"];
            if (r != "raster" && r != "rt" && r != "pt" && r != "gi") {
                promise->Reject("Invalid renderer: " + r);
                return true;
            }
        }
        if (args.contains("denoiser")) {
            const std::string d = args["denoiser"];
            if (d != "off" && d != "dlaa" && d != "rr") {
                promise->Reject("denoiser must be off, dlaa or rr");
                return true;
            }
        }
        if (args.contains("fps")) {
            const int fps = args["fps"].get<int>();
            if (fps != 24 && fps != 30 && fps != 60) {
                promise->Reject("fps must be 24, 30 or 60");
                return true;
            }
        }
        if (args.contains("quality")) {
            const int q = args["quality"].get<int>();
            if (q < 0 || q >= kVideoQualityCount) {
                promise->Reject("quality must be 0 (draft) .. 3 (best)");
                return true;
            }
        }
        // start / end: seconds or a timecode; -1 / absent = the whole song (TeamStartRender clamps).
        double bounds[2] = {-1.0, -1.0};
        const char* keys[2] = {"start", "end"};
        for (int i = 0; i < 2; ++i) {
            if (!args.contains(keys[i])) continue;
            const nlohmann::json& v = args[keys[i]];
            if (v.is_number()) {
                bounds[i] = v.get<double>();
            } else if (!v.is_string() || !ParseTimecode(v.get<std::string>(), bounds[i])) {
                promise->Reject(std::string(keys[i]) + " must be seconds or an HH:MM:SS timecode");
                return true;
            }
        }
        const int bitrate = args.contains("bitrate") ? args["bitrate"].get<int>() : 0;   // may throw: before any change
        // The run's overrides go back when the team render ends (AppMcp.cpp, like render_video's).
        if (!mcpTeamOptionsRestore_) mcpTeamOptionsRestore_ = std::make_unique<AppOptions>(options_);
        if (args.contains("renderer")) {
            const std::string r = args["renderer"];
            options_.offlineRenderer = r == "raster" ? 0 : r == "rt" ? 1 : r == "pt" ? 2 : 3;
        }
        if (args.contains("denoiser")) {
            const std::string d = args["denoiser"];
            options_.offlineDlss = d == "off" ? 0 : d == "dlaa" ? 1 : 2;
        }
        if (args.contains("quality")) options_.offlineQuality = args["quality"].get<int>();
        if (args.contains("fps")) options_.offlineFps = args["fps"].get<int>();
        if (args.contains("bitrate")) options_.offlineBitrate = bitrate;
        LOG_INFO("team render: started over MCP");
        // accept_notice covers what this render sends; the send step (after the bake) reads and clears it.
        teamAutoConfirm_ = true;
        TeamStartRender(bounds[0], std::max(bounds[1], 0.0));
        const TeamRenderStatus& st = TeamRenderState();
        if (st.phase == TeamRenderPhase::Failed) {
            promise->Reject("Team render failed to start: " + st.error);
            return true;
        }
        promise->Resolve({{"status", "started"}, {"phase", PhaseName(st.phase)},
                          {"hint", "poll team_status; render.output is the merged MP4 when phase is done"}});
        return true;
    }

    if (tool == "team_cancel") {
        if (!Running(TeamRenderState().phase)) {
            promise->Resolve({{"status", "not_running"}});
            return true;
        }
        TeamCancelRender();
        promise->Resolve({{"status", "cancelling"}});
        return true;
    }

    promise->Reject("Unknown team tool: " + tool);
    return true;
}

void App::McpTeamRestoreOptions() {
    if (!mcpTeamOptionsRestore_ || Running(TeamRenderState().phase)) return;
    const AppOptions& o = *mcpTeamOptionsRestore_;
    options_.offlineRenderer = o.offlineRenderer;
    options_.offlineDlss = o.offlineDlss;
    options_.offlineQuality = o.offlineQuality;
    options_.offlineFps = o.offlineFps;
    options_.offlineBitrate = o.offlineBitrate;
    mcpTeamOptionsRestore_.reset();
}

} // namespace mmdx
