#include "mem_backend.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

namespace panfs {

MemBackend::MemBackend() {
    Obj root;
    root.isDir = true;
    root.ctime = root.mtime = nowFileTime();
    objs_["/"] = root;
}

Status MemBackend::fault(const std::string& op) {
    auto it = faults_.find(op);
    if (it == faults_.end()) return Status::Ok;
    Status s = it->second.s;
    if (it->second.times > 0 && --it->second.times == 0) faults_.erase(it);
    return s;
}

void MemBackend::failNext(const std::string& op, Status s, int times) {
    std::lock_guard<std::mutex> g(mu_);
    faults_[op] = Fault{s, times};
}

void MemBackend::clearFailures() {
    std::lock_guard<std::mutex> g(mu_);
    faults_.clear();
}

RemoteEntry MemBackend::entryOf(const std::string& path, const Obj& o) const {
    RemoteEntry e;
    e.name = baseName(path);
    e.isDir = o.isDir;
    e.size = o.data.size();
    e.ctime = o.ctime;
    e.mtime = o.mtime;
    e.version = "v" + std::to_string(o.ver);
    return e;
}

Status MemBackend::listPage(const std::string& dir, int page, std::vector<RemoteEntry>& out,
                            bool& more, uint64_t& total) {
    more = false;
    total = 0;
    size_t size = static_cast<size_t>(std::max(0, listPageSize.load()));
    if (size == 0) return IBackend::listPage(dir, page, out, more, total);
    std::vector<RemoteEntry> all;
    Status s = list(dir, all);  // sorted by path: pages are stable
    out.clear();
    if (s != Status::Ok) return s;
    size_t from = static_cast<size_t>(page - 1) * size;
    for (size_t i = from; i < all.size() && i < from + size; i++) out.push_back(all[i]);
    more = from + size < all.size();
    total = all.size();
    return Status::Ok;
}

Status MemBackend::list(const std::string& dir, std::vector<RemoteEntry>& out) {
    if (int d = listDelayMs.load(); d > 0) std::this_thread::sleep_for(std::chrono::milliseconds(d));
    {
        std::lock_guard<std::mutex> g(mu_);
        listCalls++;
        listCallsByDir_[dir]++;
        if (Status s = fault("list"); s != Status::Ok) return s;
        auto it = objs_.find(dir);
        if (it == objs_.end() || !it->second.isDir) return Status::NotFound;
        out.clear();
        for (auto& [p, o] : objs_)
            if (p != "/" && parentPath(p) == dir) out.push_back(entryOf(p, o));
    }
    if (int d = listReplyDelayMs.load(); d > 0) std::this_thread::sleep_for(std::chrono::milliseconds(d));
    return Status::Ok;
}

Status MemBackend::read(const std::string& path, const std::string& version, uint64_t off,
                        size_t len, char* buf) {
    if (int d = readDelayMs.load(); d > 0) std::this_thread::sleep_for(std::chrono::milliseconds(d));
    std::lock_guard<std::mutex> g(mu_);
    readCalls++;
    if (Status s = fault("read"); s != Status::Ok) return s;
    auto it = objs_.find(path);
    if (it == objs_.end() || it->second.isDir) return Status::NotFound;
    if (!version.empty() && version != "v" + std::to_string(it->second.ver)) return Status::Conflict;
    if (off + len > it->second.data.size()) return Status::Conflict;
    memcpy(buf, it->second.data.data() + off, len);
    readBytes += len;
    return Status::Ok;
}

Status MemBackend::copyRange(const std::string& path, const std::string& version, uint64_t off,
                             size_t len, char* buf) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = objs_.find(path);
    if (it == objs_.end() || it->second.isDir) return Status::Conflict;
    if (version != "v" + std::to_string(it->second.ver)) return Status::Conflict;
    if (off + len > it->second.data.size()) return Status::Conflict;
    memcpy(buf, it->second.data.data() + off, len);
    return Status::Ok;
}

