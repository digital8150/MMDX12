// Team Render client tests (src/team). Self-checking: exits non-zero on the first broken invariant group.
//   team_test                         offline checks (manifest, file collection, segment plan, caches, materialize)
//   team_test --server <base url>     also a live run against a team server (e.g. http://127.0.0.1:4100/api/team/v1
//                                     with `node server.js` from server/team-render): team, join, upload, job,
//                                     claim, heartbeat, result upload, complete, job done, blob fetch.
//   team_test --repack <track.bin>    repacks a recorded physics track in the current format: sizes, exact round trip.
#include "anim/PhysicsTrack.h"
#include "core/NetUtil.h"
#include "core/TextUtil.h"
#include "team/TeamApi.h"
#include "team/TeamBlobCache.h"
#include "team/TeamManifest.h"
#include <DirectXMath.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <cstdio>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using namespace mmdx;
using namespace mmdx::team;

static int g_failures = 0;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                       \
            ++g_failures;                                                                                              \
        }                                                                                                              \
    } while (0)

static void WriteFile(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream o(p, std::ios::binary);
    o << s;
}
static std::string ReadFile(const fs::path& p) {
    std::ifstream i(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(i), {});
}

static void TestManifest() {
    TeamManifest m;
    m.appVersion = "3.5.0";
    m.kind = "studio";
    m.files.push_back({"library/model/a b/a.pmx", std::string(64, 'a'), 42});
    m.settings = std::string(64, 'c');
    m.scene = {{"project", "ext/D/p.mmdxproj"}};
    m.video = {{"width", 1280}, {"intermediateMbps", 120}};
    m.startSeconds = 1.5;
    m.fps = 60;
    m.frameCount = 600;
    m.physics.push_back({0, 300, std::string(64, 'b')});
    TeamManifest r;
    std::string err;
    CHECK(FromJson(ToJson(m), r, err));
    CHECK(r.kind == m.kind && r.files.size() == 1 && r.files[0].path == m.files[0].path && r.files[0].size == 42);
    CHECK(r.scene == m.scene && r.video == m.video && r.physics.size() == 1 && r.physics[0].end == 300);
    CHECK(r.startSeconds == 1.5 && r.fps == 60 && r.frameCount == 600);
    CHECK(!FromJson("{\"format\":2}", r, err));
    CHECK(!FromJson("not json", r, err));
}

static void TestCollect(const fs::path& base) {
    const fs::path app = base / L"app", lib = app / L"library", ext = base / L"other";
    WriteFile(lib / L"model" / L"assets" / L"tex.png", "tex");   // a model folder named "assets" stays
    WriteFile(lib / L"model" / L"m.pmx", "pmx");
    WriteFile(app / L"shader_packs" / L"p" / L"pack.json", "pack");
    WriteFile(app / L"shaders" / L"mmd.hlsl", "app shader");
    WriteFile(app / L"cache" / L"x.bin", "cache");
    WriteFile(app / L"MMDX12.exe", "exe");
    WriteFile(app / L"mmdx12.ini", "ini");
    WriteFile(ext / L"models" / L"x.pmx", "x");
    WriteFile(ext / L"tex" / L"a.png", "a");
    const std::vector<fs::path> accessed = {lib / L"model" / L"m.pmx", lib / L"model" / L"assets" / L"tex.png",
                                            app / L"shader_packs" / L"p" / L"pack.json", app / L"shaders" / L"mmd.hlsl",
                                            app / L"cache" / L"x.bin", app / L"MMDX12.exe", app / L"mmdx12.ini",
                                            ext / L"models" / L"x.pmx", base / L"missing.pmx",
                                            lib / L"MODEL" / L"m.pmx"};   // duplicate in another case
    const auto files = CollectFiles(accessed, {ext / L"tex" / L"a.png"}, lib, app, app);
    std::vector<std::string> jobs;
    for (const FileEntry& f : files) jobs.push_back(f.jobPath);
    const auto has = [&](const std::string& s) { return std::find(jobs.begin(), jobs.end(), s) != jobs.end(); };
    CHECK(files.size() == 5);
    CHECK(has("library/model/m.pmx"));
    CHECK(has("library/model/assets/tex.png"));
    CHECK(has("content/shader_packs/p/pack.json"));
    // ext keeps the tree: models/x.pmx and tex/a.png stay siblings under the same folder
    const std::string extBase = "ext/" + PathToUtf8(base.root_name().wstring().substr(0, 1)) + "/" +
                                PathToUtf8(base.lexically_normal().relative_path().generic_wstring());
    CHECK(has(extBase + "/other/models/x.pmx"));
    CHECK(has(extBase + "/other/tex/a.png"));
    for (const std::string& j : jobs) CHECK(j.find('\\') == std::string::npos && j.find("..") == std::string::npos);
    CHECK(std::is_sorted(jobs.begin(), jobs.end()));
}

