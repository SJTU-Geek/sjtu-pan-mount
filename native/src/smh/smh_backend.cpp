#include "smh_backend.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <vector>

namespace panfs {

namespace {

// "/a/b" -> "a/b" (the API addresses objects relative to the space root).
std::string rel(const std::string& path) {
    size_t i = 0;
    while (i < path.size() && path[i] == '/') i++;
    return path.substr(i);
}

uint64_t toU64(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end()) return 0;
    if (it->is_number_unsigned()) return it->get<uint64_t>();
    if (it->is_number()) return static_cast<uint64_t>(std::max<double>(0, it->get<double>()));
    if (it->is_string()) return std::strtoull(it->get_ref<const std::string&>().c_str(), nullptr, 10);
    return 0;
}

std::string toStr(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end()) return "";
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<long long>());
    return "";
}

// ISO-8601 ("2024-05-01T12:34:56.000Z", optional offset) -> FILETIME units. 0 on failure.
FileTime parseIsoTime(const std::string& s) {
    int Y, M, D, h, m, sec;
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    // days from civil (Howard Hinnant)
    int y = Y - (M <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = static_cast<unsigned>(y - era * 400);
    unsigned doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
    int64_t secs = days * 86400 + h * 3600 + m * 60 + sec;
    int64_t ms = 0;
    size_t pos = s.find('T');
    pos = s.find_first_of(".Z+-", pos == std::string::npos ? 0 : pos);
    if (pos != std::string::npos && s[pos] == '.') {
        size_t e = pos + 1;
        int digits = 0;
        while (e < s.size() && isdigit(static_cast<unsigned char>(s[e])) && digits < 3) {
            ms = ms * 10 + (s[e] - '0');
            e++;
            digits++;
        }
        for (; digits < 3; digits++) ms *= 10;
        pos = s.find_first_of("Z+-", e);
    }
    if (pos != std::string::npos && (s[pos] == '+' || s[pos] == '-')) {
        int oh = 0, om = 0;
        if (std::sscanf(s.c_str() + pos + 1, "%d:%d", &oh, &om) >= 1)
            secs -= (s[pos] == '+' ? 1 : -1) * (oh * 3600 + om * 60);
    }
    return unixMsToFileTime(secs * 1000 + ms);
}

// Strips quotes and a weak-validator prefix: W/"abc" -> abc
std::string bareEtag(std::string e) {
    if (e.rfind("W/", 0) == 0) e = e.substr(2);
    if (e.size() >= 2 && e.front() == '"' && e.back() == '"') e = e.substr(1, e.size() - 2);
    return e;
}

// The object storage returns the same ETag on (ranged) downloads as the
// listing reports, so it doubles as a content check for every read.
std::string versionOf(const nlohmann::json& j) {
    std::string etag = bareEtag(toStr(j, "eTag"));
    if (!etag.empty()) return "etag:" + etag;
    std::string crc = toStr(j, "crc64");
    if (!crc.empty()) return "crc64:" + crc;
    return "mt:" + toStr(j, "modificationTime") + ":" + toStr(j, "size");
}

bool contains(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

}  // namespace

SmhBackend::SmhBackend(std::string baseUrl) : base_(std::move(baseUrl)) {}

void SmhBackend::logf(const std::string& msg) {
    if (log) log(msg);
}

void SmhBackend::setCredentials(const SmhCredentials& c) {
    {
        std::lock_guard<std::mutex> g(mu_);
        creds_ = c;
        credGen_++;
        presigned_.clear();
    }
    credCv_.notify_all();
}

bool SmhBackend::getCreds(SmhCredentials& out, uint64_t& gen) {
    std::lock_guard<std::mutex> g(mu_);
    out = creds_;
    gen = credGen_;
    return out.valid();
}

bool SmhBackend::waitForNewCreds(uint64_t oldGen) {
    if (onAuthRequired) onAuthRequired();
    std::unique_lock<std::mutex> lk(mu_);
    return credCv_.wait_for(lk, std::chrono::milliseconds(authWaitMs),
                            [&] { return credGen_ != oldGen && creds_.valid(); });
}

Status SmhBackend::mapError(int http, const std::string& code) {
    if (code == "SameNameDirectoryOrFileExists") return Status::Exists;
    if (contains(code, "Quota") || contains(code, "SpaceNotEnough") || contains(code, "Insufficient") ||
        http == 507 || http == 413)
        return Status::QuotaExceeded;
    if (http == 401) return Status::AuthRequired;
    if (http == 403)
        return (contains(code, "Token") || contains(code, "Expired") || contains(code, "Login"))
                   ? Status::AuthRequired
                   : Status::AccessDenied;
    if (http == 404 || contains(code, "NotFound") || contains(code, "NotExist")) return Status::NotFound;
    if (http == 409) return Status::Exists;
    if (http == 429 || http >= 500) return Status::Busy;
    if (contains(code, "InvalidName") || contains(code, "IllegalName") || contains(code, "InvalidPath"))
        return Status::InvalidName;
    if (http == 400) return Status::InvalidParameter;
    return Status::Unknown;
}

SmhBackend::ApiResult SmhBackend::call(const std::string& method, const char* kind,
                                       const std::string& path, const std::vector<Query>& query,
                                       const json* body, bool idempotent) {
    ApiResult r;
    bool authRetried = false;
    std::string payload = body ? body->dump() : "";
    for (int attempt = 0; attempt < 3; attempt++) {
        SmhCredentials c;
        uint64_t gen;
        if (!getCreds(c, gen)) {
            if (authRetried || !waitForNewCreds(gen)) {
                r.st = Status::AuthRequired;
                return r;
            }
            authRetried = true;
            getCreds(c, gen);
        }
        std::string url = base_ + "/api/v1/" + kind + "/" + urlEscape(c.libraryId) + "/" +
                          urlEscape(c.spaceId) + "/" + urlEscapePath(path) + "?";
        for (auto& q : query) url += q.bare ? q.key + "&" : q.key + "=" + urlEscape(q.value) + "&";
        url += "access_token=" + urlEscape(c.accessToken);

        HttpRequest req;
        req.method = method;
        req.url = url;
        if (body) {
            req.headers.push_back({"Content-Type", "application/json"});
            req.body = payload.data();
            req.bodyLen = payload.size();
        }
        HttpResponse resp;
        Status t = http_.request(req, resp);
        if (t != Status::Ok) {
            r.st = t;
            if (idempotent && attempt < 2) {
                Sleep(300 * (attempt + 1));
                continue;
            }
            logf(method + " " + kind + " /" + path + " transport failure: " + statusName(t));
            return r;
        }
        r.http = resp.status;
        r.body = json::parse(resp.body, nullptr, false);
        if (r.body.is_discarded()) r.body = json();
        r.code = r.body.is_object() ? toStr(r.body, "code") : "";
        bool ok = resp.status >= 200 && resp.status < 300;
        // Business failures can also arrive as 2xx with a non-zero "status".
        if (ok && r.body.is_object() && r.body.contains("status") && toU64(r.body, "status") != 0 &&
            !r.code.empty())
            ok = false;
        if (ok) {
            r.st = Status::Ok;
            return r;
        }
        r.st = mapError(resp.status, r.code);
        if (r.st == Status::AuthRequired && !authRetried) {
            authRetried = true;
            if (waitForNewCreds(gen)) {
                attempt--;
                continue;
            }
            return r;
        }
        if (r.st == Status::Busy && idempotent && attempt < 2) {
            Sleep(500 * (attempt + 1));
            continue;
        }
        if (r.st != Status::NotFound && r.st != Status::Exists)
            logf(method + " " + kind + " /" + path + " -> HTTP " + std::to_string(resp.status) +
                 " code=" + r.code + " => " + statusName(r.st));
        return r;
    }
    return r;
}

RemoteEntry SmhBackend::toEntry(const json& j) {
    RemoteEntry e;
    e.name = toStr(j, "name");
    std::string type = toStr(j, "type");
    e.isDir = type == "dir" || type == "folder";
    e.size = e.isDir ? 0 : toU64(j, "size");
    e.ctime = parseIsoTime(toStr(j, "creationTime"));
    e.mtime = parseIsoTime(toStr(j, "modificationTime"));
    if (!e.mtime) e.mtime = e.ctime ? e.ctime : nowFileTime();
    if (!e.ctime) e.ctime = e.mtime;
    if (!e.isDir) e.version = versionOf(j);
    return e;
}

Status SmhBackend::list(const std::string& dir, std::vector<RemoteEntry>& out) {
    out.clear();
    const int pageSize = 200;
    for (int page = 1;; page++) {
        ApiResult r = call("GET", "directory", rel(dir),
                           {{"page", std::to_string(page)},
                            {"page_size", std::to_string(pageSize)},
                            {"order_by", "name"},
                            {"order_by_type", "asc"}},
                           nullptr, true);
        if (r.st != Status::Ok) return r.st;
        if (!r.body.is_object()) return Status::Unknown;
        auto it = r.body.find("contents");
        size_t got = 0;
        if (it != r.body.end() && it->is_array()) {
            for (auto& item : *it) {
                if (!item.is_object()) continue;
                RemoteEntry e = toEntry(item);
                if (!e.name.empty()) out.push_back(std::move(e));
                got++;
            }
        }
        uint64_t total = toU64(r.body, "totalNum");
        if (got == 0 || out.size() >= total || got < static_cast<size_t>(pageSize)) break;
        if (page > 5000) return Status::Unknown;  // 1M entries: something is off
    }
    return Status::Ok;
}

Status SmhBackend::stat(const std::string& path, RemoteEntry& out) {
    ApiResult r = call("GET", "directory", rel(path), {{"info", "", true}}, nullptr, true);
    if (r.st != Status::Ok) return r.st;
    if (!r.body.is_object()) return Status::Unknown;
    out = toEntry(r.body);
    if (out.name.empty()) out.name = baseName(path);
    return Status::Ok;
}

Status SmhBackend::read(const std::string& path, const std::string& version, uint64_t off,
                        size_t len, char* buf) {
    std::string range = "bytes=" + std::to_string(off) + "-" + std::to_string(off + len - 1);
    auto validate = [&](const HttpResponse& resp) -> Status {
        if (resp.sinkOverflow) {
            logf("read /" + rel(path) + ": server ignored the Range header");
            return Status::Unknown;
        }
        if (resp.sinkLen != len) return Status::Conflict;  // object is shorter than we believed
        if (verifyReads && version.rfind("etag:", 0) == 0) {
            auto it = resp.headers.find("etag");
            if (it != resp.headers.end() && !it->second.empty() &&
                bareEtag(it->second) != version.substr(5))
                return Status::Conflict;  // content changed since the listing
        }
        if (verifyReads && version.rfind("crc64:", 0) == 0) {
            auto it = resp.headers.find("x-cos-hash-crc64ecma");
            if (it != resp.headers.end() && !it->second.empty() &&
                it->second != version.substr(6))
                return Status::Conflict;  // content changed since the listing
        }
        return Status::Ok;
    };

    bool authRetried = false;
    Status last = Status::Unknown;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt) Sleep(300 * attempt);
        std::string url;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = presigned_.find(path);
            if (it != presigned_.end()) {
                if (it->second.version == version && GetTickCount64() - it->second.at < 45000)
                    url = it->second.url;
                else
                    presigned_.erase(it);
            }
        }
        if (url.empty()) {
            SmhCredentials c;
            uint64_t gen;
            if (!getCreds(c, gen)) {
                if (authRetried || !waitForNewCreds(gen)) return Status::AuthRequired;
                authRetried = true;
                getCreds(c, gen);
            }
            HttpRequest req;
            req.url = base_ + "/api/v1/file/" + urlEscape(c.libraryId) + "/" + urlEscape(c.spaceId) +
                      "/" + urlEscapePath(rel(path)) + "?access_token=" + urlEscape(c.accessToken);
            req.headers.push_back({"Range", range});
            req.followRedirects = false;  // follow by hand so the Range header is kept for sure
            req.sink = buf;
            req.sinkCap = len;
            HttpResponse resp;
            last = http_.request(req, resp);
            if (last != Status::Ok) continue;
            if (resp.status >= 300 && resp.status < 400) {
                auto loc = resp.headers.find("location");
                if (loc == resp.headers.end() || loc->second.empty()) return Status::Unknown;
                url = loc->second;
                if (url.rfind("http", 0) != 0) url = base_ + url;
                std::lock_guard<std::mutex> g(mu_);
                if (presigned_.size() > 256) presigned_.clear();
                presigned_[path] = Presigned{url, version, GetTickCount64()};
            } else if (resp.status >= 200 && resp.status < 300) {
                return validate(resp);  // served directly
            } else {
                json body = json::parse(resp.body, nullptr, false);
                std::string code = body.is_object() ? toStr(body, "code") : "";
                last = resp.status == 416 ? Status::Conflict : mapError(resp.status, code);
                if (last == Status::AuthRequired && !authRetried) {
                    authRetried = true;
                    if (waitForNewCreds(gen)) {
                        attempt--;
                        continue;
                    }
                    return last;
                }
                if (last == Status::Busy) continue;
                if (last != Status::NotFound)
                    logf("read /" + rel(path) + " -> HTTP " + std::to_string(resp.status) +
                         " code=" + code);
                return last;
            }
        }
        HttpRequest req;
        req.url = url;
        req.headers.push_back({"Range", range});
        req.sink = buf;
        req.sinkCap = len;
        req.timeoutMs = 60000;
        HttpResponse resp;
        last = http_.request(req, resp);
        if (last != Status::Ok) continue;
        if (resp.status >= 200 && resp.status < 300) return validate(resp);
        {
            std::lock_guard<std::mutex> g(mu_);
            presigned_.erase(path);  // signature expired or object replaced
        }
        if (resp.status == 416) return Status::Conflict;
        last = resp.status >= 500 ? Status::Busy
                                  : (resp.status == 404 ? Status::NotFound : Status::Unknown);
        if (resp.status == 403 || resp.status == 404 || resp.status >= 500) continue;
        logf("read /" + rel(path) + " storage -> HTTP " + std::to_string(resp.status));
        return last;
    }
    return last;
}

