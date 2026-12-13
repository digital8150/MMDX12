#pragma once
// Team Render session state shared by the coordinator / worker backend (TeamCoordinator.cpp, TeamWorker.cpp) and
// the UI (UiTeam.cpp). docs/dev/team-render.md has the protocol; this header is the contract between the two halves:
// the UI only reads these snapshots and calls the App::Team* entry points declared in App.h.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mmdx {

// The default team server. Users can point the app at their own (server/team-render) with the ini key teamServer=.
inline constexpr const char* kTeamDefaultServer = "https://mmdx.codingbot.kr/api/team/v1";
// Bumped when the data notice (what is sent, where, how long it is kept) changes: users accept it again.
inline constexpr int kTeamNoticeVersion = 1;

// Persisted in mmdx12.ini (AppSettings::team). Tokens are secrets: never logged, never sent in a settings snapshot.
struct TeamConfig {
    std::string server = kTeamDefaultServer;   // teamServer=
    int noticeAccepted = 0;                    // teamNotice= (kTeamNoticeVersion once accepted)
    // the team this PC created (coordinator)
    std::string teamId;                        // teamId=
    std::string ownerToken;                    // teamOwnerToken=
    std::string joinCode;                      // teamJoinCode= (shown to the user to invite workers)
    // the team this PC works for (worker)
    std::string workerTeamId;                  // teamWorkerTeam=
    std::string workerId;                      // teamWorkerId=
    std::string workerToken;                   // teamWorkerToken=
    std::string workerJoinCode;                // teamWorkerCode= (the code it joined with)
    bool renderHere = true;                    // teamRenderHere= coordinator also renders segments on this PC
};

// --- coordinator ----------------------------------------------------------------------------------------------
enum class TeamRenderPhase {
    Idle,
    Preparing,     // creating / checking the team, loading the scene (lobby)
    Baking,        // physics bake (progress = frames)
    Hashing,       // hashing scene files (progress = bytes)
    Confirming,    // waiting for the host to confirm what is sent (TeamRenderStatus::send), App::TeamConfirmSend
    Verifying,     // one frame rendered from the job alone in an isolated child, before uploading (preflight)
    Uploading,     // uploading files the server lacks (bytesDone / bytesTotal)
    Rendering,     // segments out on workers (segments[])
    Merging,       // final encode with audio
    Done,          // output written
    Failed,        // error says why (Korean, user-facing)
    Cancelled,
};

struct TeamSegmentStatus {
    int index = 0, start = 0, end = 0;
    std::string state;        // "pending" | "leased" | "downloading" | "done" | "failed"
    std::string workerName;   // empty while pending
    float progress = 0.0f;    // 0..1
};

struct TeamWorkerInfo {
    std::string name, gpu;
    bool online = false;
    bool busy = false;
    bool compatible = true;   // same app version and the job's capabilities
};

struct TeamRenderStatus {
    TeamRenderPhase phase = TeamRenderPhase::Idle;
    float progress = 0.0f;              // 0..1 within the phase
    uint64_t bytesDone = 0, bytesTotal = 0;
    int filesDone = 0, filesTotal = 0;   // Hashing / Uploading: files hashed / blobs sent
    // Confirming: what this render sends to the team server, and what the server already holds
    struct Send { int files = 0, skipFiles = 0; uint64_t bytes = 0, skipBytes = 0; } send;
    // Confirming: the same, by item (a character, the stage, a pack, a motion, the song, the physics recording ...).
    // kind: character | prop | effect | stage | pack | motion | camera | audio | project | settings | physics | other.
    struct SendItem {
        std::string kind, name;
        int files = 0;
        uint64_t bytes = 0, sendBytes = 0;   // all of the item / the part the server does not hold yet
    };
    std::vector<SendItem> items;
    std::vector<TeamSegmentStatus> segments;
    std::vector<TeamWorkerInfo> workers;   // the team's workers (refreshed every few seconds while active)
    double elapsedSeconds = 0.0;
    std::string error;
    std::filesystem::path output;       // the final MP4 (Done)
};

// --- worker ---------------------------------------------------------------------------------------------------
enum class TeamWorkerPhase {
    Off,
    Joining,
    Waiting,       // joined, polling for a segment
    Downloading,   // fetching the job's files (bytesDone / bytesTotal)
    Rendering,     // child process rendering (progress)
    Uploading,     // sending the finished segment
    Error,         // error says why; retried automatically unless the join itself failed
};

struct TeamWorkerStatus {
    TeamWorkerPhase phase = TeamWorkerPhase::Off;
    float progress = 0.0f;
    uint64_t bytesDone = 0, bytesTotal = 0;
    int segmentsDone = 0;                 // this session
    std::string error;
    bool joinFailed = false;              // Error because this join was refused (nothing retries it)
    // the segment in hand (Downloading .. Uploading), for the worker's render screen (DrawTeamWorkerOverlay)
    int segmentIndex = -1, segmentStart = 0, segmentEnd = 0;
    int encoded = 0, total = 0, preroll = 0, rendered = 0;   // the child's progress.json
    double childSeconds = 0.0, avgFrameSeconds = 0.0;
    int renderer = -1;                    // VideoRenderer of the job (-1: not known yet)
    int previewFrame = -1;                // the frame of jobDir/preview.png (-1: none yet)
    uint32_t videoWidth = 0, videoHeight = 0;
    std::filesystem::path jobDir;
};

} // namespace mmdx
