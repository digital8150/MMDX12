#include "team/TeamManifest.h"
#include "core/NetUtil.h"
#include "core/TextUtil.h"
#include "team/TeamBlobCache.h"
#include <algorithm>
#include <cwctype>
#include <map>
#include <set>
#include <unordered_set>

namespace mmdx::team {

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string ToJson(const TeamManifest& m) {
    json j = {{"format", m.format},       {"appVersion", m.appVersion}, {"kind", m.kind},
              {"settings", m.settings},   {"scene", m.scene},           {"video", m.video},
              {"startSeconds", m.startSeconds}, {"fps", m.fps},         {"frameCount", m.frameCount}};
    json files = json::array();
    for (const ManifestFile& f : m.files) files.push_back({{"path", f.path}, {"sha", f.sha}, {"size", f.size}});
    j["files"] = std::move(files);
    json physics = json::array();
    for (const PhysicsChunk& p : m.physics) physics.push_back({{"start", p.start}, {"end", p.end}, {"sha", p.sha}});
    j["physics"] = std::move(physics);
    j["wholeDirs"] = m.wholeDirs;
    j["absent"] = m.absent;
    j["packs"] = m.packs;
    j["components"] = m.components;
    j["resolved"] = m.resolved;
    return j.dump();
}

bool FromJson(std::string_view text, TeamManifest& out, std::string& error) {
    try {
        const json j = json::parse(text);
        TeamManifest m;
        m.format = j.at("format").get<int>();
        if (m.format != 1) {
            error = "unsupported manifest format";
            return false;
        }
        m.appVersion = j.at("appVersion").get<std::string>();
        m.kind = j.at("kind").get<std::string>();
        m.settings = j.at("settings").get<std::string>();
        m.scene = j.at("scene");
        m.video = j.at("video");
        m.startSeconds = j.at("startSeconds").get<double>();
        m.fps = j.at("fps").get<int>();
        m.frameCount = j.at("frameCount").get<int>();
        for (const json& f : j.at("files"))
            m.files.push_back({f.at("path").get<std::string>(), f.at("sha").get<std::string>(),
                               f.at("size").get<uint64_t>()});
        for (const json& p : j.at("physics"))
            m.physics.push_back({p.at("start").get<int>(), p.at("end").get<int>(), p.at("sha").get<std::string>()});
        if (j.contains("wholeDirs")) m.wholeDirs = j.at("wholeDirs").get<std::vector<std::string>>();
        if (j.contains("absent")) m.absent = j.at("absent").get<std::vector<std::string>>();
        if (j.contains("packs") && j["packs"].is_object()) m.packs = j["packs"];
        if (j.contains("components") && j["components"].is_object()) m.components = j["components"];
        if (j.contains("resolved") && j["resolved"].is_object()) m.resolved = j["resolved"];
        if (m.fps <= 0 || m.frameCount <= 0) {
            error = "invalid manifest frame range";
            return false;
        }
        out = std::move(m);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

namespace {

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

// `p` relative to `root` when it lies inside it (case-insensitive, as Windows paths are); false otherwise.
bool RelativeInside(const fs::path& p, const fs::path& root, fs::path& rel) {
    if (root.empty()) return false;
    const fs::path np = p.lexically_normal(), nr = root.lexically_normal();
    auto pi = np.begin();
    for (auto ri = nr.begin(); ri != nr.end(); ++ri) {
        if (ri->empty()) continue;   // trailing separator
        if (pi == np.end() || Lower(pi->wstring()) != Lower(ri->wstring())) return false;
        ++pi;
    }
    rel.clear();
    for (; pi != np.end(); ++pi) rel /= *pi;
    return !rel.empty();
}

std::string Generic(const fs::path& p) { return PathToUtf8(p.generic_wstring()); }

bool IsSha(const std::string& s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool SafeJobPath(const std::string& s) {
    if (s.empty() || s.find('\\') != std::string::npos || s.find(':') != std::string::npos || s.front() == '/')
        return false;
    const fs::path p = Utf8ToPath(s);
    for (const fs::path& part : p)
        if (part == L".." || part == L".") return false;
    return true;
}

} // namespace

std::string JobPathFor(const fs::path& abs, const fs::path& libraryRoot, const fs::path& contentRoot) {
    fs::path rel;
    // The library wins when it sits inside the content root (<exe>/library).
    if (RelativeInside(abs, libraryRoot, rel)) return "library/" + Generic(rel);
    if (RelativeInside(abs, contentRoot, rel)) return "content/" + Generic(rel);
    const fs::path n = abs.lexically_normal();
    if (!n.has_root_name() || !n.has_relative_path()) return {};
    // "C:" -> "C", "\\server\share" -> "server"; the rest of the tree is kept as is.
    std::wstring drive = n.root_name().wstring();
    drive.erase(std::remove_if(drive.begin(), drive.end(), [](wchar_t c) { return c == L':' || c == L'\\' || c == L'/'; }),
                drive.end());
    if (drive.empty()) return {};
    return "ext/" + PathToUtf8(drive) + "/" + Generic(n.relative_path());
}

namespace {
// The app's own files come with the app (the same build on every worker: team/TeamBuildId.h).
bool IsAppFile(const fs::path& abs, const fs::path& libraryRoot, const fs::path& appDir) {
    fs::path rel;
    if (RelativeInside(abs, libraryRoot, rel) || !RelativeInside(abs, appDir, rel) || rel.empty()) return false;
    const std::wstring first = Lower(rel.begin()->wstring());
    const std::wstring ext = Lower(abs.extension().wstring());
    const std::wstring name = Lower(abs.filename().wstring());
    if (first == L"shaders" || first == L"assets" || first == L"cache" || first == L"fonts" || first == L"recovery") return true;
    return ext == L".exe" || ext == L".dll" || ext == L".pdb" || ext == L".log" || name == L"mmdx12.ini";
}
} // namespace

std::vector<std::string> AbsentJobPaths(const std::vector<fs::path>& accessed, const fs::path& libraryRoot,
                                        const fs::path& contentRoot, const fs::path& appDir) {
    std::set<std::string> out;
    for (const fs::path& p : accessed) {
        std::error_code ec;
        const fs::path abs = fs::absolute(p, ec).lexically_normal();
        if (ec) continue;
        const bool exists = fs::exists(abs, ec);
        if (exists || ec || IsAppFile(abs, libraryRoot, appDir)) continue;   // unknown is not absent
        const std::string job = JobPathFor(abs, libraryRoot, contentRoot);
        if (!job.empty()) out.insert(ToLowerAscii(job));
    }
    return {out.begin(), out.end()};
}

bool AddFolderFiles(const fs::path& dir, std::vector<fs::path>& out, std::string& error) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const bool file = it->is_regular_file(ec);
        if (ec) break;
        if (file) out.push_back(it->path());
    }
    if (ec) error = "cannot read folder " + PathToUtf8(dir) + " (" + std::to_string(ec.value()) + ")";
    return !ec;
}

std::vector<FileEntry> CollectFiles(const std::vector<fs::path>& accessed, const std::vector<fs::path>& extra,
                                    const fs::path& libraryRoot, const fs::path& contentRoot, const fs::path& appDir) {
    std::vector<FileEntry> out;
    std::unordered_set<std::wstring> seen;
    const auto add = [&](const fs::path& p) {
        std::error_code ec;
        const fs::path abs = fs::absolute(p, ec).lexically_normal();
        if (ec || !fs::is_regular_file(abs, ec)) return;
        if (!seen.insert(Lower(abs.wstring())).second) return;
        if (IsAppFile(abs, libraryRoot, appDir)) return;
        const std::string job = JobPathFor(abs, libraryRoot, contentRoot);
        if (job.empty()) return;
        out.push_back({abs, job, {}, 0});
    };
    for (const fs::path& p : accessed) add(p);
    for (const fs::path& p : extra) add(p);
    std::sort(out.begin(), out.end(), [](const FileEntry& a, const FileEntry& b) { return a.jobPath < b.jobPath; });
    return out;
}

bool HashFiles(std::vector<FileEntry>& files, TeamHashCache& cache, std::atomic<uint64_t>* bytesDone,
               std::atomic<bool>* cancel, std::string& error) {
    for (FileEntry& f : files) {
        if (cancel && cancel->load()) {
            error = "cancelled";
            return false;
        }
        std::error_code ec;
        f.size = fs::file_size(f.abs, ec);
        if (ec) {
            error = "cannot read " + PathToUtf8(f.abs);
            return false;
        }
        f.sha = cache.HashOf(f.abs);
        if (f.sha.empty()) {
            error = "cannot read " + PathToUtf8(f.abs);
            return false;
        }
        if (bytesDone) bytesDone->fetch_add(f.size);
    }
    cache.Flush();
    return true;
}

bool MissingBlobs(TeamApi& api, const std::string& teamId, const std::vector<FileEntry>& files,
                  std::vector<const FileEntry*>& need, std::string& error) {
    // one upload per distinct blob (the same bytes can sit at several paths)
    need.clear();
    std::vector<const FileEntry*> unique;
    std::set<std::string> shas;
    for (const FileEntry& f : files)
        if (shas.insert(f.sha).second) unique.push_back(&f);
    constexpr size_t kBatch = 5000;
    for (size_t pos = 0; pos < unique.size(); pos += kBatch) {
        const size_t end = std::min(unique.size(), pos + kBatch);
        std::vector<std::string> hashes, missing;
        for (size_t i = pos; i < end; ++i) hashes.push_back(unique[i]->sha);
        if (!api.Missing(teamId, hashes, missing, error)) return false;
        const std::set<std::string> m(missing.begin(), missing.end());
        for (size_t i = pos; i < end; ++i)
            if (m.count(unique[i]->sha)) need.push_back(unique[i]);
    }
    return true;
}

bool UploadMissing(TeamApi& api, const std::string& teamId, const std::vector<FileEntry>& files,
                   std::atomic<uint64_t>* bytesDone, std::atomic<uint64_t>* bytesTotal, std::atomic<bool>* cancel,
                   std::string& error, std::atomic<int>* filesDone, std::atomic<int>* filesTotal) {
    std::vector<const FileEntry*> need;
    if (!MissingBlobs(api, teamId, files, need, error)) return false;
    uint64_t total = 0;
    for (const FileEntry* f : need) total += f->size;
    // The counter carried the hashing pass until now: the upload counts from 0 against what is actually sent.
    if (bytesDone) bytesDone->store(0);
    if (bytesTotal) bytesTotal->store(total);
    if (filesDone) filesDone->store(0);
    if (filesTotal) filesTotal->store((int)need.size());
    for (const FileEntry* f : need) {
        if (cancel && cancel->load()) {
            error = "cancelled";
            return false;
        }
        if (!api.PutBlob(teamId, f->sha, f->abs, bytesDone, cancel, error)) {
            error += " (" + f->jobPath + ")";
            return false;
        }
        if (filesDone) filesDone->fetch_add(1);
    }
    return true;
}

bool Materialize(const TeamManifest& m, TeamBlobCache& cache, const fs::path& jobRoot, std::string& error) {
    std::vector<std::string> missing;
    std::map<std::string, std::string> placed;   // job path (case-insensitive) -> sha
    for (const ManifestFile& f : m.files) {
        if (!SafeJobPath(f.path) || !IsSha(f.sha)) {
            error = "unsafe manifest entry: " + f.path;
            return false;
        }
        const auto [it, added] = placed.emplace(ToLowerAscii(f.path), f.sha);
        if (!added && it->second != f.sha) {
            error = "two files at one job path: " + f.path;
            return false;
        }
        const fs::path src = cache.PathOf(f.sha);
        std::error_code ec;
        if (!fs::is_regular_file(src, ec)) {
            missing.push_back(f.path);
            continue;
        }
        const fs::path dst = jobRoot / Utf8ToPath(f.path);
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
            error = "cannot create " + PathToUtf8(dst.parent_path());
            return false;
        }
        fs::remove(dst, ec);
        ec.clear();
        fs::create_hard_link(src, dst, ec);
        if (ec) {
            ec.clear();
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        }
        if (ec) {
            error = "cannot place " + f.path;
            return false;
        }
        cache.Touch(f.sha);
    }
    cache.Flush();
    if (!missing.empty()) {
        error = "missing blobs for " + std::to_string(missing.size()) + " file(s), first: " + missing.front();
        return false;
    }
    return true;
}

int SegmentPreroll(const std::string& renderer, bool rtgi) {
    if (renderer == "pt" || (renderer == "rt" && rtgi)) return 32;
    if (renderer == "gi") return 0;
    return 8;
}

std::vector<SegmentPlan> PlanSegments(int frameCount, int workerCount, int fps, const std::string& renderer, bool rtgi) {
    std::vector<SegmentPlan> out;
    if (frameCount <= 0 || workerCount <= 0 || fps <= 0) return out;
    const int minLen = 5 * fps;
    int count = std::min(3 * workerCount, std::max(1, frameCount / minLen));
    count = std::clamp(count, 1, frameCount);
    const int base = frameCount / count, rem = frameCount % count, pre = SegmentPreroll(renderer, rtgi);
    int start = 0;
    for (int i = 0; i < count; ++i) {
        const int len = base + (i < rem ? 1 : 0);
        out.push_back({i, start, start + len, i == 0 ? 0 : std::min(start, pre)});
        start += len;
    }
    return out;
}

} // namespace mmdx::team