Status SmhBackend::putPart(const json& ctx, const std::string& target, uint64_t part,
                           const std::vector<char>& data) {
    // Global cap across concurrent file uploads.
    {
        std::unique_lock<std::mutex> lk(partMu_);
        partCv_.wait(lk, [&] { return partsInFlight_ < kMaxPartsInFlight; });
        partsInFlight_++;
    }
    struct Release {
        SmhBackend* self;
        ~Release() {
            {
                std::lock_guard<std::mutex> g(self->partMu_);
                self->partsInFlight_--;
            }
            self->partCv_.notify_one();
        }
    } release{this};

    std::string key = std::to_string(part);
    HttpRequest req;
    req.method = "PUT";
    req.url = "https://" + toStr(ctx, "domain") + toStr(ctx, "path") +
              "?uploadId=" + urlEscape(toStr(ctx, "uploadId")) + "&partNumber=" + key;
    const json& ph = ctx["parts"][key];
    if (ph.is_object() && ph.contains("headers") && ph["headers"].is_object()) {
        for (auto& [k, v] : ph["headers"].items()) {
            std::string lk = k;
            std::transform(lk.begin(), lk.end(), lk.begin(),
                           [](unsigned char ch) { return static_cast<char>(tolower(ch)); });
            if (lk == "host" || lk == "content-length" || !v.is_string()) continue;
            req.headers.push_back({k, v.get<std::string>()});
        }
    }
    req.body = data.data();
    req.bodyLen = data.size();
    req.timeoutMs = 120000;
    HttpResponse resp;
    Status s = http_.request(req, resp);
    if (s != Status::Ok) return s;
    if (resp.status >= 200 && resp.status < 300) return Status::Ok;
    logf("upload part " + key + " of /" + target + " -> HTTP " + std::to_string(resp.status));
    return resp.status >= 500 ? Status::Busy : Status::Unknown;
}

