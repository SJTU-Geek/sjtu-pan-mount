#include "vfs.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "../../third_party/nlohmann/json.hpp"

namespace panfs {

using json = nlohmann::json;
namespace fs = std::filesystem;

struct Node : std::enable_shared_from_this<Node> {
    using Clock = std::chrono::steady_clock;

    // ---- identity / tree (guarded by Vfs::mu_) ----
    uint64_t id = 0;
    std::string name;
    bool isDir = false;
    Node* parent = nullptr;          // null for the root and for detached nodes
    std::string detachedPath;        // last known path once detached
    std::map<std::string, NodePtr> children;

    // ---- metadata (guarded by Vfs::mu_) ----
    uint64_t size = 0;
    FileTime ctime = 0;
    FileTime mtime = 0;
    std::string version;             // remote version our cached data is based on
    bool onRemote = false;           // an object exists at this path remotely
    bool dirty = false;              // local content not yet uploaded
    bool deleted = false;            // detached from the tree
    bool stale = false;              // remote content changed; cache must be reset
    uint64_t gen = 0;                // bumped on every content modification
    Clock::time_point lastMod{};     // last content modification
    uint64_t journaledGen = 0;       // gen / path last written to the journal
    std::string journaledPath;
    uint32_t attrs = 0;              // session-only, see FileInfo
    bool hasAttrs = false;
    uint64_t alloc = 0;
    int opens = 0;
    std::string cacheId;             // name of the local cache file ("" = none)

    // ---- directory listing state (guarded by Vfs::mu_) ----
    bool listed = false;
    bool partial = false;            // first listing still coming in (or broke off)
    Clock::time_point listedAt{};
    uint64_t mutSeq = 0;             // bumped on every local change of children
    std::shared_ptr<ListJob> listJob;  // listing in flight
    Status listStatus = Status::Ok;  // of the last listing job

    // ---- upload state (guarded by Vfs::mu_) ----
    bool streamable = false;         // its content is only what is written here: may stream
    uint64_t streamFill = 0;         // bytes written in order from the start
    std::shared_ptr<UploadStream> stream;
    int writers = 0;                 // handles with write access, not cleaned up yet
    bool finishNow = false;          // last writer gone: upload without the open-file hold
    bool uploading = false;
    bool announced = false;          // uploadQueued emitted for the current queue entry
    std::atomic<bool> cancelUpload{false};
    Clock::time_point uploadDue{};
    int failures = 0;