Status MemBackend::upload(const std::string& path, uint64_t size, const Reader& reader,
                          const UploadCondition& cond, RemoteEntry& out) {
    {
        std::lock_guard<std::mutex> g(mu_);
        uploadCalls++;
        if (Status s = fault("upload"); s != Status::Ok) return s;
        auto parent = objs_.find(parentPath(path));
        if (parent == objs_.end() || !parent->second.isDir) return Status::PathNotFound;
        auto it = objs_.find(path);
        if (it != objs_.end()) {
            if (it->second.isDir) return Status::Exists;
            if (cond.expectAbsent) return Status::Conflict;
            if (!cond.expectedVersion.empty() &&
                cond.expectedVersion != "v" + std::to_string(it->second.ver))
                return Status::Conflict;
        } else if (!cond.expectedVersion.empty()) {
            return Status::Conflict;
        }
    }
    // Pull the data without holding the lock (the reader may call back into read()).
    struct Active {
        MemBackend* b;
        explicit Active(MemBackend* self) : b(self) {
            int now = ++b->activeUploads;
            int seen = b->maxActiveUploads.load();
            while (now > seen && !b->maxActiveUploads.compare_exchange_weak(seen, now)) {
            }
        }
        ~Active() { --b->activeUploads; }
    } active(this);
    std::string data(size, '\0');
    const size_t chunk = 256 * 1024;
    for (uint64_t off = 0; off < size; off += chunk) {
        size_t n = static_cast<size_t>(std::min<uint64_t>(chunk, size - off));
        if (int d = uploadChunkDelayMs.load(); d > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(d));
        Status s = reader(off, data.data() + off, n);
        if (s != Status::Ok) return s;
    }
    if (size == 0) {
        Status s = reader(0, nullptr, 0);
        if (s != Status::Ok) return s;
    }
    std::lock_guard<std::mutex> g(mu_);
    Obj& o = objs_[path];
    if (o.ctime == 0) o.ctime = nowFileTime();
    o.isDir = false;
    o.data = std::move(data);
    o.ver = nextVer_++;
    o.mtime = nowFileTime();
    out = entryOf(path, o);
    return Status::Ok;
}

Status MemBackend::commitData(const std::string& path, const std::string& data,
                              const UploadCondition& cond, RemoteEntry& out) {
    std::lock_guard<std::mutex> g(mu_);
    uploadCalls++;
    if (Status s = fault("upload"); s != Status::Ok) return s;
    auto parent = objs_.find(parentPath(path));
    if (parent == objs_.end() || !parent->second.isDir) return Status::PathNotFound;
    auto it = objs_.find(path);
    if (it != objs_.end()) {
        if (it->second.isDir) return Status::Exists;
        if (cond.expectAbsent) return Status::Conflict;
        if (!cond.expectedVersion.empty() &&
            cond.expectedVersion != "v" + std::to_string(it->second.ver))
            return Status::Conflict;
    } else if (!cond.expectedVersion.empty()) {
        return Status::Conflict;
    }
    Obj& o = objs_[path];
    if (o.ctime == 0) o.ctime = nowFileTime();
    o.isDir = false;
    o.data = data;
    o.ver = nextVer_++;
    o.mtime = nowFileTime();
    out = entryOf(path, o);
    return Status::Ok;
}

Status MemBackend::copyFile(const std::string& from, const std::string& fromVersion,
                            const std::string& to, const UploadCondition& cond, RemoteEntry& out) {
    std::string data;
    {
        std::lock_guard<std::mutex> g(mu_);
        copyCalls++;
        if (Status s = fault("copy"); s != Status::Ok) return s;
        auto src = objs_.find(from);
        if (src == objs_.end() || src->second.isDir ||
            fromVersion != "v" + std::to_string(src->second.ver))
            return Status::Conflict;
        data = src->second.data;
    }
    Status s = commitData(to, data, cond, out);
    uploadCalls--;  // a copy, not an upload
    if (s == Status::Conflict) {
        // Like the host: a target that already holds the source's content
        // (an earlier copy whose answer was lost) counts as copied.
        std::lock_guard<std::mutex> g(mu_);
        auto it = objs_.find(to);
        if (it != objs_.end() && !it->second.isDir && it->second.data == data) {
            out = entryOf(to, it->second);
            return Status::Ok;
        }
    }
    if (s == Status::Ok && copyDropReplies > 0) {
        copyDropReplies--;
        return Status::Timeout;
    }
    return s;
}