Status SmhBackend::upload(const std::string& path, uint64_t size, const Reader& reader,
                          const UploadCondition& cond, RemoteEntry& out) {
    std::string target = rel(path);
    const char* strategy = cond.expectAbsent ? "ask" : "overwrite";

    if (!cond.expectedVersion.empty()) {
        // Not atomic with the upload, but it narrows the lost-update window from
        // "since we downloaded" to the duration of this upload.
        RemoteEntry cur;
        Status s = stat(path, cur);
        if (s == Status::NotFound) return Status::Conflict;
        if (s != Status::Ok) return s;
        if (cur.isDir || cur.version != cond.expectedVersion) return Status::Conflict;
    }

    uint64_t parts = std::max<uint64_t>(1, (size + kChunk - 1) / kChunk);
    auto rangeBody = [](uint64_t from, uint64_t to) {
        nlohmann::json arr = nlohmann::json::array();
        for (uint64_t i = from; i <= to && arr.size() < 50; i++) arr.push_back(i);
        return nlohmann::json{{"partNumberRange", arr}};
    };

    json startBody = rangeBody(1, parts);
    ApiResult start = call("POST", "file", target,
                           {{"multipart", "", true}, {"conflict_resolution_strategy", strategy}},
                           &startBody, false);
    if (start.st == Status::Exists) return cond.expectAbsent ? Status::Conflict : Status::Exists;
    if (start.st == Status::NotFound) return Status::PathNotFound;  // parent folder is gone
    if (start.st != Status::Ok) return start.st;
    std::string confirmKey = toStr(start.body, "confirmKey");
    if (confirmKey.empty()) return Status::Unknown;

    // The start reply already carries presigned requests for the first 50 parts.
    json ctx = start.body;  // {domain, path, uploadId, expiration, parts{"n":{headers}}}
    auto covered = [&](uint64_t from, uint64_t to) {
        if (!ctx.is_object() || !ctx.contains("parts") || !ctx["parts"].is_object()) return false;
        FileTime exp = parseIsoTime(toStr(ctx, "expiration"));
        if (exp == 0 || exp < nowFileTime() + 60ull * 10000000ull) return false;
        for (uint64_t p = from; p <= to; p++)
            if (!ctx["parts"].contains(std::to_string(p))) return false;
        return true;
    };
    auto renew = [&](uint64_t from) -> Status {
        json body = rangeBody(from, parts);
        ApiResult rn = call("POST", "file", confirmKey, {{"renew", "", true}}, &body, true);
        if (rn.st != Status::Ok) return rn.st;
        ctx = rn.body;
        return Status::Ok;
    };

    // Parts go up in batches of kPartParallel concurrent PUTs: one stream
    // reaches ~17 MB/s against the campus object storage, four reach ~55 MB/s.
    std::vector<std::vector<char>> bufs(kPartParallel);
    for (uint64_t first = 1; first <= parts; first += kPartParallel) {
        uint64_t last = std::min<uint64_t>(parts, first + kPartParallel - 1);
        for (uint64_t p = first; p <= last; p++) {
            uint64_t off = (p - 1) * kChunk;
            size_t len = static_cast<size_t>(std::min<uint64_t>(kChunk, size - off));
            auto& b = bufs[p - first];
            b.resize(len);
            Status s = reader(off, b.data(), len);
            if (s != Status::Ok) return s;
        }
        std::vector<uint64_t> todo;
        for (uint64_t p = first; p <= last; p++) todo.push_back(p);
        for (int attempt = 0; !todo.empty(); attempt++) {
            if (attempt > 0) {
                if (attempt > 2) return Status::Busy;
                Sleep(500 * attempt);
                if (Status s = reader(0, nullptr, 0); s != Status::Ok) return s;  // cancelled?
            }
            if (attempt > 0 || !covered(first, last)) {
                Status s = renew(first);
                if (s != Status::Ok) return s;
                if (!covered(first, last)) return Status::Unknown;
            }
            std::vector<std::future<Status>> running;
            for (uint64_t p : todo)
                running.push_back(std::async(std::launch::async, [&, p] {
                    return putPart(ctx, target, p, bufs[p - first]);
                }));
            std::vector<uint64_t> failed;
            Status lastErr = Status::Ok;
            for (size_t i = 0; i < todo.size(); i++) {
                Status s = running[i].get();
                if (s != Status::Ok) {
                    failed.push_back(todo[i]);
                    lastErr = s;
                }
            }
            todo.swap(failed);
            if (!todo.empty() && attempt == 2) return lastErr;
        }
    }

    // Last cancellation point: after this the object becomes visible remotely.
    if (Status s = reader(0, nullptr, 0); s != Status::Ok) return s;

    ApiResult done = call("POST", "file", confirmKey,
                          {{"confirm", "", true}, {"conflict_resolution_strategy", strategy}},
                          nullptr, false);
    if (done.st == Status::Exists) return cond.expectAbsent ? Status::Conflict : Status::Exists;
    if (done.st != Status::Ok) return done.st;
    out = toEntry(done.body);
    out.isDir = false;
    if (out.name.empty()) out.name = baseName(path);
    out.size = size;
    if (out.version.empty() || out.version.rfind("mt::", 0) == 0) out.version = versionOf(done.body);
    {
        std::lock_guard<std::mutex> g(mu_);
        presigned_.erase(path);
    }
    return Status::Ok;
}