    // ---- data plane (guarded by io) ----
    std::mutex io;
    LocalFile file;
    std::vector<bool> valid;         // per-block: local file holds the block
    // per-block: written locally since `version` (the remote content this node
    // is based on). Unchanged ranges below hydrateLimit equal that version, so
    // an upload can let the host reuse them instead of fetching and resending.
    std::vector<bool> changed;
    // Copy recognition (SJTU-Geek/J-AIDE#85): cloud files this file may be an
    // exact copy of, the byte ranges written so far that equal all of them, and
    // those written while a candidate could not be compared (checked before upload).
    std::vector<CopyCandidate> copyFrom;
    std::map<uint64_t, uint64_t> copyDone, copyPending;  // start -> end, merged
    // Streaming upload (SJTU-Geek/J-AIDE#84): a new or truncated file goes up
    // part by part while it is being written. `filled` (io): ranges written since.
    std::map<uint64_t, uint64_t> filled;
    // Remote bytes below this offset are still meaningful. Blocks that start at
    // or beyond it never need fetching (they are local data or zeros).
    uint64_t hydrateLimit = 0;
    uint64_t lastReadEnd = 0;
    uint32_t readAhead = 0;          // current read-ahead window in blocks
    std::atomic<uint64_t> cachedBytes{0};  // clean local data counted toward cacheLimit
    std::atomic<uint64_t> lastUse{0};      // Vfs::useTick_ at the last open / read / upload
    std::atomic<int64_t> lastUseMs{0};     // ... and when (steady clock), for idle expiry
    bool dropOnClose = false;              // uploaded while open: drop the local copy on close (mu_)
};

// A file uploading part by part while it is written. Guarded by Vfs::mu_.
struct UploadStream {
    std::string id;         // from the backend; empty while being opened
    bool failed = false;    // broken off: the whole-file upload takes over
    bool counted = true;    // in Vfs::activeStreams_
    uint64_t queued = 0;    // [0, queued) handed to the backend as parts
    uint64_t inFlight = 0;  // bytes of parts not answered yet
    int parts = 0;
};

// One listing of a directory: its first page is fetched by the caller of
// ensureListed, further pages by the lister threads. Guarded by Vfs::mu_.
struct ListJob {
    std::string path;           // of the directory when the listing started
    bool refresh = false;       // it had a complete listing before: report differences
    bool firstDone = false;     // page 1 merged (or the listing ended)
    bool done = false;
    Status status = Status::Ok;
    int lastPage = 1;           // highest page queued
    int inFlight = 0;           // pages queued or being fetched
    uint64_t seq = 0;           // the directory's mutSeq when page 1 was asked for
    uint64_t total = 0;         // entries according to page 1 (0 = not told)
    bool moved = false;         // a later page told another total: boundaries shifted
    std::set<std::string> seen;          // keys in the pages so far
    std::set<std::string> goneLocally;   // keys removed here meanwhile: not resurrected
    std::map<std::string, std::weak_ptr<Node>> before;  // children when page 1 came in
};

namespace {

uint64_t blocksFor(uint64_t size) { return (size + Vfs::kBlock - 1) / Vfs::kBlock; }

// Sets of byte ranges [start, end), kept merged.
using RangeSet = std::map<uint64_t, uint64_t>;
void addRange(RangeSet& m, uint64_t s, uint64_t e) {
    auto it = m.upper_bound(s);
    if (it != m.begin() && std::prev(it)->second >= s) {
        --it;
        s = it->first;
        e = std::max(e, it->second);
        it = m.erase(it);
    }
    while (it != m.end() && it->first <= e) {
        e = std::max(e, it->second);
        it = m.erase(it);
    }
    m.emplace(s, e);
}
void truncateRanges(RangeSet& m, uint64_t size) {
    m.erase(m.lower_bound(size), m.end());
    if (!m.empty() && m.rbegin()->second > size) m.rbegin()->second = size;
}
bool coversAll(const RangeSet& m, uint64_t size) {
    return m.size() == 1 && m.begin()->first == 0 && m.begin()->second >= size;
}

fs::path u8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

// Lock files of office suites only mark "open on this machine". They are kept
// in the local view but never uploaded (otherwise other devices would believe
// the document is being edited).
bool isLocalOnlyName(const std::string& name) {
    if (name.rfind("~$", 0) == 0) return true;                                // MS Office
    if (name.rfind(".~lock.", 0) == 0 && !name.empty() && name.back() == '#')  // LibreOffice
        return true;
    return false;
}

// Temporary files of a safe save ("write ~WRL0001.tmp, then rename it over the
// document"): not streamed, else the temporary name would be committed in the
// cloud first and the rename would replace the document without the version
// check of a normal upload.
bool isTempName(const std::string& name) {
    if (!name.empty() && name[0] == '~') return true;
    std::string low = lowerKey(name);
    return low.size() >= 4 && low.compare(low.size() - 4, 4, ".tmp") == 0;
}

bool streamableName(const std::string& name) { return !isLocalOnlyName(name) && !isTempName(name); }

// Antivirus scanners briefly open freshly written files; Windows then refuses
// renames and deletes with a sharing violation. Retry for up to ~2 s.
bool robustRemove(const fs::path& p) {
    for (int i = 0; i < 80; i++) {
        std::error_code ec;
        fs::remove(p, ec);
        if (!ec) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

bool robustRename(const fs::path& from, const fs::path& to) {
    for (int i = 0; i < 80; i++) {
        std::error_code ec;
        fs::rename(from, to, ec);
        if (!ec) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

bool validName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    if (name.size() > 765) return false;  // 255 UTF-16 units can be at most 765 UTF-8 bytes
    for (unsigned char c : name)
        if (c == '/' || c == 0) return false;
    return true;
}

std::string conflictName(const std::string& path) {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    std::string dir = parentPath(path), name = baseName(path);
    auto dot = name.find_last_of('.');
    std::string stem = (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
    std::string ext = (dot == std::string::npos || dot == 0) ? "" : name.substr(dot);
    return joinPath(dir, stem + " (冲突副本 " + stamp + ")" + ext);
}

void collectSubtree(const NodePtr& n, std::vector<NodePtr>& out) {
    out.push_back(n);
    for (auto& [k, c] : n->children) collectSubtree(c, out);
}

bool hasDirty(const Node* n) {
    if (n->dirty || n->uploading) return true;
    for (auto& [k, c] : n->children)
        if (hasDirty(c.get())) return true;
    return false;
}

}  // namespace

Vfs::Vfs(std::shared_ptr<IBackend> backend, VfsOptions opt,
         std::function<void(const Event&)> onEvent)
    : backend_(std::move(backend)), opt_(std::move(opt)), onEvent_(std::move(onEvent)) {
    root_ = std::make_shared<Node>();
    root_->id = 1;
    root_->isDir = true;
    root_->onRemote = true;
    root_->ctime = root_->mtime = nowFileTime();
    char tag[32];
    std::snprintf(tag, sizeof tag, "%llx", static_cast<unsigned long long>(nowFileTime()));
    sessionTag_ = tag;
}

Vfs::~Vfs() { stop(); }

// Never call with mu_ held.
void Vfs::emit(const std::string& type, const std::string& path, const std::string& detail) {
    if (!onEvent_) return;
    Event e{type, path, detail, 0};
    {
        std::lock_guard<std::mutex> g(mu_);
        e.pending = pending_.size();
    }
    onEvent_(e);
}

std::string Vfs::dataPath(const std::string& cacheId) const {
    return opt_.cacheDir + "/data/" + cacheId + ".bin";
}

std::string Vfs::journalPath(const std::string& cacheId) const {
    return opt_.cacheDir + "/journal/" + cacheId + ".json";
}

Status Vfs::start() {
    std::error_code ec;
    fs::create_directories(u8(opt_.cacheDir + "/data"), ec);
    fs::create_directories(u8(opt_.cacheDir + "/journal"), ec);
    if (ec) return Status::IoError;

    // Data files without a journal record are clean cache from an earlier run.
    std::set<std::string> keep;
    for (auto& e : fs::directory_iterator(u8(opt_.cacheDir + "/journal"), ec)) {
        auto ext = e.path().extension().string();
        if (ext == ".json" || ext == ".orphan") keep.insert(e.path().stem().string());
        else if (ext == ".tmp") robustRemove(e.path());  // interrupted write
    }
    for (auto& e : fs::directory_iterator(u8(opt_.cacheDir + "/data"), ec)) {
        if (!keep.count(e.path().stem().string())) {
            std::error_code ec2;
            fs::remove(e.path(), ec2);
        }
    }

    std::lock_guard<std::mutex> g(mu_);
    if (started_) return Status::Ok;
    started_ = true;
    stopping_ = false;
    int nWorkers = std::max(1, opt_.uploadWorkers);
    for (int i = 0; i < nWorkers; i++)
        workers_.emplace_back([this, i] { workerLoop(i == 0); });
    if (opt_.cacheIdleMs > 0) janitor_ = std::thread([this] { janitorLoop(); });
    for (int i = 0; i < std::max(1, opt_.listWorkers); i++)
        listers_.emplace_back([this] { listerLoop(); });
    if (backend_->streamPartSize() > 0)
        for (int i = 0; i < std::max(1, opt_.streamWorkers); i++)
            streamers_.emplace_back([this] { streamLoop(); });
    return Status::Ok;
}

void Vfs::stop() {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!started_) return;
        stopping_ = true;
        for (auto& n : pending_) n->cancelUpload = true;
    }
    workCv_.notify_all();
    janitorCv_.notify_all();
    listWorkCv_.notify_all();
    listDoneCv_.notify_all();
    streamWorkCv_.notify_all();
    streamCv_.notify_all();
    uploadCv_.notify_all();
    for (auto& w : workers_)
        if (w.joinable()) w.join();
    workers_.clear();
    for (auto& w : listers_)
        if (w.joinable()) w.join();
    listers_.clear();
    for (auto& w : streamers_)
        if (w.joinable()) w.join();
    streamers_.clear();
    {
        std::lock_guard<std::mutex> g(mu_);
        listQueue_.clear();
    }
    if (janitor_.joinable()) janitor_.join();
    dropIdleCaches(true);  // nothing clean outlives the mount
    std::lock_guard<std::mutex> g(mu_);
    started_ = false;
}

// ---------------------------------------------------------------- tree ----

std::string Vfs::pathOfLocked(const Node* n) const {
    if (n == root_.get()) return "/";
    if (!n->parent) return n->detachedPath.empty() ? "/" + n->name : n->detachedPath;
    std::vector<const Node*> chain;
    for (const Node* p = n; p && p != root_.get(); p = p->parent) {
        if (!p->parent) {  // detached ancestor
            std::string base = p->detachedPath;
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) base = joinPath(base, (*it)->name);
            return base;
        }
        chain.push_back(p);
    }
    std::string out;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) out += "/" + (*it)->name;
    return out;
}

void Vfs::fillInfoLocked(const Node* n, FileInfo& info) const {
    info.isDir = n->isDir;
    info.size = n->isDir ? 0 : n->size;
    info.ctime = n->ctime;
    info.mtime = n->mtime;
    info.id = n->id;
    info.attrs = n->attrs;
    info.hasAttrs = n->hasAttrs;
    info.alloc = n->isDir ? 0 : n->alloc;
}

// Removes a node (and its subtree) from the tree. Handles stay usable but the
// nodes are marked deleted and remember their last path.
void Vfs::detachLocked(const NodePtr& n) {
    std::string path = pathOfLocked(n.get());
    if (n->parent) {
        auto it = n->parent->children.find(lowerKey(n->name));
        if (it != n->parent->children.end() && it->second == n) n->parent->children.erase(it);
        n->parent->mutSeq++;
        if (n->parent->listJob) n->parent->listJob->goneLocally.insert(lowerKey(n->name));
    }
    std::function<void(const NodePtr&, const std::string&)> mark =
        [&](const NodePtr& x, const std::string& p) {
            x->detachedPath = p;
            x->parent = nullptr;
            x->deleted = true;
            x->cancelUpload = true;
            breakStreamLocked(x.get());
            pending_.erase(x);
            for (auto& [k, c] : x->children) mark(c, joinPath(p, c->name));
            x->children.clear();
        };
    mark(n, path);
    idleCv_.notify_all();
}

void Vfs::mergeEntryLocked(const NodePtr& dir, const RemoteEntry& e, const std::string& key,
                           std::vector<DirChange>* changes) {
    auto report = [&](DirChange::Kind kind, bool isDir) {
        if (changes) changes->push_back({kind, joinPath(pathOfLocked(dir.get()), e.name), isDir});
    };
    auto it = dir->children.find(key);
    if (it != dir->children.end()) {
        NodePtr c = it->second;
        if (c->dirty || c->uploading) return;  // local state wins
        if (c->isDir != e.isDir) {
            if (hasDirty(c.get())) return;
            uint64_t seq = dir->mutSeq;
            detachLocked(c);
            dir->mutSeq = seq;  // a merge is not a local mutation
            report(DirChange::Removed, c->isDir);
        } else {
            c->name = e.name;
            c->onRemote = true;
            if (!c->isDir && (c->version != e.version || c->size != e.size)) {
                c->stale = true;
                c->size = e.size;
                c->mtime = e.mtime;
                c->version = e.version;
                report(DirChange::Modified, false);
            }
            if (c->isDir) c->mtime = e.mtime;
            c->ctime = e.ctime;
            return;
        }
    }
    auto n = std::make_shared<Node>();
    n->id = nextId_++;
    n->name = e.name;
    n->isDir = e.isDir;
    n->parent = dir.get();
    n->size = e.size;
    n->ctime = e.ctime;
    n->mtime = e.mtime;
    n->version = e.version;
    n->onRemote = true;
    dir->children[key] = n;
    report(DirChange::Added, e.isDir);
}

void Vfs::mergeListing(const NodePtr& dir, const std::vector<RemoteEntry>& ents, bool raced,
                       std::vector<DirChange>* changes) {
    auto now = Clock::now();
    if (raced && dir->listed) {
        // A local mutation happened while the listing was in flight; the
        // snapshot may be older than our own change. Keep what we have and
        // retry soon instead of risking a resurrected / vanished entry.
        dir->listedAt = now - std::chrono::milliseconds(opt_.dirTtlMs) +
                        std::chrono::milliseconds(1000);
        return;
    }
    std::set<std::string> seen;
    for (auto& e : ents) {
        if (e.name.empty()) continue;
        std::string key = lowerKey(e.name);
        if (!seen.insert(key).second) continue;  // case-insensitive duplicate: first wins
        mergeEntryLocked(dir, e, key, changes);
    }
    if (!raced) {
        std::vector<NodePtr> gone;
        for (auto& [k, c] : dir->children)
            if (!seen.count(k)) gone.push_back(c);
        for (auto& c : gone) {
            if (hasDirty(c.get())) {
                // Removed remotely while we hold unsaved changes: keep ours,
                // it will be uploaded as a new object.
                if (!c->isDir) c->onRemote = false;
                continue;
            }
            uint64_t seq = dir->mutSeq;
            detachLocked(c);
            dir->mutSeq = seq;  // a merge is not a local mutation
            if (changes)
                changes->push_back({DirChange::Removed, joinPath(pathOfLocked(dir.get()), c->name), c->isDir});
        }
    }
    dir->listed = true;
    dir->partial = false;
    dir->listedAt = now;
}

void Vfs::mergePageLocked(const NodePtr& dir, ListJob& job, const std::vector<RemoteEntry>& ents,
                          std::vector<DirChange>* changes) {
    for (auto& e : ents) {
        if (e.name.empty()) continue;
        std::string key = lowerKey(e.name);
        if (!job.seen.insert(key).second) continue;
        // Deleted or renamed away here after this page was sent: the page is older.
        if (job.goneLocally.count(key)) continue;
        mergeEntryLocked(dir, e, key, changes);
    }
}

// All pages are in: what was listed before and is in none of them is gone.
// Unless the directory changed while the pages came (here or in the cloud):
// entries then shift between pages and one may be in none of them. Remove
// nothing and list again soon.
void Vfs::finishListLocked(const NodePtr& dir, const std::shared_ptr<ListJob>& job,
                           std::vector<DirChange>* changes) {
    bool shifted = job->moved || dir->mutSeq != job->seq;
    for (auto& [key, weak] : job->before) {
        if (shifted) break;
        if (job->seen.count(key)) continue;
        NodePtr c = weak.lock();
        auto it = dir->children.find(key);
        if (!c || it == dir->children.end() || it->second != c) continue;  // changed here meanwhile
        if (hasDirty(c.get())) {
            if (!c->isDir) c->onRemote = false;
            continue;
        }
        uint64_t seq = dir->mutSeq;
        detachLocked(c);
        dir->mutSeq = seq;
        if (changes)
            changes->push_back({DirChange::Removed, joinPath(pathOfLocked(dir.get()), c->name), c->isDir});
    }
    dir->listed = true;
    dir->partial = false;
    dir->listedAt = Clock::now();
    if (shifted)
        dir->listedAt -= std::chrono::milliseconds(opt_.dirTtlMs) - std::chrono::milliseconds(
                             (std::min)(opt_.dirTtlMs, 1000));
    endListLocked(dir, job, Status::Ok);
}

void Vfs::endListLocked(const NodePtr& dir, const std::shared_ptr<ListJob>& job, Status s) {
    job->status = s;
    job->firstDone = job->done = true;
    if (dir->listJob == job) dir->listJob = nullptr;
    dir->listStatus = s;
    if (s != Status::Ok && dir->listed) {
        // Broke off: keep what arrived and list again in a few seconds.
        auto ttl = std::chrono::milliseconds(opt_.dirTtlMs);
        dir->listedAt = Clock::now() - ttl + (std::min)(ttl, std::chrono::milliseconds(3000));
    }
}

Status Vfs::awaitListingLocked(std::unique_lock<std::mutex>& lk, const NodePtr& dir) {
    if (!dir->partial) return Status::Ok;
    // The name may be on a page not fetched yet.
    if (auto job = dir->listJob) listDoneCv_.wait(lk, [&] { return job->done || stopping_; });
    if (stopping_) return Status::Cancelled;
    if (dir->deleted) return Status::NotFound;
    if (!dir->partial) return Status::Ok;
    return dir->listStatus != Status::Ok ? dir->listStatus : Status::Network;  // cannot tell
}

Status Vfs::ensureListed(const NodePtr& dir, bool force) {
    for (int attempt = 0; attempt < 3; attempt++) {
        std::shared_ptr<ListJob> job;
        std::string path;
        uint64_t seq;
        bool refresh;
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (!dir->isDir) return Status::NotDirectory;
            if (dir->deleted) return Status::NotFound;
            if (!force) {
                while (auto running = dir->listJob) {
                    // Being listed: share its first page; the rest follows in the background.
                    listDoneCv_.wait(lk, [&] { return running->firstDone || stopping_; });
                    if (stopping_) return Status::Cancelled;
                    if (dir->deleted) return Status::NotFound;
                    if (dir->listed) return Status::Ok;
                    if (running->status != Status::Ok) return running->status;
                    // Ended without a listing (its caller lists again): wait for that.
                }
                if (dir->listed &&
                    Clock::now() - dir->listedAt < std::chrono::milliseconds(opt_.dirTtlMs))
                    return Status::Ok;
                job = std::make_shared<ListJob>();
                dir->listJob = job;
            }
            path = pathOfLocked(dir.get());
            seq = dir->mutSeq;
            refresh = dir->listed && !dir->partial;
        }
        std::vector<RemoteEntry> ents;
        bool more = false;
        uint64_t total = 0;
        Status s = backend_->listPage(path, 1, ents, more, total);
        std::vector<DirChange> changes;
        Status result = Status::Ok;
        bool retry = false, queued = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (s != Status::Ok) {
                if (job) endListLocked(dir, job, s);
                // Offline, timed out, or waiting for the user to log in again: keep
                // working from the listing we have (new files queue for upload, an
                // existing name still opens) and ask again in a few seconds. Never
                // for a forced listing: those guard deletes and must see the server.
                if (force || !dir->listed || !isTransient(s)) {
                    result = s;
                } else {
                    auto ttl = std::chrono::milliseconds(opt_.dirTtlMs);
                    dir->listedAt = Clock::now() - ttl + (std::min)(ttl, std::chrono::milliseconds(3000));
                }
            } else if (!more) {
                bool raced = dir->mutSeq != seq;
                if (raced && !dir->listed && attempt < 2) retry = true;  // nothing to fall back on
                else mergeListing(dir, ents, raced && attempt < 2, refresh ? &changes : nullptr);
                if (job) endListLocked(dir, job, Status::Ok);
            } else if (!job) {
                // Forced (a delete check): it has entries, which is all that matters.
                ListJob once;
                mergePageLocked(dir, once, ents, refresh ? &changes : nullptr);
            } else if (!dir->deleted) {
                // A large directory: show the first page now, the others follow.
                for (auto& [k, c] : dir->children) job->before[k] = c;
                job->path = path;
                job->refresh = refresh;
                job->seq = seq;
                job->total = total;
                mergePageLocked(dir, *job, ents, refresh ? &changes : nullptr);
                if (!dir->listed) dir->partial = true;
                dir->listed = true;
                dir->listedAt = Clock::now();
                job->firstDone = true;
                uint64_t per = ents.size();
                uint64_t pages = total > per ? (total + per - 1) / per : 2;
                job->lastPage = static_cast<int>((std::min<uint64_t>)(pages, 1u << 20));
                for (int p = 2; p <= job->lastPage; p++) listQueue_.push_back({dir, job, p});
                job->inFlight = job->lastPage - 1;
                queued = true;
            } else {
                endListLocked(dir, job, Status::NotFound);
                result = Status::NotFound;
            }
        }
        listDoneCv_.notify_all();
        if (queued) listWorkCv_.notify_all();
        notifyChanges(changes);
        if (retry) continue;
        return result;
    }
    return Status::Ok;
}

