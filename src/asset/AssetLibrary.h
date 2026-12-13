#pragma once
// Scans a user library folder and classifies what it finds into characters, stages and
// songs (dance motion sets).
//
// Precedence, strongest first:
//   1. App overrides (LibraryOverrides: "use this file as a stage", "hide").
//   2. `mmdx.json` sidecars: a folder declares what it is and, optionally, which files to use.
//   3. Folder names: any folder called characters/models/..., stages/..., songs/motions/...
//      (several languages, see AssetLibrary.cpp) sets the type of the models below it.
//   4. Content: humanoid skeletons are characters, static scenes are stages, VMD sets are
//      songs (several songs in one folder are told apart by length and file names).
// So a tidy library needs no configuration, and a messy one still mostly works.
#include <atomic>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace mmdx {

struct CharacterAsset {
    std::string id;               // stable key: library-relative path of the model file, '/' separated, UTF-8
    std::string displayName;      // model name, or file stem if the name is empty
    std::string folderName;       // name of the directory containing the model (UTF-8)
    std::string format;           // "PMX", "glTF", "VRM", "FBX", "OBJ"
    std::filesystem::path modelPath;
    uint32_t vertexCount = 0, boneCount = 0, materialCount = 0;
};

struct StageAsset {
    std::string id;               // library-relative path of the directory (PMX parts / an MMDX stage) or of the model file
    std::string displayName;
    std::string format;           // "PMX", "glTF", ..., or "MMDX" for a stage folder with a valid stage.json
    std::vector<std::filesystem::path> parts;  // model files drawn together, sorted
    uint32_t vertexCount = 0;     // sum over parts
    // MMDX stage (docs/stage_format.md): a folder whose stage.json parses as one ("format": "mmdx-stage"). The rest
    // of the format is read by asset/StageManifest.h; the scan only needs to know the folder is ONE stage. Empty for
    // a classic stage.
    std::filesystem::path manifestPath;
};

struct SongPart {
    std::string label;                             // short display label derived from file name(s)
    std::filesystem::path danceVmd;                 // dance motion
    std::vector<std::filesystem::path> extraVmds;   // facial/morph layer VMDs belonging to this part
};

struct SongAsset {
    std::string id;               // library-relative path of the directory ("#<dance file>" appended when a folder holds several songs)
    std::string displayName;      // directory name (if dir is named "src", the parent's name), or the dance file's name
    std::filesystem::path danceVmd;                 // primary dance motion (bone keys > 0)
    std::vector<std::filesystem::path> extraVmds;   // facial/morph-only vmds of the same set
    std::filesystem::path cameraVmd;                // may be empty
    std::filesystem::path audioPath;                // may be empty (.wav/.mp3/.flac/.ogg)
    float durationSec = 0;        // dance maxFrame / 30 (or / 60 for a 60 fps motion)
    float motionFps = 30.0f;      // the motion's time base: 30, or 60 for 60 fps VMDs (VMD has no fps field)
    std::vector<SongPart> parts;  // performer parts, stage left to right (>= 1 for playable songs; one holds danceVmd)
    int centerPart = -1;          // the part that dances in the middle most of the song (-1: unknown / one part)
    std::vector<std::filesystem::path> cameraVmds;  // every camera of the song, the default (cameraVmd) first
    // M8a: MV package (docs/mme/mme_design.md §5b). All content-based; ids/paths empty when absent.
    std::string bundledStageId;                     // a stage found under the song folder (it stays in the stage list too)
    std::filesystem::path stageVmd;                 // the stage's motion VMD (the best one; bone names match the bundled stage model)
    std::vector<std::filesystem::path> stageVmds;   // every stage-motion VMD of the song (stageVmd is the best of these)
    std::vector<std::filesystem::path> audioPaths;  // audio versions (lengths within 0.5 s), the default (audioPath) first
    // M8b: the song's videos (docs/mme/mme_design.md §5b). overlayVideo = a video whose duration is within +-3 %
    // of the song (or >= 90 % of it); backgroundVideo = the longest of the rest. Both may be empty.
    std::filesystem::path overlayVideo;
    std::filesystem::path backgroundVideo;
};

// M6b: one MME (MikuMikuEffect) effect entry point under the library's `effects/` folder. Only real entry points
// are listed: `.fx` files that are not `#include`d by another `.fx` of the same folder (so `src`-style helper files
// do not show up). `kind` is the M1 parser's classification (post / pre / object).
struct EffectAsset {
    std::string id;               // stable key: library-relative path of the .fx, '/' separated, UTF-8
    std::filesystem::path path;
    std::string displayName;      // the file stem
    std::string kind;             // "post" | "pre" | "object" (MmeEffectDesc::kind())
    std::filesystem::path readmeImage;   // a readme image next to the effect when present, else empty
};

struct LibraryScanResult {
    std::filesystem::path root;
    std::vector<CharacterAsset> characters;  // sorted by displayName
    std::vector<StageAsset> stages;          // sorted by displayName
    std::vector<SongAsset> songs;            // sorted by displayName
    std::vector<EffectAsset> effects;        // M6b: `effects/` .fx entry points, sorted by displayName
    std::vector<std::string> warnings;       // e.g. "skipped broken.pmx: <error>"
    std::vector<std::string> notes;          // classification decisions worth knowing (skipped props, guessed matches)
    double scanSeconds = 0;
};

struct ScanProgress {
    std::atomic<int> filesVisited{0};
    std::atomic<int> filesTotal{0};   // 0 until the directory walk finishes
    std::atomic<bool> cancel{false};  // set by the owner to stop early (app exit): the result is then incomplete
};

// Per-file decisions made in the app, keyed by library-relative path ('/' separated).
enum class AssetKind { Auto, Character, Stage, Hidden };
struct LibraryOverrides {
    std::map<std::string, AssetKind> byPath;
};

// Synchronous; call from a worker thread. `progress` and `overrides` may be null.
LibraryScanResult ScanLibrary(const std::filesystem::path& root, ScanProgress* progress = nullptr,
                              const LibraryOverrides* overrides = nullptr);

// MMDX stages installed next to the executable (`<exe>/stages/<folder>/stage.json`, docs/stage_ecosystem.md §1): every
// folder holding a valid stage.json is one stage, its id prefixed "stages:" so it never collides with a library id.
// A missing / empty root returns nothing. Synchronous (reads the manifests and checks their model files).
std::vector<StageAsset> ScanInstalledStages(const std::filesystem::path& root);
inline constexpr const char* kInstalledStageIdPrefix = "stages:";

// Copies the suggested folder layout (assets/library_template: characters/, stages/, songs/ with
// READMEs) into a missing or empty library folder (only README files count as empty).
// Returns true when it created something.
bool CreateLibrarySkeleton(const std::filesystem::path& root, const std::filesystem::path& templateDir);

// Persistent library scan result and probe cache (Requirements B.5, B.6, B.7)
// 9: StageAsset::manifestPath (MMDX stage folders); 8: SongAsset::stageVmds
inline constexpr uint32_t kLibraryScanResultVersion = 9;
inline constexpr uint32_t kProbeCacheVersion = 4;

bool SaveLibraryScanResult(const LibraryScanResult& result);
// Off: scans write none of the app's caches (library_result.json, probes.json, fx_probes.json). A Team Render segment
// child scans a job folder and must leave the user's library caches alone.
void SetLibraryCachesWritable(bool writable);
bool LoadLibraryScanResult(const std::filesystem::path& root, LibraryScanResult& out);
bool LibraryScanResultsEqual(const LibraryScanResult& a, const LibraryScanResult& b);

} // namespace mmdx