static void TestPlan() {
    const char* renderers[] = {"raster", "rt", "pt", "gi"};
    for (int frames : {1, 7, 59, 300, 301, 1800, 5401, 21600})
        for (int workers : {1, 2, 3, 7, 40})
            for (int fps : {24, 30, 60})
                for (const char* r : renderers) {
                    const auto plan = PlanSegments(frames, workers, fps, r);
                    CHECK(!plan.empty());
                    int expect = 0;
                    for (size_t i = 0; i < plan.size(); ++i) {
                        const SegmentPlan& s = plan[i];
                        CHECK(s.index == (int)i && s.start == expect && s.end > s.start);
                        CHECK(s.preroll >= 0 && s.preroll <= s.start);
                        if (i == 0) CHECK(s.preroll == 0);
                        if (plan.size() > 1) CHECK(s.end - s.start >= 5 * fps);
                        expect = s.end;
                    }
                    CHECK(expect == frames);
                    CHECK((int)plan.size() <= std::max(1, 3 * workers));
                }
    CHECK(PlanSegments(0, 2, 60, "raster").empty());
    CHECK(PlanSegments(100, 0, 60, "raster").empty());
    CHECK(PlanSegments(6000, 2, 60, "pt")[1].preroll == 32);
    CHECK(PlanSegments(6000, 2, 60, "rt")[1].preroll == 8);
    CHECK(PlanSegments(6000, 2, 60, "rt", true)[1].preroll == 32);
}

static void TestCaches(const fs::path& base) {
    const fs::path src = base / L"blob.bin";
    WriteFile(src, "hello team");
    const std::string sha = net::Sha256OfFile(src, nullptr);
    {
        TeamBlobCache cache(base / L"cache" / L"blobs");
        CHECK(!cache.InsertFile(src, std::string(64, '0'), false));   // wrong hash refused
        CHECK(!cache.Has(std::string(64, '0')));
        CHECK(cache.PathOf("../../evil").empty());
        CHECK(cache.InsertFile(src, sha, false));
        CHECK(cache.Has(sha) && ReadFile(cache.PathOf(sha)) == "hello team");
        CHECK(fs::exists(src));   // copy, not move
    }
    {
        TeamBlobCache cache(base / L"cache" / L"blobs");   // index persisted
        CHECK(cache.Has(sha));
        cache.Sweep(30, 1);   // over the size cap: evicted
        CHECK(!cache.Has(sha));
    }
    {
        TeamHashCache hc(base / L"hashes.json");
        CHECK(hc.HashOf(src) == sha);
    }
    {
        TeamHashCache hc(base / L"hashes.json");
        std::error_code ec;
        const uint64_t size = fs::file_size(src, ec);
        const int64_t mt = (int64_t)fs::last_write_time(src, ec).time_since_epoch().count();
        std::string cached;
        CHECK(hc.Get(src, size, mt, cached) && cached == sha);   // persisted
        WriteFile(src, "changed contents");
        CHECK(hc.HashOf(src) == net::Sha256OfFile(src, nullptr));   // rehashed after a change
    }
}

static void TestMaterialize(const fs::path& base) {
    TeamBlobCache cache(base / L"mcache");
    const fs::path a = base / L"ma.bin";
    WriteFile(a, "materialized");
    const std::string sha = net::Sha256OfFile(a, nullptr);
    CHECK(cache.InsertFile(a, sha, false));
    TeamManifest m;
    m.files.push_back({"library/x/y.pmx", sha, 12});
    m.files.push_back({"ext/D/same/bytes.pmx", sha, 12});   // same blob at two paths
    std::string err;
    const fs::path root = base / L"job" / L"root";
    CHECK(Materialize(m, cache, root, err));
    CHECK(ReadFile(root / L"library" / L"x" / L"y.pmx") == "materialized");
    CHECK(ReadFile(root / L"ext" / L"D" / L"same" / L"bytes.pmx") == "materialized");
    for (const char* bad : {"../escape.bin", "library/../../escape.bin", "C:/abs.bin", "/abs.bin", "a\\b.bin"}) {
        TeamManifest h;
        h.files.push_back({bad, sha, 12});
        CHECK(!Materialize(h, cache, root, err));
    }
    CHECK(!fs::exists(base / L"job" / L"escape.bin"));
    TeamManifest missing;
    missing.files.push_back({"library/z.pmx", std::string(64, 'e'), 1});
    CHECK(!Materialize(missing, cache, root, err));
}

