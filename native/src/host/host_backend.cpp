#include "host_backend.h"

#include <algorithm>

#include "../core/local_file.h"

namespace panfs {

using json = rpc::json;

HostBackend::HostBackend(rpc::Server& peer) : peer_(peer) {}

void HostBackend::attach() {
    // Asked by the host after it read all data of an upload and right before
    // confirming it: no if the file changed since the upload started.
    peer_.on("upload/commit", [this](const json& p, const rpc::Responder& r) {
        std::string id;
        if (!rpc::getString(p, "uploadId", id, true, r)) return;
        std::function<bool()> check;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = commits_.find(id);
            if (it != commits_.end()) check = it->second;
        }
        r.ok({{"commit", check ? check() : false}});
    });
}

void HostBackend::useHttpChannel(const std::string& baseUrl, const std::string& token) {
    http_ = std::make_unique<HttpChannel>(baseUrl, token);
}

Status HostBackend::httpFailure(const HttpChannel::Result& r) const {
    if (r.st != Status::Ok) return r.st;  // transport failure
    json j = json::parse(r.body, nullptr, false);
    if (j.is_object() && j.contains("reason") && j["reason"].is_string())
        return statusFromReason(j["reason"].get<std::string>());
    return Status::Unknown;
}

Status HostBackend::statusFromReason(const std::string& reason) {
    static const std::map<std::string, Status> names = {
        {"NotFound", Status::NotFound},         {"PathNotFound", Status::PathNotFound},
        {"Exists", Status::Exists},             {"NotEmpty", Status::NotEmpty},
        {"AccessDenied", Status::AccessDenied}, {"AuthRequired", Status::AuthRequired},
        {"QuotaExceeded", Status::QuotaExceeded}, {"Conflict", Status::Conflict},
        {"Network", Status::Network},           {"Timeout", Status::Timeout},
        {"Busy", Status::Busy},                 {"InvalidName", Status::InvalidName},
        {"IsDirectory", Status::IsDirectory},   {"NotDirectory", Status::NotDirectory},
        {"Cancelled", Status::Cancelled},       {"IoError", Status::IoError},
        {"DiskFull", Status::DiskFull},         {"InvalidParameter", Status::InvalidParameter},
    };
    auto it = names.find(reason);
    return it == names.end() ? Status::Unknown : it->second;
}

Status HostBackend::toStatus(const rpc::CallResult& r) const {
    if (r.ok) return Status::Ok;
    switch (r.code) {
        case rpc::kCallTimeout: return Status::Timeout;
        case rpc::kDisconnected: return Status::Network;
        case rpc::kRequestCancelled: return Status::Cancelled;
        case rpc::kRequestFailed: return statusFromReason(r.reason());
        default: return Status::Unknown;
    }
}

RemoteEntry HostBackend::toEntry(const json& j) {
    RemoteEntry e;
    if (!j.is_object()) return e;
    e.name = j.value("name", "");
    e.isDir = j.value("isDir", false);
    e.size = e.isDir ? 0 : j.value("size", uint64_t{0});
    e.ctime = unixMsToFileTime(j.value("ctimeMs", int64_t{0}));
    e.mtime = unixMsToFileTime(j.value("mtimeMs", int64_t{0}));
    if (!j.contains("mtimeMs")) e.mtime = nowFileTime();
    if (!j.contains("ctimeMs")) e.ctime = e.mtime;
    e.version = j.value("version", "");
    return e;
}

Status HostBackend::list(const std::string& dir, std::vector<RemoteEntry>& out) {
    rpc::CallResult r = peer_.call("remote/list", {{"path", dir}}, metaTimeoutMs);
    if (!r.ok) return toStatus(r);
    out.clear();
    if (r.result.contains("entries") && r.result["entries"].is_array())
        for (auto& e : r.result["entries"]) {
            RemoteEntry re = toEntry(e);
            if (!re.name.empty()) out.push_back(std::move(re));
        }
    return Status::Ok;
}

Status HostBackend::read(const std::string&, const std::string&, uint64_t, size_t, char*) {
    return Status::Unknown;  // the Vfs only uses readToFile with this backend
}