Status MemBackend::checkTargetLocked(const std::string& path, const UploadCondition& cond) {
    auto parent = objs_.find(parentPath(path));
    if (parent == objs_.end() || !parent->second.isDir) return Status::PathNotFound;
    auto it = objs_.find(path);
    if (it != objs_.end()) {
        if (it->second.isDir) return Status::Exists;
        if (cond.expectAbsent) return Status::Conflict;
        if (!cond.expectedVersion.empty() &&
            cond.expectedVersion != "v" + std::to_string(it->second.ver))
            return Status::Conflict;
    } else if (!cond.expectedVersion.empty()) {
        return Status::Conflict;
    }
    return Status::Ok;
}

Status MemBackend::streamOpen(const std::string& path, const std::string& file, uint64_t,
                              const UploadCondition& cond, std::string& streamId) {
    std::lock_guard<std::mutex> g(mu_);
    streamOpens++;
    if (Status s = fault("streamOpen"); s != Status::Ok) return s;
    if (Status s = checkTargetLocked(path, cond); s != Status::Ok) return s;
    streamId = "s" + std::to_string(nextStream_++);
    streams_[streamId] = Stream{path, file, cond, {}};
    return Status::Ok;
}

Status MemBackend::streamPart(const std::string& streamId, int part, uint64_t off, uint64_t len) {
    struct Active {
        MemBackend* b;
        explicit Active(MemBackend* self) : b(self) {
            int now = ++b->streamPartsActive;
            int seen = b->maxStreamPartsActive.load();
            while (now > seen && !b->maxStreamPartsActive.compare_exchange_weak(seen, now)) {
            }
        }
        ~Active() { --b->streamPartsActive; }
    } active(this);
    std::string file;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (Status s = fault("streamPart"); s != Status::Ok) return s;
        auto it = streams_.find(streamId);
        if (it == streams_.end()) return Status::Cancelled;
        file = it->second.file;
    }
    if (int d = streamPartDelayMs.load(); d > 0) std::this_thread::sleep_for(std::chrono::milliseconds(d));
    // Like a host: read the part from the cache file.
    std::string data(len, '\0');
    std::ifstream in(std::filesystem::path(std::u8string(file.begin(), file.end())), std::ios::binary);
    in.seekg(static_cast<std::streamoff>(off));
    in.read(data.data(), static_cast<std::streamsize>(len));
    if (static_cast<uint64_t>(in.gcount()) != len) return Status::IoError;
    std::lock_guard<std::mutex> g(mu_);
    auto it = streams_.find(streamId);
    if (it == streams_.end()) return Status::Cancelled;
    it->second.parts[part] = std::move(data);
    streamParts++;
    return Status::Ok;
}

Status MemBackend::streamFinish(const std::string& streamId, uint64_t size, RemoteEntry& out) {
    std::string data;
    UploadCondition cond;
    std::string path;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (Status s = fault("streamFinish"); s != Status::Ok) return s;
        auto it = streams_.find(streamId);
        if (it == streams_.end()) return Status::Cancelled;
        int expect = 1;
        for (auto& [n, d] : it->second.parts) {
            if (n != expect++) return Status::InvalidParameter;  // a part is missing
            data += d;
        }
        path = it->second.path;
        cond = it->second.cond;
        streams_.erase(it);
        streamFinishes++;
    }
    if (data.size() != size) return Status::InvalidParameter;
    return commitData(path, data, cond, out);
}

void MemBackend::streamAbort(const std::string& streamId) {
    std::lock_guard<std::mutex> g(mu_);
    if (streams_.erase(streamId)) streamAborts++;
}

int MemBackend::listCallsFor(const std::string& dir) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = listCallsByDir_.find(dir);
    return it == listCallsByDir_.end() ? 0 : it->second;
}