Status SmhBackend::mkdir(const std::string& path, RemoteEntry& out) {
    ApiResult r = call("PUT", "directory", rel(path), {{"conflict_resolution_strategy", "ask"}},
                       nullptr, false);
    if (r.st == Status::NotFound) return Status::PathNotFound;
    if (r.st != Status::Ok) return r.st;
    out = RemoteEntry{};
    out.name = baseName(path);
    out.isDir = true;
    if (r.body.is_object()) {
        out.ctime = parseIsoTime(toStr(r.body, "creationTime"));
        out.mtime = parseIsoTime(toStr(r.body, "modificationTime"));
    }
    return Status::Ok;
}

Status SmhBackend::remove(const std::string& path, bool isDir) {
    // permanent=0: goes to the recycle bin, so a mistaken delete is recoverable.
    ApiResult r = call("DELETE", isDir ? "directory" : "file", rel(path), {{"permanent", "0"}},
                       nullptr, false);
    {
        std::lock_guard<std::mutex> g(mu_);
        presigned_.erase(path);
    }
    return r.st;
}

Status SmhBackend::moveOnce(const std::string& from, const std::string& to, bool isDir,
                            bool overwrite) {
    json body = {{"from", rel(from)}};
    ApiResult r = call("PUT", isDir ? "directory" : "file", rel(to),
                       {{"conflict_resolution_strategy", overwrite ? "overwrite" : "ask"}}, &body,
                       false);
    return r.st;
}