static int Live(const std::string& url, const fs::path& base) {
    std::string err;
    TeamApi anon(url, "");
    TeamCreated team;
    if (!anon.CreateTeam("team_test", team, err)) {
        std::fprintf(stderr, "live: create team failed: %s\n", err.c_str());
        return 1;
    }
    TeamApi owner(url, team.ownerToken);
    WorkerJoined worker;
    CHECK(anon.JoinTeam(team.joinCode, "worker", "test", "GPU", {true, false}, worker, err));
    TeamApi work(url, worker.workerToken);
    work.SetTeamId(team.teamId);

    const fs::path f1 = base / L"live1.bin", f2 = base / L"live2.bin";
    WriteFile(f1, std::string(300000, 'x'));
    WriteFile(f2, "manifest-ish");
    std::vector<FileEntry> files = {{f1, "library/a.bin", {}, 0}, {f2, "library/b.bin", {}, 0}};
    TeamHashCache hc(base / L"live_hashes.json");
    CHECK(HashFiles(files, hc, nullptr, nullptr, err));
    std::atomic<uint64_t> done{0}, total{0};
    CHECK(UploadMissing(owner, team.teamId, files, &done, &total, nullptr, err));
    CHECK(total.load() == files[0].size + files[1].size && done.load() == total.load());
    done = 0;
    CHECK(UploadMissing(owner, team.teamId, files, &done, &total, nullptr, err));   // cached now
    CHECK(total.load() == 0);

    std::string jobId;
    CHECK(owner.CreateJob(team.teamId, files[1].sha, "test", {true, false}, {{0, 0, 60, 0}, {1, 60, 120, 8}}, jobId, err));
    ClaimedJob c;
    CHECK(work.Claim(team.teamId, c, err) && c.available && c.segment.index == 0 && c.manifest == files[1].sha);
    CHECK(work.Heartbeat(team.teamId, c.jobId, c.segment.index, c.leaseId, 0.5, err));
    TeamBlobCache cache(base / L"live_cache");
    CHECK(cache.Fetch(work, files[0].sha, files[0].size, nullptr, nullptr, err) && cache.Has(files[0].sha));
    const fs::path result = base / L"seg0.mp4";
    WriteFile(result, "segment bytes");
    const std::string rsha = net::Sha256OfFile(result, nullptr);
    CHECK(work.PutBlob(team.teamId, rsha, result, nullptr, nullptr, err));
    CHECK(work.Complete(team.teamId, c.jobId, c.segment.index, c.leaseId, {rsha, 13, 60, 1.0}, err));
    CHECK(!work.Heartbeat(team.teamId, c.jobId, c.segment.index, c.leaseId, 1.0, err) && err == "lease_lost");
    ClaimedJob c2;
    CHECK(work.Claim(team.teamId, c2, err) && c2.available && c2.segment.index == 1 && c2.segment.preroll == 8);
    CHECK(work.Fail(team.teamId, c2.jobId, 1, c2.leaseId, "test failure", err));
    JobSnapshot snap;
    CHECK(owner.GetJob(team.teamId, jobId, snap, err) && snap.segments.size() == 2);
    CHECK(owner.CancelJob(team.teamId, jobId, err));
    ClaimedJob c3;
    CHECK(work.Claim(team.teamId, c3, err) && !c3.available);   // cancelled job gives nothing
    TeamSnapshot ts;
    CHECK(owner.GetTeam(team.teamId, ts, err) && ts.workers.size() == 1);
    CHECK(!work.GetTeam(team.teamId, ts, err));   // owner only
    CHECK(owner.DeleteTeam(team.teamId, err));
    return 0;
}

// Largest matrix difference between two tracks with the same layout (-1 when the layouts differ). Mode-2 results
// carry no translation (the replay rebuilds it), so their last row is not compared.
static double TrackError(const PhysicsTrack& a, const PhysicsTrack& b) {
    if (a.start != b.start || a.end != b.end || a.frames.size() != b.frames.size()) return -1;
    double worst = 0;
    for (size_t m = 0; m < a.frames.size(); ++m) {
        if (a.frames[m].size() != b.frames[m].size()) return -1;
        for (size_t f = 0; f < a.frames[m].size(); ++f) {
            const auto& x = a.frames[m][f];
            const auto& y = b.frames[m][f];
            if (x.size() != y.size()) return -1;
            for (size_t i = 0; i < x.size(); ++i) {
                if (x[i].bone != y[i].bone || x[i].mode2 != y[i].mode2) return -1;
                for (int r = 0; r < (x[i].mode2 ? 3 : 4); ++r)
                    for (int c = 0; c < 4; ++c)
                        {
                            const float u = x[i].world.m[r][c], v = y[i].world.m[r][c];
                            if (std::memcmp(&u, &v, sizeof(u)) == 0) continue;   // raw models keep NaN bits
                            const float d = std::fabs(u - v);
                            worst = std::max(worst, std::isfinite(d) ? (double)d : 1e30);
                        }
            }
        }
    }
    return worst;
}

