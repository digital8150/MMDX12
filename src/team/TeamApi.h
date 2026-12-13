#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <json.hpp>
#include <vector>

namespace mmdx::team {

// A field of a server response: `def` when the key is missing, null (the server sends null for "none": an idle
// worker's jobId) or of another type. nlohmann's value() throws on null, and a throw on a background thread ends
// the process.
template <class T>
T Get(const nlohmann::json& j, const char* key, T def) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return def;
    try {
        return it->template get<T>();
    } catch (...) {
        return def;
    }
}
inline std::string Get(const nlohmann::json& j, const char* key, const char* def) {
    return Get<std::string>(j, key, std::string(def));
}
// A failed request worth sending again: a dropped connection, a timeout, rate limiting or a server hiccup. A verdict
// on the request (auth, hash, quota, disk full) is not.
inline bool Transient(int status, const std::string& error) {
    return error.rfind("network", 0) == 0 || status == 408 || status == 429 || (status >= 500 && status != 507);
}
struct Caps {
    bool dxr = false, dlss = false;
};
struct TeamCreated {
    std::string teamId, joinCode, ownerToken;
};
struct WorkerJoined {
    std::string teamId, workerId, workerToken;
};
struct Segment {
    int index = 0, start = 0, end = 0, preroll = 0;
};
struct ClaimedJob {
    std::string jobId, manifest, appVersion, leaseId;
    Segment segment;
    bool available = false;
};
struct Result {
    std::string sha;
    uint64_t size = 0;
    int frames = 0;
    double renderSeconds = 0;
};
struct TeamSnapshot {
    std::string teamId, name, joinCode;
    nlohmann::json workers = nlohmann::json::array(), jobs = nlohmann::json::array();
};
struct JobSnapshot {
    std::string jobId, state;
    nlohmann::json segments = nlohmann::json::array();
};
class TeamApi {
  public:
    TeamApi(std::string baseUrl, std::string bearerToken);
    void SetTeamId(std::string teamId) { defaultTeamId_ = std::move(teamId); }
    bool GetBlob(const std::string& sha, const std::filesystem::path& file, std::atomic<uint64_t>* progress,
                 std::atomic<bool>* cancel, std::string& error, uint64_t maxBytes = 0, int* status = nullptr) {
        return GetBlob(defaultTeamId_, sha, file, progress, cancel, error, maxBytes, status);
    }
    bool CreateTeam(const std::string& name, TeamCreated&, std::string& error);
    bool JoinTeam(const std::string& code, const std::string& name, const std::string& appVersion,
                  const std::string& gpu, const Caps&, WorkerJoined&, std::string& error);
    bool GetTeam(const std::string& teamId, TeamSnapshot&, std::string& error);
    bool RotateCode(const std::string& teamId, std::string& code, std::string& error);
    bool RemoveWorker(const std::string& teamId, const std::string& workerId, std::string& error);
    bool DeleteTeam(const std::string& teamId, std::string& error);
    bool Missing(const std::string& teamId, const std::vector<std::string>& hashes, std::vector<std::string>& missing,
                 std::string& error);
    bool PutBlob(const std::string& teamId, const std::string& sha, const std::filesystem::path& file,
                 std::atomic<uint64_t>* progress, std::atomic<bool>* cancel, std::string& error);
    // `maxBytes` (0 = no limit) stops an oversized reply before it fills the disk; `status` gets the HTTP status.
    bool GetBlob(const std::string& teamId, const std::string& sha, const std::filesystem::path& file,
                 std::atomic<uint64_t>* progress, std::atomic<bool>* cancel, std::string& error, uint64_t maxBytes = 0,
                 int* status = nullptr);
    bool CreateJob(const std::string& teamId, const std::string& manifest, const std::string& appVersion, const Caps&,
                   const std::vector<Segment>&, std::string& jobId, std::string& error);
    bool GetJob(const std::string& teamId, const std::string& jobId, JobSnapshot&, std::string& error);
    bool CancelJob(const std::string& teamId, const std::string& jobId, std::string& error);
    bool DeleteJob(const std::string& teamId, const std::string& jobId, std::string& error);
    bool Claim(const std::string& teamId, ClaimedJob&, std::string& error);
    bool Heartbeat(const std::string& teamId, const std::string& jobId, int index, const std::string& leaseId,
                   double progress, std::string& error);
    bool Complete(const std::string& teamId, const std::string& jobId, int index, const std::string& leaseId,
                  const Result&, std::string& error);
    bool Fail(const std::string& teamId, const std::string& jobId, int index, const std::string& leaseId,
              const std::string& message, std::string& error);
    // Hands a lease back without counting a failed attempt (the worker stopped on request).
    bool Release(const std::string& teamId, const std::string& jobId, int index, const std::string& leaseId,
                 std::string& error);

  private:
    bool Send(std::string method, std::string path, std::string body, std::string& response, std::string& error,
              const std::filesystem::path& upload = {}, const std::filesystem::path& download = {},
              std::atomic<uint64_t>* progress = nullptr, std::atomic<bool>* cancel = nullptr, int* status = nullptr,
              uint64_t maxFileBytes = 0);
    std::string base_, token_, defaultTeamId_;
};
} // namespace mmdx::team