Status SmhBackend::move(const std::string& from, const std::string& to, bool isDir,
                        bool overwrite) {
    Status s = moveOnce(from, to, isDir, overwrite);
    if (s == Status::Exists && !overwrite && from != to && lowerKey(from) == lowerKey(to)) {
        // Case-only rename on a case-insensitive server: go through a temporary name.
        char tag[32];
        std::snprintf(tag, sizeof tag, ".panfs-rename-%llx",
                      static_cast<unsigned long long>(nowFileTime()));
        std::string tmp = from + tag;
        s = moveOnce(from, tmp, isDir, false);
        if (s != Status::Ok) return s;
        s = moveOnce(tmp, to, isDir, false);
        if (s != Status::Ok) moveOnce(tmp, from, isDir, false);  // best-effort rollback
    }
    std::lock_guard<std::mutex> g(mu_);
    presigned_.erase(from);
    presigned_.erase(to);
    return s;
}

Status SmhBackend::quota(uint64_t& totalBytes, uint64_t& usedBytes) {
    SmhCredentials c;
    uint64_t gen;
    getCreds(c, gen);
    if (c.userToken.empty()) return Status::AuthRequired;
    HttpRequest req;
    req.url = base_ + "/user/v1/space/1?user_token=" + urlEscape(c.userToken);
    HttpResponse resp;
    Status s = http_.request(req, resp);
    if (s != Status::Ok) return s;
    json body = json::parse(resp.body, nullptr, false);
    if (resp.status < 200 || resp.status >= 300 || !body.is_object())
        return mapError(resp.status, body.is_object() ? toStr(body, "code") : "");
    uint64_t capacity = toU64(body, "capacity"), avail = toU64(body, "availableSpace");
    totalBytes = capacity;
    usedBytes = capacity > avail ? capacity - avail : toU64(body, "size");
    return Status::Ok;
}

}  // namespace panfs
