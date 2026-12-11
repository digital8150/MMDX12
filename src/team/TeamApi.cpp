#include "team/TeamApi.h"
#include "core/NetUtil.h"
#include <json.hpp>
#include <algorithm>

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
            e = j.value("error", std::string("server_error"));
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
                   std::atomic<bool>* cancel) {
    net::HttpRequest q;
    q.method = std::move(m);
    q.url = base_ + p;
    q.body = std::move(b);
    q.bodyFile = up;
    q.responseFile = down;
    q.maxResponseBytes = 16u << 20;
    q.timeoutMs = 60000;
    q.headers.push_back({"Authorization", "Bearer " + token_});
    if (up.empty() && down.empty()) q.headers.push_back({"Content-Type", "application/json"});
    net::HttpResponse r;
    if (!net::HttpSend(q, r, progress, cancel)) {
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
    o = {j.value("teamId", ""), j.value("joinCode", ""), j.value("ownerToken", "")};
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
    o = {j.value("teamId", ""), j.value("workerId", ""), j.value("workerToken", "")};
    return true;
}
bool TeamApi::GetTeam(const std::string& t, TeamSnapshot& o, std::string& e) {
    std::string r;
    if (!Send("GET", "/teams/" + enc(t), {}, r, e)) return false;
    json j;
    if (!parse(r, j, e)) return false;
    o.teamId = j.value("teamId", "");
    o.name = j.value("name", "");
    o.joinCode = j.value("joinCode", "");
    o.workers = j.value("workers", json::array());
    o.jobs = j.value("jobs", json::array());
    return true;
}
bool TeamApi::RotateCode(const std::string& t, std::string& c, std::string& e) {
    std::string r;
    if (!Send("POST", "/teams/" + enc(t) + "/rotate-code", "{}", r, e)) return false;
    json j;
    if (!parse(r, j, e)) return false;
    c = j.value("joinCode", "");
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
    m = j.value("missing", std::vector<std::string>{});
    return true;
}
bool TeamApi::PutBlob(const std::string& t, const std::string& s, const std::filesystem::path& f,
                      std::atomic<uint64_t>* p, std::atomic<bool>* c, std::string& e) {
    std::string r;
    return Send("PUT", "/teams/" + enc(t) + "/blobs/" + enc(s), {}, r, e, f, {}, p, c);
}
bool TeamApi::GetBlob(const std::string& t, const std::string& s, const std::filesystem::path& f,
                      std::atomic<uint64_t>* p, std::atomic<bool>* c, std::string& e) {
    std::string r;
    return Send("GET", "/teams/" + enc(t) + "/blobs/" + enc(s), {}, r, e, {}, f, p, c);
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
    id = j.value("jobId", "");
    return true;
}
bool TeamApi::GetJob(const std::string& t, const std::string& j, JobSnapshot& o, std::string& e) {
    std::string r;
    if (!Send("GET", "/teams/" + enc(t) + "/jobs/" + enc(j), {}, r, e)) return false;
    json x;
    if (!parse(r, x, e)) return false;
    o.jobId = x.value("jobId", "");
    o.state = x.value("state", "");
    o.segments = x.value("segments", json::array());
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
    o.jobId = j.value("jobId", "");
    o.manifest = j.value("manifest", "");
    o.appVersion = j.value("appVersion", "");
    o.leaseId = j.value("leaseId", "");
    if (j.contains("segment")) {
        auto s = j["segment"];
        o.segment = {s.value("index", 0), s.value("start", 0), s.value("end", 0), s.value("preroll", 0)};
        o.available = true;
    }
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
} // namespace mmdx::team
