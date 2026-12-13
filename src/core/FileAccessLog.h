#pragma once
// Process-wide record of the scene content files the app opened (models, textures, motions, stages, MME,
// packs, projects ...). Team Render collects a scene's files from it (docs/dev/team-render.md); a segment
// child checks that every file it opened came from the job. Loaders call Record at their open sites
// (also on in-memory cache hits). Thread-safe and cheap: no filesystem access beyond making the path absolute.
#include <cstdint>
#include <filesystem>
#include <vector>

namespace mmdx {

class FileAccessLog {
public:
    // While one is alive on a thread, that thread's reads are not recorded: library scans and thumbnails read
    // assets that belong to no scene.
    struct Quiet {
        Quiet();
        ~Quiet();
        Quiet(const Quiet&) = delete;
        Quiet& operator=(const Quiet&) = delete;
    };
    // Absolute, lexically normalized; deduplicated case-insensitively; remembers the sequence of the last access.
    static void Record(const std::filesystem::path& p);
    // The current sequence number: Since(Mark()) later returns only files accessed after this call.
    static uint64_t Mark();
    // Every path whose last access came after `mark`, sorted.
    static std::vector<std::filesystem::path> Since(uint64_t mark);
    static void Clear();
};

} // namespace mmdx
