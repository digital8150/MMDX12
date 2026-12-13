#include "team/TeamApi.h"
#include "core/NetUtil.h"
#include <json.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>

namespace mmdx::team {
using json = nlohmann::json;
namespace {
std::string enc(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.')
            o += char(c);
        else {
            static const char* h = "0123456789ABCDEF";
            o += '%';
            o += h[c >> 4];
            o += h[c & 15];
        }
    }
    return o;
}
bool parse(const std::string& s, json& j, std::string& e) {
    try {
        j = json::parse(s.empty() ? "{}" : s);
        if (j.is_object() && j.contains("error")) {
            e = Get(j, "error", std::string("server_error"));
            return false;
        }
        return true;
    } catch (...) {
        e = "invalid server response";
        return false;
    }
}
} // namespace
TeamApi::TeamApi(std::string b, std::string t) : base_(std::move(b)), token_(std::move(t)) {
    while (!base_.empty() && base_.back() == '/') base_.pop_back();
}
bool TeamApi::Send(std::string m, std::string p, std::string b, std::string& out, std::string& e,
                   const std::filesystem::path& up, const std::filesystem::path& down, std::atomic<uint64_t>* progress,
                   std::atomic<bool>* cancel, int* status, uint64_t maxFileBytes) {
    net::HttpRequest q;
    q.method = std::move(m);
    q.url = base_ + p;
    q.body = std::move(b);
    q.bodyFile = up;
    q.responseFile = down;
    q.maxResponseBytes = 16u << 20;
    q.maxFileBytes = maxFileBytes;
    q.timeoutMs = 60000;
    q.headers.push_back({"Authorization", "Bearer " + token_});
    if (up.empty() && down.empty()) q.headers.push_back({"Content-Type", "application/json"});
    net::HttpResponse r;
    const bool sent = net::HttpSend(q, r, progress, cancel);
    if (status) *status = r.status;
    if (!sent) {
        e = r.error;
        return false;
    }
    out = std::move(r.body);
    if (!r.error.empty()) {
        e = r.error;
        return false;
    }
    if (r.status < 200 || r.status >= 300) {
        json j;
        if (!out.empty() && parse(out, j, e)) {
        }
        if (e.empty()) e = "http_" + std::to_string(r.status);
        return false;
    }
    return true;
}
bool TeamApi::CreateTeam(const std::string& n, TeamCreated& o, std::string& e) {
    std::string r;
    if (!Send("POST", "/teams", json{{"name", n}}.dump(), r, e)) return false;
    json j;
    if (!parse(r, j, e)) return false;
    o = {Get(j, "teamId", ""), Get(j, "joinCode", ""), Get(j, "ownerToken", "")};
    return true;
}
bool TeamApi::JoinTeam(const std::string& c, const std::string& n, const std::string& v, const std::string& g,
                       const Caps& caps, WorkerJoined& o, std::string& e) {
    std::string r;
    if (!Send("POST", "/teams/join",
              json{{"joinCode", c},
                   {"name", n},
                   {"appVersion", v},
                   {"gpu", g},
                   {"caps", {{"dxr", caps.dxr}, {"dlss", caps.dlss}}}}
                  .dump(),
              r, e))
        return false;
    json j;
    if (!parse(r, j, e)) return false;
    o = {Get(j, "teamId", ""), Get(j, "workerId", ""), Get(j, "workerToken", "")};
    return true;
}
bool TeamApi::GetTeam(const std::string& t, TeamSnapshot& o, std::string& e) {
    std::string r;
    if (!Send("GET", "/teams/" + enc(t), {}, r, e)) return false;
    json j;
    if (!parse(r, j, e)) return false;
    o.teamId = Get(j, "teamId", "");
    o.name = Get(j, "name", "");
    o.joinCode = Get(j, "joinCode", "");
    o.workers = Get(j, "workers", json::array());
    o.jobs = Get(j, "jobs", json::array());
    return true;
}
bool TeamApi::RotateCode(const std::string& t, std::string& c, std::string& e) {
    std::string r;
    if (!Send("POST", "/teams/" + enc(t) + "/rotate-code", "{}", r, e)) return false;
    json j;
    if (!parse(r, j, e)) return false;
    c = Get(j, "joinCode", "");
    return true;
}
bool TeamApi::RemoveWorker(const std::string& t, const std::string& w, std::string& e) {
    std::string r;
    return Send("DELETE", "/teams/" + enc(t) + "/workers/" + enc(w), {}, r, e);
}
bool TeamApi::DeleteTeam(const std::string& t, std::string& e) {
    std::string r;
    return Send("DELETE", "/teams/" + enc(t), {}, r, e);
}
bool TeamApi::Missing(const std::string& t, const std::vector<std::string>& h, std::vector<std::string>& m,
                      std::string& e) {
    if (h.size() > 5000) {
        e = "too_many_hashes";
        return false;
    }
    std::string r;
    if (!Send("POST", "/teams/" + enc(t) + "/blobs/missing", json{{"hashes", h}}.dump(), r, e)) return false;
    json j;
    if (!parse(r, j, e)) return false;
    m = Get(j, "missing", std::vector<std::string>{});
    return true;
}
bool TeamApi::PutBlob(const std::string& t, const std::string& s, const std::filesystem::path& f,
                      std::atomic<uint64_t>* p, std::atomic<bool>* c, std::string& e) {
    // Proxies in front of the server end requests that run long (about 100 s), and home uploads are slow: a blob
    // above kPartBytes goes up in parts the server appends (a cut costs one part), and every request is retried.
    constexpr uint64_t kPartBytes = 8ull << 20;
    constexpr int kAttempts = 6;
    const auto stopped = [&] { return c && c->load(); };
    const auto backoff = [&](int attempt) {
        for (int i = 0; i < 10 * (1 << std::min(attempt, 4)) && !stopped(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(f, ec);
    if (ec) {
        e = "cannot stat upload file";
        return false;
    }
    if (size <= kPartBytes) {
        for (int attempt = 0;; ++attempt) {
            const uint64_t before = p ? p->load() : 0;
            std::string r;
            e.clear();
            int status = 0;
            if (Send("PUT", "/teams/" + enc(t) + "/blobs/" + enc(s), {}, r, e, f, {}, p, c, &status)) return true;
            if (p) p->store(before);
            // A server verdict on the bytes (hash, size, quota, disk, auth) does not change on a retry.
            if (stopped() || attempt + 1 >= kAttempts || !Transient(status, e))
                return false;
            backoff(attempt);
        }
    }
    std::ifstream in(f, std::ios::binary);
    if (!in) {
        e = "cannot open upload file";
        return false;
    }
    uint64_t offset = 0;
    int failures = 0;
    std::string chunk;
    while (offset < size) {
        if (stopped()) {
            e = "cancelled";
            return false;
        }
        const uint64_t n = std::min(kPartBytes, size - offset);
        chunk.resize((size_t)n);
        in.clear();
        in.seekg((std::streamoff)offset);
        in.read(chunk.data(), (std::streamsize)n);
        if ((uint64_t)in.gcount() != n) {
            e = "short upload read";
            return false;
        }
        net::HttpRequest q;
        q.method = "PUT";
        q.url = base_ + "/teams/" + enc(t) + "/blobs/" + enc(s) + "/parts?offset=" + std::to_string(offset) +
                "&total=" + std::to_string(size);
        q.body = chunk;
        q.timeoutMs = 60000;
        q.headers.push_back({"Authorization", "Bearer " + token_});
        q.headers.push_back({"Content-Type", "application/octet-stream"});
        net::HttpResponse r;
        const bool sent = net::HttpSend(q, r, nullptr, c);
        json j;
        std::string pe;
        const bool parsed = sent && parse(r.body, j, pe);
        const uint64_t have = Get(j, "have", (uint64_t)0);
        const bool landed = sent && parsed && (r.status == 200 || r.status == 201 || r.status == 202) &&
                            have > offset && have <= size;
        // 409: the server holds `have` bytes (an earlier answer was lost, or an earlier run left a partial upload).
        const bool resume = sent && r.status == 409 && j.is_object() && j.contains("have") && have < size;
        if (landed || resume) {
            if (p) {
                if (have >= offset) p->fetch_add(have - offset);
                else p->fetch_sub(offset - have);
            }
            offset = have;
            failures = 0;
            if (r.status == 200 || r.status == 201) return true;
            continue;
        }
        if (stopped()) {
            e = "cancelled";
            return false;
        }
        e = !sent ? r.error : !pe.empty() ? pe : "http_" + std::to_string(r.status);
        const bool verdict = sent && ((r.status >= 400 && r.status < 500 && r.status != 408 && r.status != 409 &&
                                       r.status != 429) || r.status == 507);
        if (verdict || ++failures >= kAttempts)
            return false;
        backoff(failures);
    }
    e = "upload ended early";
    return false;
}
bool TeamApi::GetBlob(const std::string& t, const std::string& s, const std::filesystem::path& f,
                      std::atomic<uint64_t>* p, std::atomic<bool>* c, std::string& e, uint64_t maxBytes, int* status) {
    std::string r;
    return Send("GET", "/teams/" + enc(t) + "/blobs/" + enc(s), {}, r, e, {}, f, p, c, status, maxBytes);
}
bool TeamApi::CreateJob(const std::string& t, const std::string& m, const std::string& v, const Caps& c,
                        const std::vector<Segment>& seg, std::string& id, std::string& e) {
    json a = json::array();
    for (auto& s : seg) a.push_back({{"index", s.index}, {"start", s.start}, {"end", s.end}, {"preroll", s.preroll}});
    std::string r;
    if (!Send(
            "POST", "/teams/" + enc(t) + "/jobs",
            json{{"manifest", m}, {"appVersion", v}, {"requires", {{"dxr", c.dxr}, {"dlss", c.dlss}}}, {"segments", a}}
                .dump(),
            r, e))
        return false;
    json j;
    if (!parse(r, j, e)) return false;
    id = Get(j, "jobId", "");
    return true;
}
bool TeamApi::GetJob(const std::string& t, const std::string& j, JobSnapshot& o, std::string& e) {
    std::string r;
    if (!Send("GET", "/teams/" + enc(t) + "/jobs/" + enc(j), {}, r, e)) return false;
    json x;
    if (!parse(r, x, e)) return false;
    o.jobId = Get(x, "jobId", "");
    o.state = Get(x, "state", "");
    o.segments = Get(x, "segments", json::array());
    return true;
}
bool TeamApi::CancelJob(const std::string& t, const std::string& j, std::string& e) {
    std::string r;
    return Send("POST", "/teams/" + enc(t) + "/jobs/" + enc(j) + "/cancel", "{}", r, e);
}
bool TeamApi::DeleteJob(const std::string& t, const std::string& j, std::string& e) {
    std::string r;
    return Send("DELETE", "/teams/" + enc(t) + "/jobs/" + enc(j), {}, r, e);
}
bool TeamApi::Claim(const std::string& t, ClaimedJob& o, std::string& e) {
    std::string r;
    if (!Send("POST", "/teams/" + enc(t) + "/claim", "{}", r, e)) return false;
    if (r.empty()) {
        o = {};
        return true;
    }
    json j;
    if (!parse(r, j, e)) return false;
    o.jobId = Get(j, "jobId", "");
    o.manifest = Get(j, "manifest", "");
    o.appVersion = Get(j, "appVersion", "");
    o.leaseId = Get(j, "leaseId", "");
    const auto s = j.is_object() && j.contains("segment") ? j["segment"] : json();
    o.segment = {Get(s, "index", -1), Get(s, "start", -1), Get(s, "end", -1), Get(s, "preroll", -1)};
    const auto isId = [](const std::string& id) {
        return !id.empty() && id.size() <= 80 &&
               id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == std::string::npos;
    };
    if (!isId(o.jobId) || !isId(o.leaseId) || o.manifest.size() != 64 ||
        o.manifest.find_first_not_of("0123456789abcdef") != std::string::npos || o.segment.index < 0 ||
        o.segment.start < 0 || o.segment.end <= o.segment.start || o.segment.preroll < 0) {
        o = {};
        e = "invalid_claim";
        return false;
    }
    o.available = true;
    return true;
}
bool TeamApi::Heartbeat(const std::string& t, const std::string& j, int i, const std::string& l, double p,
                        std::string& e) {
    std::string r;
    return Send("POST", "/teams/" + enc(t) + "/jobs/" + enc(j) + "/segments/" + std::to_string(i) + "/heartbeat",
                json{{"leaseId", l}, {"progress", p}}.dump(), r, e);
}
bool TeamApi::Complete(const std::string& t, const std::string& j, int i, const std::string& l, const Result& x,
                       std::string& e) {
    std::string r;
    return Send(
        "POST", "/teams/" + enc(t) + "/jobs/" + enc(j) + "/segments/" + std::to_string(i) + "/complete",
        json{{"leaseId", l},
             {"result", {{"sha", x.sha}, {"size", x.size}, {"frames", x.frames}, {"renderSeconds", x.renderSeconds}}}}
            .dump(),
        r, e);
}
bool TeamApi::Fail(const std::string& t, const std::string& j, int i, const std::string& l, const std::string& m,
                   std::string& e) {
    std::string r;
    return Send("POST", "/teams/" + enc(t) + "/jobs/" + enc(j) + "/segments/" + std::to_string(i) + "/fail",
                json{{"leaseId", l}, {"error", m}}.dump(), r, e);
}
bool TeamApi::Release(const std::string& t, const std::string& j, int i, const std::string& l, std::string& e) {
    std::string r;
    return Send("POST", "/teams/" + enc(t) + "/jobs/" + enc(j) + "/segments/" + std::to_string(i) + "/fail",
                json{{"leaseId", l}, {"error", "released"}, {"release", true}}.dump(), r, e);
}
} // namespace mmdx::team
