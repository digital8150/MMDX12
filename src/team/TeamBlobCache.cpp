#include "team/TeamBlobCache.h"
#include <thread>
#include "core/NetUtil.h"
#include "core/TextUtil.h"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <json.hpp>
#include <vector>

namespace mmdx::team {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

fs::path TeamCacheRoot() { return ExecutableDir() / L"cache" / L"team"; }

int64_t NowSeconds() {
    return (int64_t)std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool IsSha(const std::string& s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

json LoadJson(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return json::object();
    try {
        json j;
        in >> j;
        return j.is_object() ? j : json::object();
    } catch (...) {
        return json::object();
    }
}

// Writes through a temp file + rename, so a crash never leaves a half-written index.
bool SaveJson(const fs::path& p, const json& j) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << j.dump();
        if (!out) return false;
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------
// TeamBlobCache
// ---------------------------------------------------------------------------------------------------------------

TeamBlobCache::TeamBlobCache(fs::path root)
    : root_(root.empty() ? TeamCacheRoot() / L"blobs" : std::move(root)), index_(root_.parent_path() / L"blobs.json") {
    const json j = LoadJson(index_);
    for (const auto& [sha, t] : j.items())
        if (IsSha(sha) && t.is_number_integer()) touched_[sha] = t.get<int64_t>();
}

TeamBlobCache::~TeamBlobCache() { Flush(); }

fs::path TeamBlobCache::PathOf(const std::string& sha) const {
    if (!IsSha(sha)) return {};
    return root_ / Utf8ToPath(sha.substr(0, 2)) / Utf8ToPath(sha);
}

bool TeamBlobCache::Has(const std::string& sha) const {
    const fs::path p = PathOf(sha);
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec);
}

void TeamBlobCache::Touch(const std::string& sha) {
    if (!IsSha(sha)) return;
    std::lock_guard lock(mutex_);
    touched_[sha] = NowSeconds();
    dirty_ = true;
}

bool TeamBlobCache::InsertFile(const fs::path& src, const std::string& sha, bool move, bool verified) {
    const fs::path dst = PathOf(sha);
    if (dst.empty()) return false;
    if (!verified && net::Sha256OfFile(src, nullptr) != sha) return false;
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    if (ec) return false;
    if (Has(sha)) {   // already cached (content addressed: same bytes)
        if (move) fs::remove(src, ec);
        Touch(sha);
        return true;
    }
    fs::path tmp = dst;
    tmp += L".tmp";
    fs::remove(tmp, ec);
    ec.clear();
    bool placed = false;
    if (move) {
        fs::rename(src, tmp, ec);
        placed = !ec;
        ec.clear();
    }
    if (!placed) {
        fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
        if (ec) return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {   // lost a race with another insert of the same blob
        fs::remove(tmp, ec);
        if (!Has(sha)) return false;
    }
    Touch(sha);
    return true;
}

bool TeamBlobCache::Fetch(TeamApi& api, const std::string& sha, uint64_t size, std::atomic<uint64_t>* bytesDone,
                          std::atomic<bool>* cancel, std::string& error) {
    const fs::path dst = PathOf(sha);
    if (dst.empty()) {
        error = "invalid_blob_hash";
        return false;
    }
    std::error_code ec;
    if (Has(sha)) {
        if (fs::file_size(dst, ec) == size && !ec) {
            Touch(sha);
            if (bytesDone) bytesDone->fetch_add(size);
            return true;
        }
        fs::remove(dst, ec);   // truncated or foreign file: fetch it again
    }
    fs::create_directories(dst.parent_path(), ec);
    fs::path tmp = dst;
    tmp += L".download";
    // A dropped connection (proxies, Wi-Fi) is retried with backoff; a server verdict (404, 403) is not.
    for (int attempt = 0;; ++attempt) {
        fs::remove(tmp, ec);
        const uint64_t before = bytesDone ? bytesDone->load() : 0;
        error.clear();
        if (api.GetBlob(sha, tmp, bytesDone, cancel, error)) break;
        fs::remove(tmp, ec);
        if (bytesDone) bytesDone->store(before);
        if ((cancel && cancel->load()) || attempt >= 4 || error.rfind("network", 0) != 0) return false;
        for (int i = 0; i < 10 * (1 << attempt) && !(cancel && cancel->load()); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const uint64_t got = fs::file_size(tmp, ec);
    if (ec || got != size || net::Sha256OfFile(tmp, nullptr) != sha) {
        fs::remove(tmp, ec);
        error = "blob_verification_failed";
        return false;
    }
    if (!InsertFile(tmp, sha, true, true)) {
        fs::remove(tmp, ec);
        error = "blob_cache_insert_failed";
        return false;
    }
    return true;
}

void TeamBlobCache::Sweep(int maxAgeDays, uint64_t maxBytes) {
    struct Item {
        fs::path path;
        std::string sha;
        uint64_t size = 0;
        int64_t used = 0;
    };
    std::vector<Item> items;
    uint64_t total = 0;
    {
        std::lock_guard lock(mutex_);
        std::error_code ec;
        for (fs::recursive_directory_iterator it(root_, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const std::string name = PathToUtf8(it->path().filename());
            const uint64_t size = it->file_size(ec);
            if (ec) {
                ec.clear();
                continue;
            }
            if (!IsSha(name)) {   // leftovers of an interrupted download / insert
                fs::remove(it->path(), ec);
                ec.clear();
                continue;
            }
            const auto t = touched_.find(name);
            items.push_back({it->path(), name, size, t == touched_.end() ? 0 : t->second});
            total += size;
        }
        std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.used < b.used; });
        const int64_t cutoff = NowSeconds() - (int64_t)maxAgeDays * 86400;
        std::unordered_map<std::string, int64_t> kept;
        for (const Item& item : items) {
            if (item.used < cutoff || total > maxBytes) {
                fs::remove(item.path, ec);
                ec.clear();
                total -= item.size;
            } else {
                kept[item.sha] = item.used;
            }
        }
        touched_ = std::move(kept);
        dirty_ = true;
    }
    Flush();
}

void TeamBlobCache::Flush() {
    std::lock_guard lock(mutex_);
    if (!dirty_) return;
    json j = json::object();
    for (const auto& [sha, t] : touched_) j[sha] = t;
    if (SaveJson(index_, j)) dirty_ = false;
}

// ---------------------------------------------------------------------------------------------------------------
// TeamHashCache
// ---------------------------------------------------------------------------------------------------------------

TeamHashCache::TeamHashCache(fs::path file) : file_(file.empty() ? TeamCacheRoot() / L"hashes.json" : std::move(file)) {
    const json j = LoadJson(file_);
    for (const auto& [key, v] : j.items()) {
        if (!v.is_object()) continue;
        Entry e;
        e.size = v.value("size", uint64_t(0));
        e.mtime = v.value("mtime", int64_t(0));
        e.sha = v.value("sha", std::string());
        if (IsSha(e.sha)) entries_[key] = std::move(e);
    }
}

TeamHashCache::~TeamHashCache() { Flush(); }

bool TeamHashCache::Get(const fs::path& p, uint64_t size, int64_t mtime, std::string& sha) const {
    const std::string key = PathToUtf8(p.lexically_normal());
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end() || it->second.size != size || it->second.mtime != mtime) return false;
    sha = it->second.sha;
    return true;
}

void TeamHashCache::Put(const fs::path& p, uint64_t size, int64_t mtime, const std::string& sha) {
    std::lock_guard lock(mutex_);
    entries_[PathToUtf8(p.lexically_normal())] = {size, mtime, sha};
    dirty_ = true;
}

std::string TeamHashCache::HashOf(const fs::path& p) {
    std::error_code ec;
    const uint64_t size = fs::file_size(p, ec);
    if (ec) return {};
    const int64_t mtime = (int64_t)fs::last_write_time(p, ec).time_since_epoch().count();
    if (ec) return {};
    std::string sha;
    if (Get(p, size, mtime, sha)) return sha;
    sha = net::Sha256OfFile(p, nullptr);
    if (!sha.empty()) Put(p, size, mtime, sha);
    return sha;
}

void TeamHashCache::Flush() {
    std::lock_guard lock(mutex_);
    if (!dirty_) return;
    json j = json::object();
    for (const auto& [key, e] : entries_) j[key] = {{"size", e.size}, {"mtime", e.mtime}, {"sha", e.sha}};
    if (SaveJson(file_, j)) dirty_ = false;
}

} // namespace mmdx::team
