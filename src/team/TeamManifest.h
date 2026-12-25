#pragma once
// Team Render job manifest and the coordinator / worker file steps around it (docs/dev/team-render.md:
// "Job manifest", job-relative roots, "Local layout").
#include "team/TeamApi.h"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace mmdx::team {

class TeamBlobCache;
class TeamHashCache;

struct ManifestFile {
    std::string path;   // job-relative, forward slashes ("library/model/a.pmx")
    std::string sha;
    uint64_t size = 0;
};

struct PhysicsChunk {
    int start = 0, end = 0;   // job frames [start, end)
    std::string sha;
};

struct TeamManifest {
    int format = 1;
    std::string appVersion;
    std::string kind;          // "lobby" | "studio"
    std::vector<ManifestFile> files;
    std::string settings;      // sha of the mmdx12.ini snapshot
    nlohmann::json scene = nlohmann::json::object();
    nlohmann::json video = nlohmann::json::object();
    double startSeconds = 0.0;
    int fps = 30;
    int frameCount = 0;
    std::vector<PhysicsChunk> physics;
    // Render-input checks (docs/dev/team-render.md "Render inputs"); all optional in the JSON.
    std::vector<std::string> wholeDirs;   // job dirs sent complete (packs, texture folders): an absent file there is absent
    std::vector<std::string> absent;      // job paths the coordinator's scene probed that did not exist on it
    nlohmann::json packs = nlohmann::json::object();       // pack id -> status name, every pack the registry lists
    nlohmann::json components = nlohmann::json::object(); // runtime DLL name -> sha256 (upscalers the job uses)
    nlohmann::json resolved = nlohmann::json::object();   // lobby: the assets the library resolved (job paths)
};

std::string ToJson(const TeamManifest& m);
bool FromJson(std::string_view text, TeamManifest& out, std::string& error);

// A scene file on the coordinator and where it lives in the job.
struct FileEntry {
    std::filesystem::path abs;
    std::string jobPath;   // forward slashes
    std::string sha;
    uint64_t size = 0;
};

// Where an absolute path goes in a job: "library/<rel>" under the library root, else "content/<rel>" under the
// content root, else "ext/<drive>/<rest of the path>" (the folder tree is kept, so relative references between
// files - a model's ../tex/a.png - still resolve). Empty for a path that cannot be mapped.
std::string JobPathFor(const std::filesystem::path& abs, const std::filesystem::path& libraryRoot,
                       const std::filesystem::path& contentRoot);

// The job's files from the scene's recorded accesses (FileAccessLog) plus `extra` (the song, ...): existing
// regular files only, deduplicated, sorted by job path. App files are skipped: anything under appDir's shaders/,
// assets/ and cache/, binaries and logs of the app folder, mmdx12.ini.
std::vector<FileEntry> CollectFiles(const std::vector<std::filesystem::path>& accessed,
                                    const std::vector<std::filesystem::path>& extra,
                                    const std::filesystem::path& libraryRoot, const std::filesystem::path& contentRoot,
                                    const std::filesystem::path& appDir);

// The job paths (lower case, sorted) of `accessed` paths that do not exist: what the coordinator's scene probed and
// did not find (a missing texture), so a worker that finds the same paths absent knows it is not missing a file.
std::vector<std::string> AbsentJobPaths(const std::vector<std::filesystem::path>& accessed,
                                        const std::filesystem::path& libraryRoot,
                                        const std::filesystem::path& contentRoot, const std::filesystem::path& appDir);

// Appends every regular file under `dir` (recursive).
bool AddFolderFiles(const std::filesystem::path& dir, std::vector<std::filesystem::path>& out, std::string& error);

// Fills sha and size (hash cache first). `bytesDone` grows as files are hashed. False on cancel / unreadable file.
bool HashFiles(std::vector<FileEntry>& files, TeamHashCache& cache, std::atomic<uint64_t>* bytesDone,
               std::atomic<bool>* cancel, std::string& error);

// Asks which blobs the team lacks (batches of 5000) and uploads only those. `bytesTotal` is set to the bytes that
// need uploading, `bytesDone` grows while they go up.
// The distinct blobs of `files` the team server does not hold yet (one entry per sha).
bool MissingBlobs(TeamApi& api, const std::string& teamId, const std::vector<FileEntry>& files,
                  std::vector<const FileEntry*>& need, std::string& error);
// `bytesDone` restarts at 0 and `bytesTotal` becomes the bytes of the blobs the server lacks; `filesDone` /
// `filesTotal` (optional) count those blobs.
bool UploadMissing(TeamApi& api, const std::string& teamId, const std::vector<FileEntry>& files,
                   std::atomic<uint64_t>* bytesDone, std::atomic<uint64_t>* bytesTotal, std::atomic<bool>* cancel,
                   std::string& error, std::atomic<int>* filesDone = nullptr, std::atomic<int>* filesTotal = nullptr);

// Places every manifest file under `jobRoot` (hard link into the blob cache, copy when that fails). Rejects
// absolute / ".." job paths and malformed hashes (a hostile manifest cannot write outside jobRoot).
bool Materialize(const TeamManifest& m, TeamBlobCache& cache, const std::filesystem::path& jobRoot,
                 std::string& error);

struct SegmentPlan {
    int index = 0, start = 0, end = 0, preroll = 0;
};
// Contiguous, non-overlapping segments covering [0, frameCount): about 3 per worker, each at least 5 s (unless the
// job is shorter); preroll per renderer ("raster" / "rt" 8, "pt" 32, "gi" 0), 0 for the first segment.
std::vector<SegmentPlan> PlanSegments(int frameCount, int workerCount, int fps, const std::string& renderer, bool rtgi = false);
int SegmentPreroll(const std::string& renderer, bool rtgi = false);

} // namespace mmdx::team
