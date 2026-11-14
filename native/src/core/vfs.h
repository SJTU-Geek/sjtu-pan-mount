// The semantics layer: turns whole-object cloud storage into a file system with
// partial reads, random writes, overwrite, delete and rename.
//
// Locking rules (important):
//   * mu_      guards the tree and all node metadata.
//   * Node::io guards a node's local cache file, block bitmap and hydrateLimit.
//   * Lock order is io -> mu_. Never take io while holding mu_.
//   * No backend (network) call is ever made while holding mu_.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "backend.h"
#include "local_file.h"
#include "types.h"

namespace panfs {

struct VfsOptions {
    std::string cacheDir;                 // UTF-8 path; must be writable
    uint64_t cacheLimit = 4ull << 30;     // soft limit for clean cached data
    int cacheIdleMs = 60000;              // drop clean cache of files unused this long (0 = keep)
    bool keepUploaded = false;            // keep a file's local copy after uploading it
    int dirTtlMs = 10000;                 // directory listing freshness
    int uploadDelayMs = 2000;             // debounce after the last close
    int openIdleMs = 30000;               // upload a file that stays open once unmodified this long
    int uploadWorkers = 6;                // files uploaded concurrently (6 ~ a browser per host)
    int listWorkers = 4;                  // pages of large directory listings fetched concurrently
    // Streaming uploads (backends with streamPartSize()): a file being written
    // waits while this many parts are still on their way, ...
    int streamWindowParts = 4;
    int streamWorkers = 8;                // parts in flight over all files
    int maxStreams = 4;                   // files streaming at once (others upload after close)
    int streamFinishWaitMs = 600000;      // ... and closing it waits for the upload this long at most
    int retryBaseMs = 2000;
    int retryMaxMs = 300000;
    bool readOnly = false;
};

struct FileInfo {
    bool isDir = false;
    uint64_t size = 0;
    FileTime ctime = 0;
    FileTime mtime = 0;
    uint64_t id = 0;
    // Host-defined attribute bits and preallocated size. The cloud cannot store
    // either, so they only live for the mount session. hasAttrs == false means
    // "never set": the host shows its default.
    uint32_t attrs = 0;
    bool hasAttrs = false;
    uint64_t alloc = 0;
};

struct DirEntry {
    std::string name;
    FileInfo info;
};

// Asynchronous notifications for the UI (upload progress, failures, ...).
struct Event {
    std::string type;    // uploadQueued|uploadStart|uploadDone|uploadFailed|conflict|
                         // deleteFailed|recovered|recoverFailed
    std::string path;
    std::string detail;
    size_t pending = 0;  // files still waiting for upload after this event
};

// A change Windows should hear about, so that an Explorer window showing the
// directory updates: more pages of a large listing arriving, or changes made
// in the cloud found by a refresh. (Local changes Windows knows already.)
struct DirChange {
    enum Kind { Added, Removed, Modified };
    Kind kind = Added;
    std::string path;
    bool isDir = false;
};

struct Node;
using NodePtr = std::shared_ptr<Node>;
struct ListJob;
struct UploadStream;

// Who opens a file (WinFsp tells the process and the granted access). Lets the
// Vfs recognise a process copying one cloud file into a new one.
struct Opener {
    uint32_t pid = 0;
    bool readsData = false;
    bool writesData = false;
};

// A cloud file a newly written file may turn out to be an exact copy of.
struct CopyCandidate {
    std::weak_ptr<Node> node;
    std::string version;
    uint64_t size = 0;
};

struct OpenFile {
    NodePtr node;
    Opener who;
    bool writer = false;  // counted in the node's writers
};

class Vfs {
public:
    static constexpr uint64_t kBlock = 1ull << 20;
    // Sequential reads double the read-ahead window up to this many blocks;
    // one ranged request costs ~30 ms of latency, so big windows matter.
    static constexpr uint32_t kMaxReadAhead = 16;

    Vfs(std::shared_ptr<IBackend> backend, VfsOptions opt,
        std::function<void(const Event&)> onEvent = {});
    ~Vfs();

    Status start();
    void stop();