void Vfs::listerLoop() {
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        listWorkCv_.wait(lk, [&] { return stopping_ || !listQueue_.empty(); });
        if (stopping_) return;
        PageTask t = std::move(listQueue_.front());
        listQueue_.pop_front();
        ListJob& job = *t.job;
        if (job.done) continue;  // broke off
        std::string path = job.path;
        lk.unlock();
        std::vector<RemoteEntry> ents;
        bool more = false;
        uint64_t total = 0;
        Status s = backend_->listPage(path, t.page, ents, more, total);
        std::vector<DirChange> changes;
        lk.lock();
        if (!job.done) {
            if (t.dir->deleted) {
                endListLocked(t.dir, t.job, Status::NotFound);
            } else if (s != Status::Ok) {
                endListLocked(t.dir, t.job, s);
            } else {
                // Explorer already shows the first page: report every new entry.
                mergePageLocked(t.dir, job, ents, &changes);
                if (total && job.total && total != job.total) job.moved = true;
                job.inFlight--;
                if (more && t.page == job.lastPage) {  // grew meanwhile, or no total given
                    listQueue_.push_back({t.dir, t.job, ++job.lastPage});
                    job.inFlight++;
                    listWorkCv_.notify_one();
                }
                if (job.inFlight == 0) finishListLocked(t.dir, t.job, &changes);
            }
        }
        lk.unlock();
        listDoneCv_.notify_all();
        notifyChanges(changes);
        lk.lock();
    }
}

void Vfs::setChangeListener(std::function<void(const std::vector<DirChange>&)> fn) {
    std::lock_guard<std::mutex> g(changeMu_);
    onChange_ = std::move(fn);
}

void Vfs::notifyChanges(const std::vector<DirChange>& changes) {
    if (changes.empty()) return;
    std::lock_guard<std::mutex> g(changeMu_);  // also keeps a listener alive while it runs
    if (onChange_) onChange_(changes);
}

Status Vfs::resolve(const std::string& path, NodePtr& out) {
    auto parts = splitPath(path);
    NodePtr cur;
    {
        std::lock_guard<std::mutex> g(mu_);
        cur = root_;
    }
    for (size_t i = 0; i < parts.size(); i++) {
        bool last = i + 1 == parts.size();
        if (!cur->isDir) return Status::PathNotFound;
        Status s = ensureListed(cur);
        if (s == Status::NotFound) return Status::PathNotFound;
        if (s != Status::Ok) return s;
        std::unique_lock<std::mutex> lk(mu_);
        auto it = cur->children.find(lowerKey(parts[i]));
        if (it == cur->children.end()) {
            s = awaitListingLocked(lk, cur);
            if (s == Status::NotFound) return Status::PathNotFound;
            if (s != Status::Ok) return s;
            it = cur->children.find(lowerKey(parts[i]));
            if (it == cur->children.end()) return last ? Status::NotFound : Status::PathNotFound;
        }
        cur = it->second;
    }
    out = cur;
    return Status::Ok;
}

void Vfs::invalidateAll() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<NodePtr> all;
    collectSubtree(root_, all);
    for (auto& n : all)
        if (n->isDir) n->listedAt = staleTime();
    quotaValid_ = false;
}

void Vfs::retryFailedUploads() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<NodePtr> due;
    for (auto& n : pending_)
        if (n->failures > 0 && !n->uploading) due.push_back(n);
    for (auto& n : due) scheduleLocked(n, 0);
}

// ----------------------------------------------------------- namespace ----

Status Vfs::getInfo(const std::string& path, FileInfo& info) {
    NodePtr n;
    Status s = resolve(path, n);
    if (s != Status::Ok) return s;
    std::lock_guard<std::mutex> g(mu_);
    fillInfoLocked(n.get(), info);
    return Status::Ok;
}

Status Vfs::open(const std::string& path, OpenFile*& h, FileInfo& info, const Opener& who) {
    NodePtr n;
    Status s = resolve(path, n);
    if (s != Status::Ok) return s;
    std::lock_guard<std::mutex> g(mu_);
    if (n->deleted) return Status::NotFound;
    n->opens++;
    touch(n.get());
    if (who.pid && who.readsData && !who.writesData) noteReaderLocked(n, who.pid);
    fillInfoLocked(n.get(), info);
    h = new OpenFile{n, who};
    if (who.writesData && !n->isDir) {
        h->writer = true;
        n->writers++;
    }
    return Status::Ok;
}

Status Vfs::create(const std::string& path, bool directory, OpenFile*& h, FileInfo& info,
                   uint32_t attrs, uint64_t alloc, const Opener& who) {
    if (opt_.readOnly) return Status::AccessDenied;
    std::string name = baseName(path);
    if (!validName(name)) return Status::InvalidName;

    NodePtr parent;
    Status s = resolve(parentPath(path), parent);
    if (s == Status::NotFound) s = Status::PathNotFound;
    if (s != Status::Ok) return s;
    if (!parent->isDir) return Status::PathNotFound;
    s = ensureListed(parent);
    if (s != Status::Ok) return s == Status::NotFound ? Status::PathNotFound : s;

    std::string key = lowerKey(name), full;
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (!parent->children.count(key)) {
            s = awaitListingLocked(lk, parent);  // the name may be on a page still coming
            if (s != Status::Ok) return s == Status::NotFound ? Status::PathNotFound : s;
        }
        if (parent->children.count(key)) return Status::Exists;
        full = joinPath(pathOfLocked(parent.get()), name);
    }

    auto n = std::make_shared<Node>();
    n->name = name;
    n->isDir = directory;
    n->ctime = n->mtime = nowFileTime();
    n->attrs = attrs;
    n->hasAttrs = true;
    n->alloc = alloc;
    if (directory) {
        RemoteEntry e;
        s = backend_->mkdir(full, e);
        if (s != Status::Ok) {
            std::lock_guard<std::mutex> g(mu_);
            parent->listedAt = staleTime();  // our view was wrong: refetch
            return s;
        }
        n->onRemote = true;
        n->listed = true;  // freshly created, known to be empty
        n->listedAt = Clock::now();
        if (e.ctime) n->ctime = e.ctime;
        if (e.mtime) n->mtime = e.mtime;
    } else {
        // Files are created locally and uploaded after the last handle closes.
        n->dirty = true;
        n->gen = 1;
        n->streamable = backend_->streamPartSize() > 0 && streamableName(name);
        n->writers = who.writesData ? 1 : 0;
    }

    {
        std::lock_guard<std::mutex> g(mu_);
        if (parent->deleted) return Status::PathNotFound;
        if (parent->children.count(key)) return Status::Exists;
        n->id = nextId_++;
        n->parent = parent.get();
        n->opens = 1;
        parent->children[key] = n;
        parent->mutSeq++;
        fillInfoLocked(n.get(), info);
    }

    if (!directory) {
        std::unique_lock<std::mutex> io(n->io);
        s = ensureFileOpen(n);
        if (s == Status::Ok && who.pid && who.writesData) {
            std::lock_guard<std::mutex> g(mu_);
            n->copyFrom = readersOfLocked(who.pid);  // a copy in the making?
        }
        io.unlock();
        if (s != Status::Ok) {
            std::lock_guard<std::mutex> g(mu_);
            n->opens = 0;
            detachLocked(n);
            return s;
        }
    }
    h = new OpenFile{n, who};
    h->writer = n->writers > 0;
    return Status::Ok;
}

Status Vfs::info(OpenFile* h, FileInfo& info) {
    std::lock_guard<std::mutex> g(mu_);
    fillInfoLocked(h->node.get(), info);
    return Status::Ok;
}

std::string Vfs::pathOf(OpenFile* h) {
    std::lock_guard<std::mutex> g(mu_);
    return pathOfLocked(h->node.get());
}

Status Vfs::setTimes(OpenFile* h, FileTime ctime, FileTime mtime, FileInfo& info) {
    // The remote API cannot store timestamps; they are kept for this session so
    // that tools which set them (copy, extract) keep working.
    std::lock_guard<std::mutex> g(mu_);
    Node* n = h->node.get();
    if (ctime) n->ctime = ctime;
    if (mtime) n->mtime = mtime;
    fillInfoLocked(n, info);
    return Status::Ok;
}

Status Vfs::readDir(OpenFile* h, std::vector<DirEntry>& out) {
    NodePtr n = h->node;
    if (!n->isDir) return Status::NotDirectory;
    Status s = ensureListed(n);
    if (s != Status::Ok) return s;
    std::lock_guard<std::mutex> g(mu_);
    out.clear();
    out.reserve(n->children.size());
    for (auto& [k, c] : n->children) {
        DirEntry e;
        e.name = c->name;
        fillInfoLocked(c.get(), e.info);
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(),
              [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    return Status::Ok;
}

Status Vfs::volumeInfo(uint64_t& total, uint64_t& free) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (quotaValid_ && Clock::now() - quotaAt_ < std::chrono::seconds(60)) {
            total = quotaTotal_;
            free = quotaTotal_ > quotaUsed_ ? quotaTotal_ - quotaUsed_ : 0;
            return Status::Ok;
        }
    }
    uint64_t t = 0, u = 0;
    Status s = backend_->quota(t, u);
    std::lock_guard<std::mutex> g(mu_);
    if (s == Status::Ok) {
        quotaTotal_ = t;
        quotaUsed_ = u;
        quotaValid_ = true;
        quotaAt_ = Clock::now();
    } else if (!quotaValid_) {
        return s;
    }
    total = quotaTotal_;
    free = quotaTotal_ > quotaUsed_ ? quotaTotal_ - quotaUsed_ : 0;
    return Status::Ok;
}

