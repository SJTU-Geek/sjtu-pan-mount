// IBackend implementation for the SJTU cloud drive (pan.sjtu.edu.cn, Tencent SMH).
// The wire protocol mirrors J-AIDE's src/main/service/sjtu-tbox-service.ts.
#pragma once
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include "../../third_party/nlohmann/json.hpp"
#include "../core/backend.h"
#include "http.h"

namespace panfs {

struct SmhCredentials {
    std::string accessToken;  // space credential, authorises /api/v1/*
    std::string libraryId;
    std::string spaceId;
    std::string userToken;    // optional, only used for the quota query
    bool valid() const { return !accessToken.empty() && !libraryId.empty() && !spaceId.empty(); }
};

class SmhBackend : public IBackend {
public:
    explicit SmhBackend(std::string baseUrl = "https://pan.sjtu.edu.cn");

    // Credentials are owned by the host application (it does the jAccount
    // login). When a request is rejected, onAuthRequired is invoked and the
    // request waits a while for setCredentials before failing.
    void setCredentials(const SmhCredentials& c);
    std::function<void()> onAuthRequired;
    std::function<void(const std::string&)> log;
    bool verifyReads = true;
    int authWaitMs = 20000;

    Status list(const std::string& dir, std::vector<RemoteEntry>& out) override;
    Status read(const std::string& path, const std::string& version, uint64_t off, size_t len,
                char* buf) override;
    Status upload(const std::string& path, uint64_t size, const Reader& reader,
                  const UploadCondition& cond, RemoteEntry& out) override;
    Status mkdir(const std::string& path, RemoteEntry& out) override;
    Status remove(const std::string& path, bool isDir) override;
    Status move(const std::string& from, const std::string& to, bool isDir,
                bool overwrite) override;
    Status quota(uint64_t& totalBytes, uint64_t& usedBytes) override;

    static constexpr uint64_t kChunk = 4ull << 20;
    static constexpr uint64_t kPartParallel = 4;   // concurrent parts per file
    static constexpr int kMaxPartsInFlight = 8;    // across all concurrent uploads

private:
    using json = nlohmann::json;
    struct Query {
        std::string key;
        std::string value;
        bool bare = false;  // "?key" without "=value"
    };
    struct ApiResult {
        Status st = Status::Unknown;
        int http = 0;
        std::string code;
        json body;
    };

    ApiResult call(const std::string& method, const char* kind, const std::string& path,
                   const std::vector<Query>& query, const json* body, bool idempotent);
    bool getCreds(SmhCredentials& out, uint64_t& gen);
    bool waitForNewCreds(uint64_t oldGen);
    Status stat(const std::string& path, RemoteEntry& out);
    Status moveOnce(const std::string& from, const std::string& to, bool isDir, bool overwrite);
    Status putPart(const json& ctx, const std::string& target, uint64_t part,
                   const std::vector<char>& data);
    void logf(const std::string& msg);

    static Status mapError(int http, const std::string& code);
    static RemoteEntry toEntry(const json& j);

    std::string base_;
    HttpClient http_;

    std::mutex mu_;
    std::condition_variable credCv_;
    SmhCredentials creds_;
    uint64_t credGen_ = 0;

    struct Presigned {
        std::string url;
        std::string version;
        uint64_t at = 0;  // GetTickCount64
    };
    std::map<std::string, Presigned> presigned_;

    std::mutex partMu_;
    std::condition_variable partCv_;
    int partsInFlight_ = 0;
};

}  // namespace panfs