    Status getInfo(const std::string& path, FileInfo& info);
    Status open(const std::string& path, OpenFile*& h, FileInfo& info, const Opener& who = {});
    Status create(const std::string& path, bool directory, OpenFile*& h, FileInfo& info,
                  uint32_t attrs = 0, uint64_t alloc = 0, const Opener& who = {});
    // Truncate-to-zero on an open file (CREATE_ALWAYS / TRUNCATE_EXISTING / supersede).
    // replaceAttrs: attributes become `attrs`; otherwise `attrs` are added.
    Status overwrite(OpenFile* h, FileInfo& info, uint32_t attrs = 0, bool replaceAttrs = false,
                     uint64_t alloc = 0);
    Status read(OpenFile* h, uint64_t off, size_t len, char* buf, size_t& transferred);
    // constrained: the write may not extend the file (paging I/O).
    Status write(OpenFile* h, uint64_t off, size_t len, const char* buf, bool toEof,
                 bool constrained, size_t& transferred, FileInfo& info);
    Status setSize(OpenFile* h, uint64_t newSize, FileInfo& info);
    // Allocation below the file size truncates the file (NTFS semantics).
    Status setAllocation(OpenFile* h, uint64_t alloc, FileInfo& info);
    Status setAttributes(OpenFile* h, uint32_t attrs, FileInfo& info);
    // 0 means "leave unchanged".
    Status setTimes(OpenFile* h, FileTime ctime, FileTime mtime, FileInfo& info);
    Status flush(OpenFile* h);
    Status info(OpenFile* h, FileInfo& info);
    // Current path of an open file with the exact case stored remotely.
    std::string pathOf(OpenFile* h);
    Status canDelete(OpenFile* h);
    // deleteFile: the handle was marked for deletion; performs the delete.
    void cleanup(OpenFile* h, bool deleteFile);
    void close(OpenFile* h);
    Status rename(OpenFile* h, const std::string& to, bool replaceIfExists);
    // Entries sorted by name (byte order). Does not include "." / "..".
    Status readDir(OpenFile* h, std::vector<DirEntry>& out);
    Status volumeInfo(uint64_t& total, uint64_t& free);

    size_t pendingUploads();
    // The volume is gone (unmounted): no handle can write any more, so files
    // that were still open are uploaded right away.
    void releaseHandles();
    // Blocks until the upload queue is empty; returns false on timeout.
    bool waitIdle(int timeoutMs);
    // Forces all directory listings to be refetched on next access.
    void invalidateAll();
    // Retries uploads that are backing off after a failure now, e.g. after the
    // user logged in again. Keeps the failure count, so a repeat failure still backs off.
    void retryFailedUploads();
    // Receives batches of directory changes, from any thread, with no lock held.
    void setChangeListener(std::function<void(const std::vector<DirChange>&)> fn);

private:
    using Clock = std::chrono::steady_clock;
    // "Listed long ago": older than any directory TTL. Not time_point{}: that is
    // the clock's epoch (boot time), which is recent on a machine that just started.
    static Clock::time_point staleTime() { return Clock::now() - std::chrono::hours(24 * 366); }

    Status resolve(const std::string& path, NodePtr& out);
    Status ensureListed(const NodePtr& dir, bool force = false);
    // Merges a complete listing; `changes` (if given) receives what differs.
    void mergeListing(const NodePtr& dir, const std::vector<RemoteEntry>& ents, bool raced,
                      std::vector<DirChange>* changes = nullptr);
    void mergeEntryLocked(const NodePtr& dir, const RemoteEntry& e, const std::string& key,
                          std::vector<DirChange>* changes);
    // Large directories (SJTU-Geek/J-AIDE#83): the first page is shown at once,
    // the others are fetched in the background and merged as they arrive.
    void mergePageLocked(const NodePtr& dir, ListJob& job, const std::vector<RemoteEntry>& ents,
                         std::vector<DirChange>* changes);
    void finishListLocked(const NodePtr& dir, const std::shared_ptr<ListJob>& job,
                          std::vector<DirChange>* changes);
    void endListLocked(const NodePtr& dir, const std::shared_ptr<ListJob>& job, Status s);
    // Before answering "no such name" for a directory still being listed.
    Status awaitListingLocked(std::unique_lock<std::mutex>& lk, const NodePtr& dir);
    void listerLoop();
    void notifyChanges(const std::vector<DirChange>& changes);

