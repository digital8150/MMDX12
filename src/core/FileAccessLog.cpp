#include "core/FileAccessLog.h"
#include <algorithm>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>

namespace mmdx {

namespace {
struct Entry {
    std::filesystem::path path;
    uint64_t seq = 0;
};
struct State {
    std::mutex mutex;
    uint64_t seq = 0;
    std::unordered_map<std::wstring, Entry> entries;   // key: lower-cased normalized path
};
State& S() {
    static State s;
    return s;
}
thread_local int tQuiet = 0;
} // namespace

FileAccessLog::Quiet::Quiet() {
    ++tQuiet;
}

FileAccessLog::Quiet::~Quiet() {
    --tQuiet;
}

void FileAccessLog::Record(const std::filesystem::path& p) {
    if (p.empty() || tQuiet > 0) return;
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(p, ec);
    if (ec) abs = p;
    abs = abs.lexically_normal();
    std::wstring key = abs.wstring();
    for (wchar_t& c : key) c = (wchar_t)std::towlower(c);
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    Entry& e = s.entries[key];
    if (e.path.empty()) e.path = abs;
    e.seq = ++s.seq;
}

uint64_t FileAccessLog::Mark() {
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.seq;
}

std::vector<std::filesystem::path> FileAccessLog::Since(uint64_t mark) {
    std::vector<std::filesystem::path> out;
    {
        State& s = S();
        std::lock_guard<std::mutex> lock(s.mutex);
        for (const auto& [key, e] : s.entries)
            if (e.seq > mark) out.push_back(e.path);
    }
    std::sort(out.begin(), out.end());
    return out;
}

void FileAccessLog::Clear() {
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.entries.clear();
}

} // namespace mmdx