size_t MemBackend::openStreams() {
    std::lock_guard<std::mutex> g(mu_);
    return streams_.size();
}

Status MemBackend::mkdir(const std::string& path, RemoteEntry& out) {
    std::lock_guard<std::mutex> g(mu_);
    if (Status s = fault("mkdir"); s != Status::Ok) return s;
    auto parent = objs_.find(parentPath(path));
    if (parent == objs_.end() || !parent->second.isDir) return Status::PathNotFound;
    if (objs_.count(path)) return Status::Exists;
    Obj o;
    o.isDir = true;
    o.ver = nextVer_++;
    o.ctime = o.mtime = nowFileTime();
    objs_[path] = o;
    out = entryOf(path, o);
    return Status::Ok;
}

Status MemBackend::remove(const std::string& path, bool isDir) {
    std::lock_guard<std::mutex> g(mu_);
    removeCalls++;
    if (Status s = fault("remove"); s != Status::Ok) return s;
    auto it = objs_.find(path);
    if (it == objs_.end() || it->second.isDir != isDir) return Status::NotFound;
    std::string prefix = path + "/";
    for (auto i = objs_.begin(); i != objs_.end();) {
        if (i->first == path || i->first.compare(0, prefix.size(), prefix) == 0) i = objs_.erase(i);
        else ++i;
    }
    return Status::Ok;
}

Status MemBackend::move(const std::string& from, const std::string& to, bool isDir,
                        bool overwrite) {
    std::lock_guard<std::mutex> g(mu_);
    moveCalls++;
    if (Status s = fault("move"); s != Status::Ok) return s;
    auto it = objs_.find(from);
    if (it == objs_.end() || it->second.isDir != isDir) return Status::NotFound;
    auto parent = objs_.find(parentPath(to));
    if (parent == objs_.end() || !parent->second.isDir) return Status::PathNotFound;
    // Case-only renames address the same object on a case-insensitive remote.
    if (objs_.count(to) && lowerKey(from) != lowerKey(to)) {
        if (!overwrite) return Status::Exists;
        objs_.erase(to);
    }
    std::map<std::string, Obj> moved;
    std::string prefix = from + "/";
    for (auto i = objs_.begin(); i != objs_.end();) {
        if (i->first == from) {
            moved[to] = i->second;
            i = objs_.erase(i);
        } else if (i->first.compare(0, prefix.size(), prefix) == 0) {
            moved[to + "/" + i->first.substr(prefix.size())] = i->second;
            i = objs_.erase(i);
        } else {
            ++i;
        }
    }
    for (auto& [p, o] : moved) objs_[p] = o;
    return Status::Ok;
}

Status MemBackend::quota(uint64_t& totalBytes, uint64_t& usedBytes) {
    std::lock_guard<std::mutex> g(mu_);
    if (Status s = fault("quota"); s != Status::Ok) return s;
    totalBytes = quotaTotal;
    usedBytes = 0;
    for (auto& [p, o] : objs_) usedBytes += o.data.size();
    return Status::Ok;
}

void MemBackend::put(const std::string& path, const std::string& data) {
    std::lock_guard<std::mutex> g(mu_);
    Obj& o = objs_[path];
    if (o.ctime == 0) o.ctime = nowFileTime();
    o.isDir = false;
    o.data = data;
    o.ver = nextVer_++;
    o.mtime = nowFileTime();
}

void MemBackend::putDir(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    Obj& o = objs_[path];
    o.isDir = true;
    o.ver = nextVer_++;
    o.ctime = o.mtime = nowFileTime();
}

bool MemBackend::exists(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    return objs_.count(path) > 0;
}

bool MemBackend::get(const std::string& path, std::string& data) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = objs_.find(path);
    if (it == objs_.end() || it->second.isDir) return false;
    data = it->second.data;
    return true;
}

void MemBackend::erase(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    objs_.erase(path);
}

std::vector<std::string> MemBackend::paths() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> out;
    for (auto& [p, o] : objs_) out.push_back(p);
    return out;
}

}  // namespace panfs