    // Streaming uploads (SJTU-Geek/J-AIDE#84).
    Status writeLocked(const NodePtr& n, uint64_t off, size_t len, const char* buf, bool toEof,
                       bool constrained, size_t& transferred, FileInfo& info,
                       std::shared_ptr<UploadStream>& opening);
    void noteStreamWriteLocked(const NodePtr& n, uint64_t off, uint64_t len,
                               std::shared_ptr<UploadStream>& opening);  // io and mu_ held
    void openStream(const NodePtr& n, const std::shared_ptr<UploadStream>& st);
    void pumpStreamLocked(const NodePtr& n);
    void breakStreamLocked(Node* n);
    void retireStreamLocked(UploadStream& st);
    void awaitStreamWindow(const NodePtr& n);
    Status finishStream(const NodePtr& n, uint64_t gen, uint64_t size, RemoteEntry& out);
    void finishOnClose(const NodePtr& n);
    void releaseWriter(OpenFile* h, bool& last);
    void streamLoop();
    std::string pathOfLocked(const Node* n) const;
    void fillInfoLocked(const Node* n, FileInfo& info) const;
    void detachLocked(const NodePtr& n);
    void cancelUploadAndWait(std::unique_lock<std::mutex>& lk, const NodePtr& n);
    // Returns true when the node was not queued before.
    bool scheduleLocked(const NodePtr& n, int delayMs);
    // Bookkeeping after a content change; mu_ held.
    void modifiedLocked(const NodePtr& n);
    // Before the cache file's bytes change; n->io held, mu_ not held.
    void bumpGen(const NodePtr& n);

    // Data plane helpers; caller holds n->io.
    Status ensureFileOpen(const NodePtr& n);
    void applyStale(const NodePtr& n);
    bool needsFetch(const Node* n, uint64_t block) const;
    Status fetchBlocks(const NodePtr& n, uint64_t b0, uint64_t b1);
    void markValid(Node* n, uint64_t b0, uint64_t b1);
    void markChanged(Node* n, uint64_t b0, uint64_t b1);
    void dropCache(const NodePtr& n);

    // Journal I/O of a node is serialised by its io mutex; see persist().
    void persist(const NodePtr& n);
    // requireClean: keep the record if the node became dirty again meanwhile.
    void journalForget(const NodePtr& n, bool requireClean);
    std::string dataPath(const std::string& cacheId) const;
    std::string journalPath(const std::string& cacheId) const;
    void recoverJournal();

    void workerLoop(bool recover);
    void runUpload(const NodePtr& n);
    void maybeEvict();
    void emit(const std::string& type, const std::string& path, const std::string& detail = "");

    std::shared_ptr<IBackend> backend_;
    VfsOptions opt_;
    std::function<void(const Event&)> onEvent_;

    std::mutex mu_;
    NodePtr root_;
    uint64_t nextId_ = 2;
    uint64_t cacheSeq_ = 0;
    std::string sessionTag_;
    std::set<NodePtr> pending_;
    std::list<std::weak_ptr<Node>> cached_;
    std::atomic<uint64_t> useTick_{0};  // recency for cache eviction
    void touch(Node* n);
    // Copy recognition (SJTU-Geek/J-AIDE#85).
    std::map<uint32_t, std::vector<CopyCandidate>> readers_;  // per process, cloud files open for reading (mu_)
    void noteReaderLocked(const NodePtr& n, uint32_t pid);
    std::vector<CopyCandidate> readersOfLocked(uint32_t pid);
    void checkCopy(Node* n, uint64_t off, const char* buf, size_t len);  // caller holds n->io
    bool copySource(const NodePtr& n, uint64_t gen, uint64_t size, std::string& from,
                    std::string& fromVersion);
    void janitorLoop();
    void dropIdleCaches(bool all);
    std::thread janitor_;
    std::condition_variable janitorCv_;
    std::atomic<uint64_t> cachedBytes_{0};
    std::condition_variable workCv_;
    std::condition_variable uploadCv_;
    std::condition_variable idleCv_;
    bool stopping_ = false;
    bool unmounted_ = false;
    int uploadsInFlight_ = 0;  // picked by a worker and not fully finished (journal, events)
    bool started_ = false;
    std::vector<std::thread> workers_;

    struct PageTask {
        NodePtr dir;
        std::shared_ptr<ListJob> job;
        int page = 0;
    };
    std::deque<PageTask> listQueue_;
    std::condition_variable listWorkCv_, listDoneCv_;
    std::vector<std::thread> listers_;
    std::mutex changeMu_;
    std::function<void(const std::vector<DirChange>&)> onChange_;

    struct StreamTask {
        NodePtr node;
        std::shared_ptr<UploadStream> stream;
        int part = 0;
        uint64_t off = 0, len = 0;
        std::string abortId;  // set: drop that stream instead
    };
    std::deque<StreamTask> streamQueue_;
    std::condition_variable streamWorkCv_, streamCv_;
    std::vector<std::thread> streamers_;
    int activeStreams_ = 0;

    uint64_t quotaTotal_ = 0, quotaUsed_ = 0;
    Clock::time_point quotaAt_{};
    bool quotaValid_ = false;
};

}  // namespace panfs
