// In-memory IBackend used by the unit tests (with fault injection and counters).
#pragma once
#include <atomic>
#include <map>
#include <mutex>
#include <string>

#include "backend.h"

namespace panfs {

class MemBackend : public IBackend {
public:
    MemBackend();

    Status list(const std::string& dir, std::vector<RemoteEntry>& out) override;
    Status listPage(const std::string& dir, int page, std::vector<RemoteEntry>& out, bool& more,
                    uint64_t& total) override;
    Status read(const std::string& path, const std::string& version, uint64_t off, size_t len,
                char* buf) override;
    Status copyFile(const std::string& from, const std::string& fromVersion, const std::string& to,
                    const UploadCondition& cond, RemoteEntry& out) override;
    // Server-side read for a fake host's "copy part": not a download, so it
    // is not counted in readCalls / readBytes and ignores injected faults.
    Status copyRange(const std::string& path, const std::string& version, uint64_t off, size_t len,
                     char* buf);
    Status upload(const std::string& path, uint64_t size, const Reader& reader,
                  const UploadCondition& cond, RemoteEntry& out) override;
    uint64_t streamPartSize() const override { return streamPartBytes.load(); }
    Status streamOpen(const std::string& path, const std::string& file, uint64_t sizeHint,
                      const UploadCondition& cond, std::string& streamId) override;
    Status streamPart(const std::string& streamId, int part, uint64_t off, uint64_t len) override;
    Status streamFinish(const std::string& streamId, uint64_t size, RemoteEntry& out) override;
    void streamAbort(const std::string& streamId) override;
    Status mkdir(const std::string& path, RemoteEntry& out) override;
    Status remove(const std::string& path, bool isDir) override;
    Status move(const std::string& from, const std::string& to, bool isDir,
                bool overwrite) override;
    Status quota(uint64_t& totalBytes, uint64_t& usedBytes) override;

    // Final step of an upload whose bytes were read elsewhere (the fake host of
    // the file-handoff tests): checks the condition and stores `data`.
    Status commitData(const std::string& path, const std::string& data,
                      const UploadCondition& cond, RemoteEntry& out);

    // ---- test helpers (act as "another client" changing the remote) ----
    void put(const std::string& path, const std::string& data);
    void putDir(const std::string& path);
    bool exists(const std::string& path);
    bool get(const std::string& path, std::string& data);
    void erase(const std::string& path);
    std::vector<std::string> paths();

    // The next call of `op` ("list","read","upload","copy","mkdir","remove","move")
    // fails with `s`; `times` < 0 means until cleared.
    void failNext(const std::string& op, Status s, int times = 1);
    void clearFailures();

    std::atomic<int> listCalls{0}, readCalls{0}, uploadCalls{0}, removeCalls{0}, moveCalls{0},
        copyCalls{0};
    std::atomic<uint64_t> readBytes{0};
    std::atomic<int> uploadChunkDelayMs{0};
    std::atomic<int> copyDropReplies{0};  // copies that succeed but answer Timeout
    std::atomic<int> readDelayMs{0};      // slow downloads
    std::atomic<int> listPageSize{0};     // > 0: listings come in pages of this size
    std::atomic<int> listDelayMs{0};      // per listing request, before it is served
    std::atomic<int> listReplyDelayMs{0}; // per listing request, after (the answer ages)
    // Streaming uploads: part size (0 = not supported), a delay per part, and counters.
    std::atomic<uint64_t> streamPartBytes{0};
    std::atomic<int> streamPartDelayMs{0};
    std::atomic<int> streamOpens{0}, streamParts{0}, streamFinishes{0}, streamAborts{0};
    std::atomic<int> streamPartsActive{0}, maxStreamPartsActive{0};
    size_t openStreams();
    int listCallsFor(const std::string& dir);  // listing requests for one directory
    std::atomic<int> activeUploads{0}, maxActiveUploads{0};
    uint64_t quotaTotal = 100ull << 30;

private:
    struct Stream {
        std::string path, file;
        UploadCondition cond;
        std::map<int, std::string> parts;
    };
    std::map<std::string, Stream> streams_;
    std::map<std::string, int> listCallsByDir_;
    int nextStream_ = 1;
    Status checkTargetLocked(const std::string& path, const UploadCondition& cond);
    struct Obj {
        bool isDir = false;
        std::string data;
        uint64_t ver = 0;
        FileTime ctime = 0, mtime = 0;
    };
    struct Fault {
        Status s;
        int times;
    };
    Status fault(const std::string& op);
    RemoteEntry entryOf(const std::string& path, const Obj& o) const;

    std::mutex mu_;
    std::map<std::string, Obj> objs_;  // key: absolute path, "/" is the root
    std::map<std::string, Fault> faults_;
    uint64_t nextVer_ = 1;
};

}  // namespace panfs