// ---------------------------------------------------------- data plane ----

bool Vfs::needsFetch(const Node* n, uint64_t block) const {
    if (block * kBlock >= n->hydrateLimit) return false;
    return !(block < n->valid.size() && n->valid[block]);
}

void Vfs::markValid(Node* n, uint64_t b0, uint64_t b1) {
    if (n->valid.size() <= b1) n->valid.resize(b1 + 1, false);
    for (uint64_t b = b0; b <= b1; b++) n->valid[b] = true;
}

void Vfs::markChanged(Node* n, uint64_t b0, uint64_t b1) {
    if (n->changed.size() <= b1) n->changed.resize(b1 + 1, false);
    for (uint64_t b = b0; b <= b1; b++) n->changed[b] = true;
}

// Opens the local cache file, creating a fresh (empty) cache when the node has
// none, and resets the cache if the remote content changed. Caller holds io.
Status Vfs::ensureFileOpen(const NodePtr& n) {
    std::string id;
    uint64_t size;
    bool fresh = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (n->cacheId.empty()) {
            n->cacheId = sessionTag_ + "-" + std::to_string(++cacheSeq_);
            fresh = true;
            cached_.push_back(n);
        }
        id = n->cacheId;
        size = n->size;
    }
    if (!n->file.isOpen()) {
        Status s = n->file.open(dataPath(id));
        if (s != Status::Ok) {
            if (fresh) {
                std::lock_guard<std::mutex> g(mu_);
                n->cacheId.clear();
            }
            return s;
        }
    }
    if (fresh) {
        Status s = n->file.truncate(size);
        if (s != Status::Ok) return s;
        n->valid.assign(blocksFor(size), false);
        n->changed.clear();
        n->hydrateLimit = size;
        n->cachedBytes = 0;
        std::lock_guard<std::mutex> g(mu_);
        n->stale = false;
        return Status::Ok;
    }
    applyStale(n);
    return Status::Ok;
}

void Vfs::applyStale(const NodePtr& n) {
    uint64_t size;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!n->stale) return;
        n->stale = false;
        if (n->dirty) return;
        size = n->size;
    }
    n->file.truncate(0);  // discard old content so stale bytes can never leak
    n->file.truncate(size);
    n->valid.assign(blocksFor(size), false);
    n->changed.clear();
    n->hydrateLimit = size;
    cachedBytes_ -= n->cachedBytes.exchange(0);
}

Status Vfs::fetchBlocks(const NodePtr& n, uint64_t b0, uint64_t b1) {
    std::string path, version, file;
    {
        std::lock_guard<std::mutex> g(mu_);
        path = pathOfLocked(n.get());
        version = n->version;
        file = dataPath(n->cacheId);
    }
    for (uint64_t b = b0; b <= b1; b++) {
        if (!needsFetch(n.get(), b)) continue;
        uint64_t e = b;
        while (e + 1 <= b1 && needsFetch(n.get(), e + 1) && e - b + 1 < kMaxReadAhead + 1) e++;
        uint64_t off = b * kBlock;
        uint64_t end = std::min((e + 1) * kBlock, n->hydrateLimit);
        size_t len = static_cast<size_t>(end - off);
        Status s = backend_->readToFile(path, version, off, len, n->file, file);
        if (s != Status::Ok) return s;
        markValid(n.get(), b, e);
        n->cachedBytes += len;
        cachedBytes_ += len;
        b = e;
    }
    return Status::Ok;
}

Status Vfs::read(OpenFile* h, uint64_t off, size_t len, char* buf, size_t& transferred) {
    touch(h->node.get());
    transferred = 0;
    NodePtr n = h->node;
    if (n->isDir) return Status::IsDirectory;
    std::lock_guard<std::mutex> io(n->io);
    Status s = ensureFileOpen(n);
    if (s != Status::Ok) return s;
    uint64_t size;
    {
        std::lock_guard<std::mutex> g(mu_);
        size = n->size;
    }
    if (off >= size) return Status::EndOfFile;
    if (len > size - off) len = static_cast<size_t>(size - off);
    if (len == 0) return Status::Ok;

    uint64_t b0 = off / kBlock, b1 = (off + len - 1) / kBlock;
    // Sequential streams double the read-ahead window (2, 4, ... kMaxReadAhead
    // blocks); any seek resets it so random access only fetches what it needs.
    bool sequential = off != 0 && off == n->lastReadEnd;
    n->readAhead = sequential ? std::min<uint32_t>(n->readAhead ? n->readAhead * 2 : 2, kMaxReadAhead)
                              : 0;
    bool miss = false;
    for (uint64_t b = b0; b <= b1 && !miss; b++) miss = needsFetch(n.get(), b);
    if (miss) {
        uint64_t end = b1;
        if (n->readAhead && n->hydrateLimit > 0)
            end = std::max(b1, std::min<uint64_t>(b1 + n->readAhead, (n->hydrateLimit - 1) / kBlock));
        s = fetchBlocks(n, b0, end);  // one request covers the read and the read-ahead
        if (s != Status::Ok && end > b1) s = fetchBlocks(n, b0, b1);  // read-ahead is best effort
        if (s != Status::Ok) return s;
    }
    s = n->file.pread(off, buf, len);
    if (s != Status::Ok) return s;
    n->lastReadEnd = off + len;
    transferred = len;
    return Status::Ok;
}

Status Vfs::write(OpenFile* h, uint64_t off, size_t len, const char* buf, bool toEof,
                  bool constrained, size_t& transferred, FileInfo& info) {
    transferred = 0;
    if (opt_.readOnly) return Status::AccessDenied;
    NodePtr n = h->node;
    if (n->isDir) return Status::IsDirectory;
    std::shared_ptr<UploadStream> opening;
    Status s;
    {
        std::lock_guard<std::mutex> io(n->io);
        s = writeLocked(n, off, len, buf, toEof, constrained, transferred, info, opening);
    }
    if (opening) openStream(n, opening);
    // Streaming: hold the writer back while the upload lags, so that a copy
    // into the drive (and its progress) moves at upload speed.
    if (s == Status::Ok) awaitStreamWindow(n);
    return s;
}

Status Vfs::writeLocked(const NodePtr& n, uint64_t off, size_t len, const char* buf, bool toEof,
                        bool constrained, size_t& transferred, FileInfo& info,
                        std::shared_ptr<UploadStream>& opening) {
    Status s = ensureFileOpen(n);
    if (s != Status::Ok) return s;
    uint64_t size;
    {
        std::lock_guard<std::mutex> g(mu_);
        size = n->size;
    }
    if (toEof) off = size;
    if (constrained) {
        if (off >= size) len = 0;
        else if (len > size - off) len = static_cast<size_t>(size - off);
    }
    if (len == 0) {
        std::lock_guard<std::mutex> g(mu_);
        fillInfoLocked(n.get(), info);
        return Status::Ok;
    }

    // Blocks only partially covered by this write need their remote content
    // first (read-modify-write); fully covered blocks are never downloaded.
    uint64_t b0 = off / kBlock, b1 = (off + len - 1) / kBlock;
    for (uint64_t b : {b0, b1}) {
        if (!needsFetch(n.get(), b)) continue;
        uint64_t bs = b * kBlock, be = std::min((b + 1) * kBlock, n->hydrateLimit);
        if (off <= bs && off + len >= be) continue;
        s = fetchBlocks(n, b, b);
        if (s != Status::Ok) return s;
    }
    bumpGen(n);
    if (!n->copyFrom.empty()) checkCopy(n.get(), off, buf, len);
    s = n->file.pwrite(off, buf, len);
    if (s != Status::Ok) {
        n->copyFrom.clear();
        n->copyDone.clear();
        n->copyPending.clear();
        return s;
    }
    markValid(n.get(), b0, b1);
    markChanged(n.get(), b0, b1);
    transferred = len;

    std::lock_guard<std::mutex> g(mu_);
    if (off + len > n->size) n->size = off + len;
    n->mtime = nowFileTime();
    n->dirty = true;
    modifiedLocked(n);
    noteStreamWriteLocked(n, off, len, opening);
    fillInfoLocked(n.get(), info);
    return Status::Ok;
}

Status Vfs::setSize(OpenFile* h, uint64_t newSize, FileInfo& info) {
    if (opt_.readOnly) return Status::AccessDenied;
    NodePtr n = h->node;
    if (n->isDir) return Status::IsDirectory;
    std::lock_guard<std::mutex> io(n->io);
    Status s = ensureFileOpen(n);
    if (s != Status::Ok) return s;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (n->size == newSize) {
            fillInfoLocked(n.get(), info);
            return Status::Ok;
        }
    }
    bumpGen(n);
    s = n->file.truncate(newSize);
    if (s != Status::Ok) return s;
    if (newSize < n->hydrateLimit) n->hydrateLimit = newSize;
    truncateRanges(n->copyDone, newSize);  // re-extending adds zeros, not copied bytes
    truncateRanges(n->copyPending, newSize);
    truncateRanges(n->filled, newSize);
    n->valid.resize(blocksFor(newSize), false);

    std::lock_guard<std::mutex> g(mu_);
    if (n->stream && newSize < n->stream->queued) breakStreamLocked(n.get());  // cut what went up
    n->streamFill = (std::min)(n->streamFill, newSize);
    if (newSize < n->size) n->alloc = 0;  // shrinking also gives up preallocation
    n->size = newSize;
    n->mtime = nowFileTime();
    n->dirty = true;
    modifiedLocked(n);
    fillInfoLocked(n.get(), info);
    return Status::Ok;
}

Status Vfs::overwrite(OpenFile* h, FileInfo& info, uint32_t attrs, bool replaceAttrs,
                     uint64_t alloc) {
    if (opt_.readOnly) return Status::AccessDenied;
    NodePtr n = h->node;
    if (n->isDir) return Status::IsDirectory;
    std::lock_guard<std::mutex> io(n->io);
    Status s = ensureFileOpen(n);
    if (s != Status::Ok) return s;
    bumpGen(n);
    s = n->file.truncate(0);
    if (s != Status::Ok) return s;
    n->valid.clear();
    n->changed.clear();
    n->hydrateLimit = 0;  // the old remote content is irrelevant from now on
    n->copyDone.clear();
    n->copyPending.clear();
    n->filled.clear();
    {
        std::lock_guard<std::mutex> g(mu_);
        n->copyFrom = h->who.pid && h->who.writesData ? readersOfLocked(h->who.pid)
                                                      : std::vector<CopyCandidate>{};
        breakStreamLocked(n.get());  // a new content starts
        n->streamable = backend_->streamPartSize() > 0 && streamableName(n->name);
        n->streamFill = 0;
    }
    cachedBytes_ -= n->cachedBytes.exchange(0);

    std::lock_guard<std::mutex> g(mu_);
    if (n->size != 0 || !n->dirty) {
        n->dirty = true;
        modifiedLocked(n);
    }
    n->size = 0;
    n->mtime = nowFileTime();
    n->attrs = replaceAttrs ? attrs : (n->attrs | attrs);
    n->hasAttrs = true;
    n->alloc = alloc;
    fillInfoLocked(n.get(), info);
    return Status::Ok;
}