static bool SameTrack(const PhysicsTrack& a, const PhysicsTrack& b) {
    if (a.start != b.start || a.end != b.end || a.frames.size() != b.frames.size()) return false;
    for (size_t m = 0; m < a.frames.size(); ++m) {
        if (a.frames[m].size() != b.frames[m].size()) return false;
        for (size_t f = 0; f < a.frames[m].size(); ++f) {
            const auto& x = a.frames[m][f];
            const auto& y = b.frames[m][f];
            if (x.size() != y.size()) return false;
            for (size_t i = 0; i < x.size(); ++i)
                if (x[i].bone != y[i].bone || x[i].mode2 != y[i].mode2 ||
                    std::memcmp(x[i].world.m, y[i].world.m, sizeof(x[i].world.m)) != 0)
                    return false;
        }
    }
    return true;
}

// Physics tracks: bit-exact round trip for a model whose bone list is the same every frame (packed path), one whose
// list changes (raw path) and an empty one.
static void TestPhysicsTrack() {
    PhysicsTrack t;
    t.start = 120;
    t.end = 160;
    t.frames.resize(4);
    uint32_t seed = 1;
    const auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        float f;
        std::memcpy(&f, &seed, 4);
        return f;   // any bit pattern, NaNs included: the format stores bits
    };
    for (int f = 0; f < 40; ++f) {
        std::vector<PhysicsWorld::BoneResult> a(5), b((size_t)(f % 3 + 1));
        for (size_t i = 0; i < a.size(); ++i) {
            a[i].bone = (int)i * 7;
            a[i].mode2 = i == 2;
            for (auto& row : a[i].world.m)
                for (float& v : row) v = rnd();
        }
        for (size_t i = 0; i < b.size(); ++i) {
            b[i].bone = (int)i + f;
            for (auto& row : b[i].world.m)
                for (float& v : row) v = rnd();
        }
        t.frames[0].push_back(a);
        t.frames[1].push_back(b);
        t.frames[2].push_back({});
        // a swinging chain: rigid transforms, stored quantized
        std::vector<PhysicsWorld::BoneResult> c(4);
        for (size_t i = 0; i < c.size(); ++i) {
            c[i].bone = 40 + (int)i;
            c[i].mode2 = i == 3;
            const DirectX::XMMATRIX w = DirectX::XMMatrixRotationRollPitchYaw(0.3f * f + (float)i, 0.05f * f, 1.0f) *
                                        DirectX::XMMatrixTranslation(1.5f * i, 12.0f - 0.1f * f, -0.4f * f);
            DirectX::XMStoreFloat4x4(&c[i].world, w);
        }
        t.frames[3].push_back(c);
    }
    std::string bytes, err;
    CHECK(WritePhysicsTrack(t, bytes));
    PhysicsTrack back;
    CHECK(ReadPhysicsTrack(bytes, back, err));
    PhysicsTrack exact = t, backExact = back;
    exact.frames.pop_back();
    backExact.frames.pop_back();
    CHECK(SameTrack(exact, backExact));   // non-rigid matrices: exact
    const double e = TrackError(t, back);
    CHECK(e >= 0 && e < 1e-3);            // rigid ones: quantized
    bytes.resize(bytes.size() - 3);
    CHECK(!ReadPhysicsTrack(bytes, back, err));
}

static int Repack(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    PhysicsTrack t, back;
    std::string err, packed;
    if (!ReadPhysicsTrack(src, t, err)) {
        std::fprintf(stderr, "read failed: %s\n", err.c_str());
        return 1;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (!WritePhysicsTrack(t, packed)) return 1;
    const auto t1 = std::chrono::steady_clock::now();
    const double e = ReadPhysicsTrack(packed, back, err) ? TrackError(t, back) : -1;
    if (e < 0 || e > 2e-3) {
        std::fprintf(stderr, "round trip failed: %s\n", err.c_str());
        return 1;
    }
    const auto t2 = std::chrono::steady_clock::now();
    std::printf("%s: %.1f MB -> %.1f MB (%.1fx), write %.0f ms, read %.0f ms, max error %.2g\n", file.filename().string().c_str(),
                src.size() / 1e6, packed.size() / 1e6, (double)src.size() / (double)packed.size(),
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(t2 - t1).count(), e);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "--repack") return Repack(fs::u8path(argv[2]));
    const fs::path base = fs::temp_directory_path() /
                          (L"mmdx_team_test_" + std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(base);
    TestManifest();
    TestCollect(base);
    TestPlan();
    TestCaches(base);
    TestMaterialize(base);
    TestPhysicsTrack();
    if (argc > 2 && std::string(argv[1]) == "--server" && Live(argv[2], base) != 0) ++g_failures;
    std::error_code ec;
    fs::remove_all(base, ec);
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("team_test: all checks passed%s\n", argc > 2 ? " (with live server)" : "");
    return 0;
}