Status HostBackend::readToFile(const std::string& path, const std::string& version, uint64_t off,
                               size_t len, LocalFile& file, const std::string& filePath) {
    if (http_) {
        std::string target = "/read?path=" + HttpChannel::escape(path) +
                             "&version=" + HttpChannel::escape(version) +
                             "&offset=" + std::to_string(off) + "&length=" + std::to_string(len);
        uint64_t got = 0;
        auto r = http_->get(
            target,
            [&](uint64_t at, const char* data, size_t n) -> Status {
                if (at + n > len) return Status::Conflict;  // more than asked: not what we listed
                got = at + n;
                return file.pwrite(off + at, data, n);
            },
            readTimeoutMs);
        if (r.st != Status::Ok || r.status < 200 || r.status >= 300) return httpFailure(r);
        return got == len ? Status::Ok : Status::Conflict;
    }
    rpc::CallResult r = peer_.call("remote/read",
                                   {{"path", path},
                                    {"version", version},
                                    {"offset", off},
                                    {"length", len},
                                    {"file", filePath}},
                                   readTimeoutMs);
    if (!r.ok) return toStatus(r);
    // Fewer bytes than asked means the object is not what the listing said.
    return r.result.value("bytes", uint64_t{0}) == len ? Status::Ok : Status::Conflict;
}

Status HostBackend::upload(const std::string&, uint64_t, const Reader&, const UploadCondition&,
                           RemoteEntry&) {
    return Status::Unknown;  // uploads go through uploadFile
}

Status HostBackend::uploadFile(const std::string& path, uint64_t size, const std::string& filePath,
                               const UploadCondition& cond, const std::function<bool()>& mayCommit,
                               const std::function<bool()>& cancelled, RemoteEntry& out) {
    std::string id = "u" + std::to_string(nextUpload_++);
    {
        std::lock_guard<std::mutex> g(mu_);
        commits_[id] = mayCommit;
    }
    if (http_) {
        std::string target = "/upload?path=" + HttpChannel::escape(path) + "&size=" + std::to_string(size) +
                             "&uploadId=" + HttpChannel::escape(id);
        if (cond.expectAbsent) target += "&ifAbsent=1";
        if (!cond.expectedVersion.empty()) target += "&ifVersion=" + HttpChannel::escape(cond.expectedVersion);
        LocalFile src;
        Status s = src.open(filePath);
        HttpChannel::Result r;
        if (s == Status::Ok) {
            r = http_->put(
                target, size, [&](uint64_t at, char* buf, size_t n) { return src.pread(at, buf, n); },
                cancelled, static_cast<int>(std::min<uint64_t>(120000 + size / 256, 6ull * 3600 * 1000)));
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            commits_.erase(id);
        }
        if (s != Status::Ok) return s;
        if (r.st != Status::Ok || r.status < 200 || r.status >= 300) return httpFailure(r);
        out = toEntry(json::parse(r.body, nullptr, false));
        out.isDir = false;
        out.size = size;
        return Status::Ok;
    }
    json params = {{"path", path}, {"size", size}, {"file", filePath}, {"uploadId", id}};
    if (cond.expectAbsent) params["ifAbsent"] = true;
    if (!cond.expectedVersion.empty()) params["ifVersion"] = cond.expectedVersion;
    // Generous: 2 min plus 256 KiB/s for the data.
    int timeout = static_cast<int>(std::min<uint64_t>(120000 + size / 256, 6ull * 3600 * 1000));
    rpc::CallResult r = peer_.call("remote/upload", params, timeout, cancelled);
    {
        std::lock_guard<std::mutex> g(mu_);
        commits_.erase(id);
    }
    if (!r.ok) return toStatus(r);
    out = toEntry(r.result);
    out.isDir = false;
    out.size = size;
    return Status::Ok;
}

Status HostBackend::mkdir(const std::string& path, RemoteEntry& out) {
    rpc::CallResult r = peer_.call("remote/mkdir", {{"path", path}}, metaTimeoutMs);
    if (!r.ok) return toStatus(r);
    out = toEntry(r.result);
    out.isDir = true;
    return Status::Ok;
}

Status HostBackend::remove(const std::string& path, bool isDir) {
    return toStatus(peer_.call("remote/remove", {{"path", path}, {"isDir", isDir}}, metaTimeoutMs));
}

Status HostBackend::move(const std::string& from, const std::string& to, bool isDir,
                         bool overwrite) {
    return toStatus(peer_.call(
        "remote/move", {{"from", from}, {"to", to}, {"isDir", isDir}, {"overwrite", overwrite}},
        metaTimeoutMs));
}

Status HostBackend::quota(uint64_t& totalBytes, uint64_t& usedBytes) {
    rpc::CallResult r = peer_.call("remote/quota", json::object(), metaTimeoutMs);
    if (!r.ok) return toStatus(r);
    totalBytes = r.result.value("total", uint64_t{0});
    usedBytes = r.result.value("used", uint64_t{0});
    return Status::Ok;
}

}  // namespace panfs