Status Vfs::setAllocation(OpenFile* h, uint64_t alloc, FileInfo& info) {
    NodePtr n = h->node;
    if (n->isDir) return Status::IsDirectory;
    uint64_t size;
    {
        std::lock_guard<std::mutex> g(mu_);
        size = n->size;
    }
    if (alloc < size) {
        Status s = setSize(h, alloc, info);
        if (s != Status::Ok) return s;
    }
    std::lock_guard<std::mutex> g(mu_);
    n->alloc = alloc;
    fillInfoLocked(n.get(), info);
    return Status::Ok;
}

Status Vfs::setAttributes(OpenFile* h, uint32_t attrs, FileInfo& info) {
    if (opt_.readOnly) return Status::AccessDenied;
    std::lock_guard<std::mutex> g(mu_);
    Node* n = h->node.get();
    n->attrs = attrs;
    n->hasAttrs = true;
    fillInfoLocked(n, info);
    return Status::Ok;
}

Status Vfs::flush(OpenFile* h) {
    if (!h) return Status::Ok;  // volume flush
    NodePtr n = h->node;
    if (n->isDir) return Status::Ok;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!n->dirty) return Status::Ok;
    }
    {
        std::lock_guard<std::mutex> io(n->io);
        if (n->file.isOpen()) {
            Status s = n->file.sync();
            if (s != Status::Ok) return s;
        }
    }
    // Durability contract: flushed data survives a crash in the local journal
    // and is uploaded asynchronously.
    persist(n);
    return Status::Ok;
}

void Vfs::dropCache(const NodePtr& n) {
    std::lock_guard<std::mutex> io(n->io);
    std::string id;
    {
        std::lock_guard<std::mutex> g(mu_);
        // Re-check under both locks: only idle, clean (or deleted) nodes lose their cache.
        if (!n->deleted && (n->opens > 0 || n->dirty || n->uploading)) return;
        id = n->cacheId;
        n->cacheId.clear();
        cached_.remove_if([&](const std::weak_ptr<Node>& w) {
            auto p = w.lock();
            return !p || p == n;
        });
    }
    n->file.close();
    n->valid.clear();
    n->changed.clear();
    n->hydrateLimit = 0;
    cachedBytes_ -= n->cachedBytes.exchange(0);
    if (id.empty()) return;
    // The node is clean or deleted: its journal record (if any) must go with
    // the data. journalForget may find cacheId already cleared by us.
    robustRemove(u8(journalPath(id)));
    robustRemove(u8(journalPath(id) + ".tmp"));
    robustRemove(u8(dataPath(id)));
}

void Vfs::maybeEvict() {
    if (cachedBytes_.load() <= opt_.cacheLimit) return;
    std::vector<NodePtr> victims;
    {
        std::lock_guard<std::mutex> g(mu_);
        uint64_t excess = cachedBytes_.load() - opt_.cacheLimit, freed = 0;
        std::vector<NodePtr> idle;
        for (auto& w : cached_) {
            auto n = w.lock();
            if (n && n->opens == 0 && !n->dirty && !n->uploading && n->cachedBytes.load() > 0)
                idle.push_back(std::move(n));
        }
        // Least recently used first.
        std::sort(idle.begin(), idle.end(),
                  [](const NodePtr& a, const NodePtr& b) { return a->lastUse.load() < b->lastUse.load(); });
        for (auto& n : idle) {
            victims.push_back(n);
            freed += n->cachedBytes.load();
            if (freed >= excess) break;
        }
    }
    for (auto& v : victims) dropCache(v);
}

// ------------------------------------------------- streaming uploads ----
//
// Copying a file into the drive used to finish at local disk speed, then the
// upload ran in the background (SJTU-Geek/J-AIDE#84). Now a new or truncated
// file goes up while it is written: once its first part is written in order,
// a stream is opened and every complete part handed to the backend; a write
// waits while streamWindowParts parts are still on their way. Writes reach us
// synchronously (no cache manager: FileInfoTimeout is not infinite), so the
// copy and its progress move at upload speed. Closing the last writer finishes
// the stream and waits for it, so the copy ends when the cloud has the file.
// Cancelling a copy deletes the target, which drops the stream. Anything
// unusual (writing again over what was sent, holes, rename, failure) breaks
// the stream off; the file is then uploaded whole after close, as before.

void Vfs::noteStreamWriteLocked(const NodePtr& n, uint64_t off, uint64_t len,
                                std::shared_ptr<UploadStream>& opening) {
    uint64_t part = backend_->streamPartSize();
    if (!n->streamable || !part || n->deleted) return;
    auto st = n->stream;
    if (st && off < st->queued) {  // changes what went up already
        breakStreamLocked(n.get());
        return;
    }
    addRange(n->filled, off, off + len);
    if (n->filled.size() > 4096) {  // scattered writes: not a file being written out
        breakStreamLocked(n.get());
        return;
    }
    n->streamFill = n->filled.begin()->first == 0 ? n->filled.begin()->second : 0;
    if (st) return pumpStreamLocked(n);
    // Not while it may still turn out to be a copy within the drive (#85),
    // and not for more files at once than the backend can usefully take.
    if (n->streamFill < part || !n->copyFrom.empty() || activeStreams_ >= opt_.maxStreams) return;
    n->stream = opening = std::make_shared<UploadStream>();
    activeStreams_++;
}

void Vfs::openStream(const NodePtr& n, const std::shared_ptr<UploadStream>& st) {
    std::string path, file;
    uint64_t sizeHint;
    UploadCondition cond;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (n->stream != st || st->failed) return;
        path = pathOfLocked(n.get());
        file = dataPath(n->cacheId);
        sizeHint = n->size;  // copiers set the final size first
        if (n->onRemote) cond.expectedVersion = n->version;
        else cond.expectAbsent = true;
    }
    std::string id;
    Status s = backend_->streamOpen(path, file, sizeHint, cond, id);
    std::string orphan;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (s != Status::Ok) {
            if (n->stream == st) breakStreamLocked(n.get());
            else if (!st->failed) {
                st->failed = true;
                retireStreamLocked(*st);
            }
        } else if (st->failed || n->stream != st) {
            orphan = id;  // broken off while it was being opened
        } else {
            st->id = id;
            pumpStreamLocked(n);
        }
    }
    if (!orphan.empty()) backend_->streamAbort(orphan);
    streamCv_.notify_all();
}

void Vfs::pumpStreamLocked(const NodePtr& n) {
    auto st = n->stream;
    uint64_t part = backend_->streamPartSize();
    if (!st || st->failed || st->id.empty() || !part) return;
    bool any = false;
    while (st->queued + part <= n->streamFill) {
        streamQueue_.push_back({n, st, ++st->parts, st->queued, part, {}});
        st->queued += part;
        st->inFlight += part;
        any = true;
    }
    if (any) streamWorkCv_.notify_all();
}

void Vfs::retireStreamLocked(UploadStream& st) {
    if (!st.counted) return;
    st.counted = false;
    activeStreams_--;
}

void Vfs::breakStreamLocked(Node* n) {
    auto st = n->stream;
    n->stream = nullptr;
    n->streamable = false;  // this content goes up whole, after close
    if (!st || st->failed) return;
    st->failed = true;
    retireStreamLocked(*st);
    if (!st->id.empty()) {
        streamQueue_.push_back({nullptr, nullptr, 0, 0, 0, st->id});
        streamWorkCv_.notify_all();
    }
    streamCv_.notify_all();
}

void Vfs::awaitStreamWindow(const NodePtr& n) {
    uint64_t part = backend_->streamPartSize();
    if (!part) return;
    std::unique_lock<std::mutex> lk(mu_);
    auto st = n->stream;
    if (!st) return;
    uint64_t window = part * static_cast<uint64_t>(std::max(1, opt_.streamWindowParts));
    streamCv_.wait(lk, [&] {
        return stopping_ || st->failed || n->stream != st || st->inFlight <= window;
    });
}

Status Vfs::finishStream(const NodePtr& n, uint64_t gen, uint64_t size, RemoteEntry& out) {
    uint64_t part = backend_->streamPartSize();
    std::shared_ptr<UploadStream> st;
    {
        std::lock_guard<std::mutex> io(n->io);
        std::lock_guard<std::mutex> g(mu_);
        st = n->stream;
        if (!st) return Status::Unknown;  // nothing streamed
        if (st->failed || st->id.empty() || n->gen != gen || n->deleted || size < st->queued ||
            n->streamFill < size) {
            breakStreamLocked(n.get());  // holes, or not opened: upload it whole
            return Status::Cancelled;
        }
        while (st->queued < size) {  // the rest, the last part shorter
            uint64_t len = (std::min)(part, size - st->queued);
            streamQueue_.push_back({n, st, ++st->parts, st->queued, len, {}});
            st->queued += len;
            st->inFlight += len;
        }
        streamWorkCv_.notify_all();
    }
    {
        std::unique_lock<std::mutex> lk(mu_);
        streamCv_.wait(lk, [&] {
            return stopping_ || st->failed || n->cancelUpload || st->inFlight == 0;
        });
        if (st->failed || stopping_ || n->cancelUpload || n->gen != gen || n->deleted) {
            if (n->stream == st) breakStreamLocked(n.get());
            return Status::Cancelled;
        }
    }
    Status s = backend_->streamFinish(st->id, size, out);
    std::lock_guard<std::mutex> g(mu_);
    if (s != Status::Ok) {
        if (n->stream == st) breakStreamLocked(n.get());  // and drop what the host still has
        return s;
    }
    if (n->stream == st) n->stream = nullptr;
    n->streamable = false;
    st->failed = true;  // over
    retireStreamLocked(*st);
    return Status::Ok;
}

// The last writer closed a file that is streaming: finish now, and keep the
// closing thread (the copier's CloseHandle) until the cloud has the file.
void Vfs::finishOnClose(const NodePtr& n) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!n->stream || n->stream->failed || n->deleted || !n->dirty) return;
    n->finishNow = true;
    scheduleLocked(n, 0);
    workCv_.notify_all();
    uint64_t gen = n->gen;
    int failures = n->failures;
    uploadCv_.wait_for(lk, std::chrono::milliseconds(opt_.streamFinishWaitMs), [&] {
        return stopping_ || n->deleted || !n->dirty || n->gen != gen || n->failures != failures;
    });
}

void Vfs::releaseWriter(OpenFile* h, bool& last) {
    last = false;
    if (!h->writer) return;
    std::lock_guard<std::mutex> g(mu_);
    h->writer = false;
    last = --h->node->writers == 0;
}

