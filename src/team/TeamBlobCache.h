#pragma once
// Team Render local caches (docs/dev/team-render.md, "Local layout"):
// - TeamBlobCache: content-addressed blobs under <exe>/cache/team/blobs/<sha[0:2]>/<sha>, kept 30 days after their
//   last use and size-capped (least recently used first). Every blob is verified when it enters the cache.
// - TeamHashCache: (path, size, mtime) -> SHA-256, so a coordinator does not rehash unchanged scene files.
// Both persist a small JSON index; changes are kept in memory and written by Flush() (and the destructor).
#include "team/TeamApi.h"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

namespace mmdx::team {

class TeamBlobCache {
public:
    // Empty root = <ExecutableDir()>/cache/team/blobs.
    explicit TeamBlobCache(std::filesystem::path root = {});
    ~TeamBlobCache();
    TeamBlobCache(const TeamBlobCache&) = delete;
    TeamBlobCache& operator=(const TeamBlobCache&) = delete;

    // Empty for a malformed hash (anything but 64 lower-case hex digits).
    std::filesystem::path PathOf(const std::string& sha) const;
    bool Has(const std::string& sha) const;
    // Adds `src` as blob `sha` (rehashed unless `verified`). `move` renames instead of copying when possible.
    bool InsertFile(const std::filesystem::path& src, const std::string& sha, bool move, bool verified = false);
    // Downloads a missing blob (a cached one of the right size is trusted: it was verified on insert).
    // `bytesDone` (may be null) grows while it downloads.
    bool Fetch(TeamApi& api, const std::string& sha, uint64_t size, std::atomic<uint64_t>* bytesDone,
               std::atomic<bool>* cancel, std::string& error);
    void Touch(const std::string& sha);
    // Drops blobs unused for `maxAgeDays`, then the least recently used ones until the cache fits `maxBytes`.
    void Sweep(int maxAgeDays = 30, uint64_t maxBytes = 64ULL << 30);
    void Flush();

private:
    std::filesystem::path root_, index_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, int64_t> touched_;   // sha -> last use (unix seconds)
    bool dirty_ = false;
};

class TeamHashCache {
public:
    // Empty file = <ExecutableDir()>/cache/team/hashes.json.
    explicit TeamHashCache(std::filesystem::path file = {});
    ~TeamHashCache();
    TeamHashCache(const TeamHashCache&) = delete;
    TeamHashCache& operator=(const TeamHashCache&) = delete;

    bool Get(const std::filesystem::path& p, uint64_t size, int64_t mtime, std::string& sha) const;
    void Put(const std::filesystem::path& p, uint64_t size, int64_t mtime, const std::string& sha);
    // The file's hash, from the cache when size and mtime still match (rehashed otherwise). Empty on failure.
    std::string HashOf(const std::filesystem::path& p);
    void Flush();

private:
    struct Entry {
        uint64_t size = 0;
        int64_t mtime = 0;
        std::string sha;
    };
    std::filesystem::path file_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
    bool dirty_ = false;
};

} // namespace mmdx::team