void Vfs::streamLoop() {
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        streamWorkCv_.wait(lk, [&] { return stopping_ || !streamQueue_.empty(); });
        if (stopping_) return;
        StreamTask t = std::move(streamQueue_.front());
        streamQueue_.pop_front();
        if (!t.abortId.empty()) {
            lk.unlock();
            backend_->streamAbort(t.abortId);
            lk.lock();
            continue;
        }
        auto st = t.stream;
        if (!st->failed) {
            std::string id = st->id;
            lk.unlock();
            Status s = backend_->streamPart(id, t.part, t.off, t.len);
            lk.lock();
            if (s != Status::Ok && !st->failed) {
                if (t.node->stream == st) breakStreamLocked(t.node.get());
                else {
                    st->failed = true;
                    retireStreamLocked(*st);
                }
            }
        }
        st->inFlight -= t.len;
        streamCv_.notify_all();
    }
}

// ---------------------------------------------------- copy recognition ----
//
// Explorer (CopyFile) copies within the drive by reading the source and writing
// a new file; Windows offers no copy request a WinFsp file system could take.
// So: when a process creates a file while it has cloud files open for reading,
// those are candidates; every write must equal the same bytes of a candidate
// (already in its cache, as the copier just read them), compared as it is
// written or, if the source is busy right then, before the upload. Writes may
// come in any order (overlapped I/O, the cache manager's lazy writer). If they
// cover the whole file and match a candidate whose version did not change, the
// cloud copies it server-side instead of us uploading it (runUpload).

void Vfs::noteReaderLocked(const NodePtr& n, uint32_t pid) {
    if (n->isDir || !n->onRemote || n->dirty || n->version.empty()) return;
    auto& v = readers_[pid];
    std::erase_if(v, [&](const CopyCandidate& c) {
        auto p = c.node.lock();
        return !p || p == n || p->opens == 0;
    });
    v.push_back({n, n->version, n->size});
    if (v.size() > 16) v.erase(v.begin());
    if (readers_.size() > 64)  // forget processes that are done
        std::erase_if(readers_, [](auto& kv) {
            return std::all_of(kv.second.begin(), kv.second.end(), [](const CopyCandidate& c) {
                auto p = c.node.lock();
                return !p || p->opens == 0;
            });
        });
}

std::vector<CopyCandidate> Vfs::readersOfLocked(uint32_t pid) {
    std::vector<CopyCandidate> out;
    auto it = readers_.find(pid);
    if (it == readers_.end()) return out;
    for (auto& c : it->second)
        if (auto p = c.node.lock(); p && p->opens > 0 && !p->deleted) out.push_back(c);
    return out;
}

void Vfs::checkCopy(Node* n, uint64_t off, const char* buf, size_t len) {
    if (len == 0) return;
    auto giveUp = [&] {
        n->copyFrom.clear();
        n->copyDone.clear();
        n->copyPending.clear();
    };
    if (n->copyDone.size() + n->copyPending.size() > 4096) return giveUp();  // scattered: no copier
    std::vector<char> theirs(len);
    bool later = false;
    std::erase_if(n->copyFrom, [&](const CopyCandidate& c) {
        auto src = c.node.lock();
        if (!src || src.get() == n || off + len > c.size) return true;
        // The copier is usually reading the next part of the source right now
        // (which may hold its lock for a download). Never wait for it while
        // holding ours (two copies in opposite directions would deadlock):
        // compare this range before the upload instead (copySource).
        std::unique_lock<std::mutex> sio(src->io, std::try_to_lock);
        auto compareLater = [&] {
            later = true;
            return false;  // keep the candidate
        };
        if (!sio.owns_lock()) return compareLater();
        {
            std::lock_guard<std::mutex> g(mu_);
            if (src->dirty || src->deleted || src->version != c.version) return true;
        }
        for (uint64_t b = off / kBlock; b <= (off + len - 1) / kBlock; b++)
            if (needsFetch(src.get(), b)) return compareLater();
        if (ensureFileOpen(src) != Status::Ok) return compareLater();
        return src->file.pread(off, theirs.data(), len) != Status::Ok ||
               memcmp(theirs.data(), buf, len) != 0;
    });
    if (n->copyFrom.empty()) return giveUp();
    addRange(later ? n->copyPending : n->copyDone, off, off + len);
}

// Before uploading: is this file (generation `gen`, `size` bytes) a complete,
// exact copy of a candidate? Compares the ranges left for later, holding one
// file's lock at a time, and picks a source whose version did not change.
bool Vfs::copySource(const NodePtr& n, uint64_t gen, uint64_t size, std::string& from,
                     std::string& fromVersion) {
    std::vector<CopyCandidate> cands;
    RangeSet pending;
    {
        std::lock_guard<std::mutex> io(n->io);
        std::lock_guard<std::mutex> g(mu_);
        if (n->gen != gen || size == 0 || n->copyFrom.empty()) return false;
        RangeSet written = n->copyDone;
        for (auto& [s, e] : n->copyPending) addRange(written, s, e);
        if (!coversAll(written, size)) return false;  // holes (zeros) are not copied bytes
        for (auto& c : n->copyFrom)
            if (c.size == size) cands.push_back(c);
        pending = n->copyPending;
    }
    std::vector<char> ours, theirs;
    for (auto& [s, e] : pending) {
        for (uint64_t off = s; off < e && !cands.empty(); off += kBlock) {
            size_t len = static_cast<size_t>(std::min<uint64_t>(kBlock, e - off));
            ours.resize(len);
            theirs.resize(len);
            {
                std::lock_guard<std::mutex> io(n->io);
                {
                    std::lock_guard<std::mutex> g(mu_);
                    if (n->gen != gen) return false;
                }
                if (ensureFileOpen(n) != Status::Ok || n->file.pread(off, ours.data(), len) != Status::Ok)
                    return false;
            }
            std::erase_if(cands, [&](const CopyCandidate& c) {
                auto src = c.node.lock();
                if (!src) return true;
                std::lock_guard<std::mutex> sio(src->io);
                {
                    std::lock_guard<std::mutex> g(mu_);
                    if (src->dirty || src->deleted || src->version != c.version) return true;
                }
                for (uint64_t b = off / kBlock; b <= (off + len - 1) / kBlock; b++)
                    if (needsFetch(src.get(), b)) return true;  // gone from the cache: no download for this
                if (ensureFileOpen(src) != Status::Ok) return true;
                return src->file.pread(off, theirs.data(), len) != Status::Ok ||
                       memcmp(theirs.data(), ours.data(), len) != 0;
            });
        }
    }
    std::lock_guard<std::mutex> io(n->io);
    std::lock_guard<std::mutex> g(mu_);
    if (n->gen != gen) return false;
    for (auto& c : cands)
        if (auto src = c.node.lock(); src && !src->dirty && !src->deleted && src->onRemote &&
                                      src->version == c.version) {
            from = pathOfLocked(src.get());
            fromVersion = c.version;
            return true;
        }
    return false;
}

void Vfs::touch(Node* n) {
    n->lastUse = ++useTick_;
    n->lastUseMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       Clock::now().time_since_epoch()).count();
}

// Drops the local copies of idle, clean files: those unused for cacheIdleMs,
// or every one of them (unmount). Open, dirty or uploading files are kept.
void Vfs::dropIdleCaches(bool all) {
    std::vector<NodePtr> idle;
    {
        std::lock_guard<std::mutex> g(mu_);
        int64_t cutoff = std::chrono::duration_cast<std::chrono::milliseconds>(
                             Clock::now().time_since_epoch()).count() - opt_.cacheIdleMs;
        for (auto& w : cached_) {
            auto n = w.lock();
            if (n && n->opens == 0 && !n->dirty && !n->uploading &&
                (all || n->lastUseMs.load() <= cutoff))
                idle.push_back(std::move(n));
        }
    }
    for (auto& n : idle) dropCache(n);  // re-checks under its locks
}

void Vfs::janitorLoop() {
    auto period = std::chrono::milliseconds(std::clamp(opt_.cacheIdleMs / 2, 50, 30000));
    std::unique_lock<std::mutex> lk(mu_);
    while (!stopping_) {
        janitorCv_.wait_for(lk, period, [&] { return stopping_; });
        if (stopping_) break;
        lk.unlock();
        dropIdleCaches(false);
        lk.lock();
    }
}

// ------------------------------------------------------------- journal ----

// All journal I/O of a node happens while holding its io mutex, so a delete
// or a finished upload (journalForget) can never be overtaken by a write that
// sampled the node's state before it. Lock order stays io -> mu_.
void Vfs::persist(const NodePtr& n) {
    std::lock_guard<std::mutex> io(n->io);
    json j;
    std::string id, path;
    uint64_t gen;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!n->dirty || n->deleted || n->cacheId.empty() || isLocalOnlyName(n->name)) return;
        path = pathOfLocked(n.get());
        if (n->journaledGen == n->gen && n->journaledPath == path) return;  // already recorded
        id = n->cacheId;
        gen = n->gen;
        std::string bits(n->valid.size(), '0');
        for (size_t i = 0; i < n->valid.size(); i++)
            if (n->valid[i]) bits[i] = '1';
        j = {{"cacheId", id},
             {"path", path},
             {"size", n->size},
             {"hydrateLimit", n->hydrateLimit},
             {"ctime", n->ctime},
             {"mtime", n->mtime},
             {"version", n->version},
             {"onRemote", n->onRemote},
             {"valid", bits}};
    }
    std::string tmp = journalPath(id) + ".tmp", text = j.dump();
    bool ok;
    {
        std::ofstream f(u8(tmp), std::ios::binary | std::ios::trunc);
        f << text;
        ok = static_cast<bool>(f);
    }
    if (!ok || !robustRename(u8(tmp), u8(journalPath(id)))) {
        // Last resort: write in place (not atomic, but better than no record).
        std::ofstream f(u8(journalPath(id)), std::ios::binary | std::ios::trunc);
        f << text;
        ok = static_cast<bool>(f);
        robustRemove(u8(tmp));
    }
    if (!ok) return;
    std::lock_guard<std::mutex> g(mu_);
    n->journaledGen = gen;
    n->journaledPath = path;
}

void Vfs::journalForget(const NodePtr& n, bool requireClean) {
    std::lock_guard<std::mutex> io(n->io);
    std::string id;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (requireClean && n->dirty && !n->deleted) return;  // newer content needs its record
        id = n->cacheId;
        n->journaledGen = 0;
        n->journaledPath.clear();
    }
    if (id.empty()) return;
    std::string path = journalPath(id);
    if (!robustRemove(u8(path)))
        emit("log", path, "cannot remove journal record; it would resurrect the file on restart");
    robustRemove(u8(path + ".tmp"));
}

// Re-attaches files that were written but not uploaded before the last exit.
void Vfs::recoverJournal() {
    std::error_code ec;
    std::vector<fs::path> files;
    // Recovery runs on the worker thread while the volume is already in use:
    // records written by this session (cacheId prefix) are live, not leftovers.
    const std::string mine = sessionTag_ + "-";
    for (auto& e : fs::directory_iterator(u8(opt_.cacheDir + "/journal"), ec))
        if (e.path().extension() == ".json" && e.path().stem().string().rfind(mine, 0) != 0)
            files.push_back(e.path());

    for (auto& file : files) {
        json j;
        try {
            std::ifstream f(file, std::ios::binary);
            j = json::parse(f);
        } catch (...) {
            fs::remove(file, ec);
            continue;
        }
        std::string path = j.value("path", ""), id = j.value("cacheId", "");
        if (path.empty() || id.empty() || !fs::exists(u8(dataPath(id)), ec)) {
            fs::remove(file, ec);
            continue;
        }
        auto orphan = [&](const std::string& why) {
            auto to = file;
            to.replace_extension(".orphan");
            fs::rename(file, to, ec);
            emit("recoverFailed", path, why + "; data kept at " + dataPath(id));
        };

        NodePtr parent;
        Status s = resolve(parentPath(path), parent);
        if (s == Status::NotFound || s == Status::PathNotFound || (s == Status::Ok && !parent->isDir)) {
            orphan("parent folder no longer exists");
            continue;
        }
        if (s != Status::Ok) {
            // Transient (offline, not logged in): leave the record for the next start.
            emit("recoverFailed", path, std::string("will retry on next start: ") + statusName(s));
            continue;
        }
        std::unique_lock<std::mutex> lk(mu_);
        std::string name = baseName(path), key = lowerKey(name);
        auto it = parent->children.find(key);
        if (it != parent->children.end()) {
            if (it->second->dirty || it->second->opens > 0 || it->second->isDir) {
                lk.unlock();
                orphan("path is in use");
                continue;
            }
            detachLocked(it->second);
        }
        auto n = std::make_shared<Node>();
        n->id = nextId_++;
        n->name = name;
        n->parent = parent.get();
        n->size = j.value("size", uint64_t{0});
        n->ctime = j.value("ctime", nowFileTime());
        n->mtime = j.value("mtime", nowFileTime());
        n->version = j.value("version", "");
        n->onRemote = j.value("onRemote", false);
        n->dirty = true;
        n->gen = 1;
        n->cacheId = id;
        n->hydrateLimit = j.value("hydrateLimit", uint64_t{0});
        std::string bits = j.value("valid", "");
        n->valid.resize(bits.size());
        for (size_t i = 0; i < bits.size(); i++) n->valid[i] = bits[i] == '1';
        n->changed.assign(blocksFor(n->size), true);  // not journaled: assume all
        parent->children[key] = n;
        parent->mutSeq++;
        cached_.push_back(n);
        scheduleLocked(n, 0);
        lk.unlock();
        emit("recovered", path);
    }
}

// -------------------------------------------------------------- upload ----

// Called with n->io held, right before the cache file's bytes change. The
// generation moves first so that an upload which read the file concurrently
// (host file handoff) is refused at its commit check.
void Vfs::bumpGen(const NodePtr& n) {
    std::lock_guard<std::mutex> g(mu_);
    n->gen++;
}

void Vfs::modifiedLocked(const NodePtr& n) {
    n->lastMod = Clock::now();
    // Queue right away: the worker holds back files that are still open until
    // they have been idle for openIdleMs, so long-held handles still upload.
    if (!n->deleted && !isLocalOnlyName(n->name)) scheduleLocked(n, opt_.uploadDelayMs);
}

void Vfs::releaseHandles() {
    {
        std::lock_guard<std::mutex> g(mu_);
        unmounted_ = true;
        std::vector<NodePtr> all;
        collectSubtree(root_, all);
        for (auto& n : all)
            if (n->dirty && !isLocalOnlyName(n->name) && !pending_.count(n)) scheduleLocked(n, 0);
    }
    workCv_.notify_all();
}

bool Vfs::scheduleLocked(const NodePtr& n, int delayMs) {
    auto due = Clock::now() + std::chrono::milliseconds(delayMs);
    bool fresh = pending_.insert(n).second;
    // Writes re-arm the timer on every call; only wake the workers when the
    // deadline actually moved earlier (a later one is noticed when they wake).
    bool earlier = fresh || due < n->uploadDue;
    n->uploadDue = due;
    if (earlier) workCv_.notify_all();
    return fresh;
}

void Vfs::cancelUploadAndWait(std::unique_lock<std::mutex>& lk, const NodePtr& n) {
    if (!n->uploading) return;
    n->cancelUpload = true;
    streamCv_.notify_all();
    uploadCv_.wait(lk, [&] { return !n->uploading; });
}

size_t Vfs::pendingUploads() {
    std::lock_guard<std::mutex> g(mu_);
    return pending_.size();
}

bool Vfs::waitIdle(int timeoutMs) {
    std::unique_lock<std::mutex> lk(mu_);
    return idleCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                            [&] { return pending_.empty() && uploadsInFlight_ == 0; });
}

void Vfs::workerLoop(bool recover) {
    if (recover) recoverJournal();
    std::unique_lock<std::mutex> lk(mu_);
    while (!stopping_) {
        NodePtr pick;
        auto now = Clock::now();
        auto next = now + std::chrono::hours(1);
        bool dropped = false;
        for (auto it = pending_.begin(); it != pending_.end();) {
            const NodePtr& n = *it;
            if (isLocalOnlyName(n->name)) {  // renamed to a lock-file name meanwhile
                it = pending_.erase(it);
                dropped = true;
                continue;
            }
            auto due = n->uploadDue;
            if (n->opens > 0 && !unmounted_ && !n->finishNow)
                due = std::max(due, n->lastMod + std::chrono::milliseconds(opt_.openIdleMs));
            if (!n->uploading && due <= now) {
                pick = n;
                break;
            }
            if (!n->uploading) next = std::min(next, due);
            ++it;
        }
        if (dropped) idleCv_.notify_all();
        if (!pick) {
            workCv_.wait_until(lk, next);
            continue;
        }
        pick->uploading = true;
        uploadsInFlight_++;
        pick->cancelUpload = false;
        lk.unlock();
        runUpload(pick);
        lk.lock();
    }
}

void Vfs::runUpload(const NodePtr& n) {
    std::string path;
    uint64_t startGen, size;
    UploadCondition cond;
    {
        std::lock_guard<std::mutex> g(mu_);
        path = pathOfLocked(n.get());
        startGen = n->gen;
        size = n->size;
        if (n->onRemote) cond.expectedVersion = n->version;
        else cond.expectAbsent = true;
    }
    emit("uploadStart", path, std::to_string(size));
    auto began = Clock::now();

    IBackend::Reader reader = [&](uint64_t off, char* buf, size_t len) -> Status {
        if (n->cancelUpload) return Status::Cancelled;
        std::lock_guard<std::mutex> io(n->io);
        {
            std::lock_guard<std::mutex> g(mu_);
            // Every chunk must come from the same generation, otherwise the
            // uploaded object would be a mix of two versions.
            if (n->gen != startGen || n->deleted) return Status::Cancelled;
        }
        Status s = ensureFileOpen(n);
        if (s != Status::Ok) return s;
        if (len == 0) return Status::Ok;
        s = fetchBlocks(n, off / kBlock, (off + len - 1) / kBlock);  // hydrate unmodified parts
        if (s != Status::Ok) return s;
        return n->file.pread(off, buf, len);
    };

    // Host file handoff: the host reads the cache file itself, and the upload
    // may only become visible if no write happened since it started. Every
    // byte must be in the file, except whole parts without local changes when
    // the host can reuse them from the remote version (server-side copy):
    // editing a little of a large file then neither downloads nor resends the rest.
    std::string file;
    Status s = Status::Ok;
    Ranges reuse;
    RemoteEntry out;

    // Written as an exact copy of another cloud file: let the cloud copy it.
    {
        std::lock_guard<std::mutex> g(mu_);
        n->finishNow = false;
    }
    std::string copySrc, copyVer;
    bool copied = false, streamed = false;
    // Went up while it was written: send the rest and make it the file.
    // Otherwise (holes, rewritten, broken off) the whole file is uploaded.
    if (finishStream(n, startGen, size, out) == Status::Ok) {
        streamed = true;
        emit("streamed", path);
    } else if (copySource(n, startGen, size, copySrc, copyVer)) {
        Status cs = backend_->copyFile(copySrc, copyVer, path, cond, out);
        copied = cs == Status::Ok;
        if (copied) emit("copied", path, copySrc);
        // No answer: the cloud may have copied it anyway. Uploading now would
        // meet that copy as a conflict; try again later (the host treats a
        // target that already is the source's version as copied).
        else if (cs == Status::Timeout || cs == Status::Network || cs == Status::Busy) s = cs;
    }

    auto unchanged = [&] {
        std::lock_guard<std::mutex> g(mu_);
        return n->gen == startGen && !n->deleted && !n->cancelUpload;
    };
    auto cancelled = [&] { return !unchanged(); };
    if (backend_->uploadsFromFile() && !copied && !streamed && s == Status::Ok) {
        std::lock_guard<std::mutex> io(n->io);
        if (!unchanged()) s = Status::Cancelled;
        if (s == Status::Ok) s = ensureFileOpen(n);
        uint64_t part = backend_->reusePartSize();
        if (s == Status::Ok && part >= kBlock && part % kBlock == 0 && !cond.expectedVersion.empty()) {
            for (uint64_t p = 0; p < size && s == Status::Ok; p += part) {
                uint64_t pe = std::min(p + part, size);
                bool same = pe <= n->hydrateLimit;  // all of it is remote content ...
                for (uint64_t b = p / kBlock; same && b <= (pe - 1) / kBlock; b++)
                    same = !(b < n->changed.size() && n->changed[b]);  // ... not touched here
                if (!same) s = fetchBlocks(n, p / kBlock, (pe - 1) / kBlock);
                else if (!reuse.empty() && reuse.back().first + reuse.back().second == p)
                    reuse.back().second += pe - p;
                else reuse.emplace_back(p, pe - p);
            }
        } else if (s == Status::Ok && size > 0) {
            s = fetchBlocks(n, 0, (size - 1) / kBlock);
        }
        std::lock_guard<std::mutex> g(mu_);
        file = dataPath(n->cacheId);
    }
    auto doUpload = [&](const std::string& target, const UploadCondition& c, const Ranges& r,
                        RemoteEntry& o) {
        if (backend_->uploadsFromFile())
            return backend_->uploadFile(target, size, file, c, unchanged, cancelled, r, o);
        return backend_->upload(target, size, reader, c, o);
    };

    bool attempted = s == Status::Ok;  // false: the data could not even be gathered
    if (attempted && !copied && !streamed) s = doUpload(path, cond, reuse, out);
    std::string conflictPath;
    if (s == Status::Conflict) {
        // Someone changed the remote file since we based our edit on it. Never
        // overwrite silently: keep both, ours under a "conflict copy" name. The
        // copy needs all of our bytes, so ranges left to the old remote version
        // must be fetched first; if that version is gone, no complete copy can
        // be made and the edit stays local (never upload a copy with holes).
        Status h = Status::Ok;
        if (backend_->uploadsFromFile() && (!reuse.empty() || !attempted)) {
            std::lock_guard<std::mutex> io(n->io);
            if (!unchanged()) h = Status::Cancelled;
            else if (size > 0) h = fetchBlocks(n, 0, (size - 1) / kBlock);
        }
        if (h == Status::Ok) {
            conflictPath = conflictName(path);
            UploadCondition none;
            s = doUpload(conflictPath, none, Ranges{}, out);
        } else {
            if (h == Status::Conflict)
                emit("conflictKept", path,
                     "the remote file changed while it was edited here and the unchanged parts are "
                     "not local, so no conflict copy can be made; the local changes are kept");
            s = h;
        }
    }

    // The remote object is now exactly our content: unchanged blocks that were
    // never fetched can be read from the new version, and nothing differs any more.
    uint64_t localBytes = 0;
    if (s == Status::Ok && conflictPath.empty()) {
        std::lock_guard<std::mutex> io(n->io);
        std::lock_guard<std::mutex> g(mu_);
        n->version = out.version;
        n->onRemote = true;
        if (n->gen == startGen && !n->deleted) {
            n->hydrateLimit = size;
            n->changed.assign(n->changed.size(), false);
            n->copyFrom.clear();
            n->copyDone.clear();
            n->copyPending.clear();
            for (uint64_t b = 0; b < n->valid.size(); b++)
                if (n->valid[b] && b * kBlock < size) localBytes += std::min<uint64_t>(kBlock, size - b * kBlock);
        }
    }

    bool done = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        n->uploading = false;
        bool current = n->gen == startGen && !n->deleted;
        if (s == Status::Ok) {
            n->failures = 0;
            if (n->parent) {
                n->parent->mutSeq++;
                if (!conflictPath.empty()) n->parent->listedAt = staleTime();
            }
            if (conflictPath.empty()) {
                n->onRemote = true;
                n->version = out.version;
            }
            if (current) {
                n->dirty = false;
                n->announced = false;
                pending_.erase(n);
                done = true;
                if (conflictPath.empty()) {
                    // What is local now counts toward the cache limit like
                    // downloaded data (reused parts may never have been fetched).
                    uint64_t prev = n->cachedBytes.exchange(localBytes);
                    cachedBytes_ += localBytes;
                    cachedBytes_ -= prev;
                    touch(n.get());
                }
                if (!conflictPath.empty()) {
                    // Our data went to the copy; this node now mirrors the remote original.
                    n->onRemote = true;
                    n->version.clear();
                    n->stale = true;
                }
            } else if (!n->deleted) {
                scheduleLocked(n, opt_.uploadDelayMs);
            }
        } else if (s == Status::Cancelled) {
            if (!n->deleted && !stopping_) scheduleLocked(n, opt_.uploadDelayMs);
        } else {
            n->failures++;
            int64_t backoff = opt_.retryBaseMs;
            for (int i = 1; i < n->failures && backoff < opt_.retryMaxMs; i++) backoff *= 2;
            if (!isTransient(s)) backoff = opt_.retryMaxMs;  // needs user action; retry slowly
            if (backoff > opt_.retryMaxMs) backoff = opt_.retryMaxMs;
            if (!n->deleted) scheduleLocked(n, static_cast<int>(backoff));
        }
    }
    if (s == Status::Ok) {
        if (done) journalForget(n, true);
        if (!conflictPath.empty()) emit("conflict", path, conflictPath);
        else if (done)  // otherwise a newer version is queued
            emit("uploadDone", path,
                 std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    Clock::now() - began).count()));  // milliseconds
    } else if (s != Status::Cancelled) {
        emit("uploadFailed", path, statusName(s));
    }
    if (done && conflictPath.empty() && !opt_.keepUploaded) {
        // The cloud has it now: no reason to keep a local copy around.
        bool open;
        {
            std::lock_guard<std::mutex> g(mu_);
            open = n->opens > 0;
            if (open) n->dropOnClose = true;
        }
        if (!open) dropCache(n);
    }
    if (s == Status::Ok) maybeEvict();
    // Idle only once the journal and events of this upload are settled: with
    // several workers, an empty queue alone does not mean everything is done.
    {
        std::lock_guard<std::mutex> g(mu_);
        uploadsInFlight_--;
    }
    uploadCv_.notify_all();
    idleCv_.notify_all();
}

// ------------------------------------------------- delete / rename / close ----

Status Vfs::canDelete(OpenFile* h) {
    if (opt_.readOnly) return Status::AccessDenied;
    NodePtr n = h->node;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (n == root_) return Status::AccessDenied;
    }
    if (!n->isDir) return Status::Ok;
    // Always ask the server: a stale cache must not let a non-empty folder go.
    Status s = ensureListed(n, true);
    if (s != Status::Ok && s != Status::NotFound) return s;
    std::lock_guard<std::mutex> g(mu_);
    return n->children.empty() ? Status::Ok : Status::NotEmpty;
}

void Vfs::cleanup(OpenFile* h, bool deleteFile) {
    bool lastWriter = false;
    releaseWriter(h, lastWriter);
    if (!deleteFile) {
        if (lastWriter) finishOnClose(h->node);
        return;
    }
    NodePtr n = h->node;
    if (n->isDir) {
        // FILE_DELETE_ON_CLOSE reaches us without a CanDelete check. Like NTFS,
        // a directory that is not empty is silently kept; so is one whose
        // contents cannot be verified right now.
        Status s = ensureListed(n, true);
        std::string path;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (!n->children.empty() || n->deleted) return;
            path = pathOfLocked(n.get());
        }
        if (s != Status::Ok) {
            emit("deleteFailed", path, statusName(s));
            return;
        }
    }
    std::string path;
    bool onRemote;
    NodePtr parent;
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (n->deleted || n == root_) return;
        // An in-flight upload would recreate the object after we delete it.
        cancelUploadAndWait(lk, n);
        if (n->deleted) return;
        path = pathOfLocked(n.get());
        onRemote = n->onRemote;
        if (n->parent) parent = n->parent->shared_from_this();  // for the failure path below
        detachLocked(n);
    }
    journalForget(n, false);
    if (onRemote) {
        Status s = backend_->remove(path, n->isDir);
        if (s != Status::Ok && s != Status::NotFound) {
            // Cleanup cannot report errors to the application. Surface it to the
            // UI and make the entry reappear instead of pretending it is gone.
            emit("deleteFailed", path, statusName(s));
            std::lock_guard<std::mutex> g(mu_);
            if (parent) parent->listedAt = staleTime();
        }
    }
}

void Vfs::close(OpenFile* h) {
    NodePtr n = h->node;
    bool lastWriter;
    releaseWriter(h, lastWriter);  // Cleanup is only posted for handles that changed something
    delete h;
    bool dirty, deleted;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (--n->opens > 0) return;
        dirty = n->dirty;
        deleted = n->deleted;
    }
    {
        std::lock_guard<std::mutex> io(n->io);
        n->file.close();  // reopened lazily; avoids piling up handles
    }
    if (deleted) {
        dropCache(n);
    } else if (dirty) {
        persist(n);
        std::string path;
        bool announce;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (n->deleted || !n->dirty || isLocalOnlyName(n->name)) return;
            scheduleLocked(n, opt_.uploadDelayMs);  // re-arms the debounce timer
            // The open-file hold-back no longer applies: the effective deadline
            // may have moved earlier even if uploadDue did not.
            workCv_.notify_all();
            announce = !n->announced;
            n->announced = true;
            path = pathOfLocked(n.get());
        }
        if (announce) emit("uploadQueued", path);
    } else {
        bool drop;
        {
            std::lock_guard<std::mutex> g(mu_);
            drop = n->dropOnClose;
            n->dropOnClose = false;
            touch(n.get());
        }
        if (drop) dropCache(n);  // uploaded while it was open
        else maybeEvict();
    }
}

Status Vfs::rename(OpenFile* h, const std::string& to, bool replaceIfExists) {
    if (opt_.readOnly) return Status::AccessDenied;
    NodePtr src = h->node;
    std::string toName = baseName(to);
    if (!validName(toName)) return Status::InvalidName;

    NodePtr dparent;
    Status s = resolve(parentPath(to), dparent);
    if (s == Status::NotFound) s = Status::PathNotFound;
    if (s != Status::Ok) return s;
    if (!dparent->isDir) return Status::PathNotFound;
    s = ensureListed(dparent);
    if (s != Status::Ok) return s == Status::NotFound ? Status::PathNotFound : s;

    std::unique_lock<std::mutex> lk(mu_);
    if (!dparent->children.count(lowerKey(toName))) {
        s = awaitListingLocked(lk, dparent);  // the target may be on a page still coming
        if (s != Status::Ok) return s == Status::NotFound ? Status::PathNotFound : s;
    }
    if (src == root_) return Status::AccessDenied;
    if (src->deleted) return Status::NotFound;
    for (Node* p = dparent.get(); p; p = p->parent)
        if (p == src.get()) return Status::AccessDenied;  // into its own subtree

    // Uploads address objects by path: none may be in flight for anything we move.
    {
        std::vector<NodePtr> sub;
        collectSubtree(src, sub);
        for (auto& x : sub) {
            cancelUploadAndWait(lk, x);
            breakStreamLocked(x.get());  // its stream would end up under the old name
        }
    }
    if (src->deleted || dparent->deleted) return Status::NotFound;

    std::string key = lowerKey(toName);
    NodePtr dest;
    if (auto it = dparent->children.find(key); it != dparent->children.end()) dest = it->second;
    if (dest == src) dest = nullptr;  // case-only rename
    if (dest) {
        if (!replaceIfExists) return Status::Exists;
        if (dest->isDir || src->isDir) return Status::AccessDenied;
        // Open handles on the target are rejected by the kernel driver before
        // we are called. File objects that only live on through a memory
        // mapping still count in `opens` but must not block the replace.
        cancelUploadAndWait(lk, dest);
    }

    std::string from = pathOfLocked(src.get());
    std::string toFull = joinPath(pathOfLocked(dparent.get()), toName);
    bool srcRemote = src->onRemote;
    bool destRemote = dest && dest->onRemote;
    Node* sparent = src->parent;
    lk.unlock();

    if (srcRemote && from != toFull) {
        s = backend_->move(from, toFull, src->isDir, destRemote);
        if (s != Status::Ok) {
            lk.lock();
            if (sparent) sparent->listedAt = staleTime();
            dparent->listedAt = staleTime();
            return s;
        }
    }

    std::vector<NodePtr> toPersist;
    lk.lock();
    if (dest) {
        detachLocked(dest);
        if (!srcRemote && destRemote) {
            // A never-uploaded file takes over an existing remote object: the
            // pending upload must replace it, and a delete must remove it.
            src->onRemote = true;
            src->version = dest->version;
        }
    }
    if (src->parent) {
        src->parent->children.erase(lowerKey(src->name));
        src->parent->mutSeq++;
        if (src->parent->listJob) src->parent->listJob->goneLocally.insert(lowerKey(src->name));
    }
    src->name = toName;
    src->parent = dparent.get();
    dparent->children[key] = src;
    dparent->mutSeq++;
    {
        std::vector<NodePtr> sub;
        collectSubtree(src, sub);
        for (auto& x : sub) {
            if (!x->dirty) continue;
            toPersist.push_back(x);
            // A lock-file name may have become a real one (or the reverse).
            if (isLocalOnlyName(x->name)) pending_.erase(x);
            else if (!pending_.count(x)) scheduleLocked(x, opt_.uploadDelayMs);
        }
    }
    lk.unlock();
    idleCv_.notify_all();

    if (dest) {
        journalForget(dest, false);
        dropCache(dest);
    }
    for (auto& x : toPersist) persist(x);  // journal records carry the path
    return Status::Ok;
}

}  // namespace panfs
