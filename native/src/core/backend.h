// Abstraction of the remote cloud drive. The VFS only talks to this interface,
// so the semantics layer can be tested against an in-memory implementation.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "local_file.h"
#include "types.h"

namespace panfs {

struct RemoteEntry {
    std::string name;
    bool isDir = false;
    uint64_t size = 0;
    FileTime ctime = 0;
    FileTime mtime = 0;
    // Opaque token that changes whenever the object content changes.
    std::string version;
};

// (offset, length) byte ranges.
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;

struct UploadCondition {
    // Fail with Status::Conflict when an object already exists at the path.
    bool expectAbsent = false;
    // When non-empty, fail with Status::Conflict unless the current remote
    // version equals this value.
    std::string expectedVersion;
};

class IBackend {
public:
    virtual ~IBackend() = default;

    // Lists a directory completely (the implementation handles paging).
    virtual Status list(const std::string& dir, std::vector<RemoteEntry>& out) = 0;

    // One page (1-based) of a listing, so that a large directory can be shown
    // before all of it arrived. `more`: further pages follow; `total`: entries
    // in the directory if known, else 0. Without paging, page 1 is everything.
    virtual Status listPage(const std::string& dir, int page, std::vector<RemoteEntry>& out,
                            bool& more, uint64_t& total) {
        more = false;
        total = 0;
        out.clear();
        return page == 1 ? list(dir, out) : Status::Ok;
    }

    // Reads exactly `len` bytes at `off`. When `version` is non-empty the
    // implementation must fail with Status::Conflict if the object changed.
    virtual Status read(const std::string& path, const std::string& version,
                        uint64_t off, size_t len, char* buf) = 0;

    // Copies remote bytes [off, off+len) into the local cache file at the same
    // offset. The default goes through memory; the host-backed implementation
    // has the host write `filePath` directly, so no file data crosses the
    // control channel.
    virtual Status readToFile(const std::string& path, const std::string& version, uint64_t off,
                              size_t len, LocalFile& file, const std::string& filePath) {
        (void)filePath;
        std::vector<char> buf(len);
        Status s = read(path, version, off, len, buf.data());
        return s == Status::Ok ? file.pwrite(off, buf.data(), len) : s;
    }

    // Pull-style source for uploads; must fill exactly `len` bytes.
    using Reader = std::function<Status(uint64_t off, char* buf, size_t len)>;

    // Creates or replaces a whole object.
    virtual Status upload(const std::string& path, uint64_t size, const Reader& reader,
                          const UploadCondition& cond, RemoteEntry& out) = 0;

    // Backends that upload straight from the local cache file (uploadFile)
    // instead of pulling bytes through a Reader.
    virtual bool uploadsFromFile() const { return false; }
    // Non-zero when uploadFile can take `reuse` ranges: whole upload parts of
    // this size whose bytes equal the same range of the current remote object
    // (cond.expectedVersion). Those need not be in the cache file; the backend
    // copies them server-side or fetches them itself.
    virtual uint64_t reusePartSize() const { return 0; }
    // Uploads the first `size` bytes of `filePath`. mayCommit() is asked after
    // all data was read and right before the object becomes visible remotely;
    // when it says no the upload must be abandoned with Status::Cancelled (the
    // file changed meanwhile). cancelled() may be polled to stop early.
    // `reuse`: (offset, length) ranges as described at reusePartSize().
    virtual Status uploadFile(const std::string& path, uint64_t size, const std::string& filePath,
                              const UploadCondition& cond, const std::function<bool()>& mayCommit,
                              const std::function<bool()>& cancelled, const Ranges& reuse,
                              RemoteEntry& out) {
        (void)path, (void)size, (void)filePath, (void)cond, (void)mayCommit, (void)cancelled,
            (void)reuse, (void)out;
        return Status::Unknown;
    }

    // Server-side copy of the remote file `from` (which must still be version
    // `fromVersion`) to `to`, honouring cond for `to`. Status::Unknown when not
    // supported: the caller uploads the data instead.
    virtual Status copyFile(const std::string& from, const std::string& fromVersion,
                            const std::string& to, const UploadCondition& cond, RemoteEntry& out) {
        (void)from, (void)fromVersion, (void)to, (void)cond, (void)out;
        return Status::Unknown;
    }

    // Streaming upload: the file goes up part by part while it is still being
    // written, so a copy into the drive moves at upload speed and finishes
    // when the cloud has the file. Parts are streamPartSize() bytes (the last
    // one may be shorter), numbered from 1, read by the backend from `file`
    // (the cache file). 0: not supported.
    virtual uint64_t streamPartSize() const { return 0; }
    // `sizeHint`: the expected size (the file may still grow).
    virtual Status streamOpen(const std::string& path, const std::string& file, uint64_t sizeHint,
                              const UploadCondition& cond, std::string& streamId) {
        (void)path, (void)file, (void)sizeHint, (void)cond, (void)streamId;
        return Status::Unknown;
    }
    virtual Status streamPart(const std::string& streamId, int part, uint64_t off, uint64_t len) {
        (void)streamId, (void)part, (void)off, (void)len;
        return Status::Unknown;
    }
    // Makes the parts sent the file, `size` bytes, honouring the open's condition.
    virtual Status streamFinish(const std::string& streamId, uint64_t size, RemoteEntry& out) {
        (void)streamId, (void)size, (void)out;
        return Status::Unknown;
    }
    // Drops the stream and what was sent (best effort).
    virtual void streamAbort(const std::string& streamId) { (void)streamId; }

    // Fails with Status::Exists when the name is taken.
    virtual Status mkdir(const std::string& path, RemoteEntry& out) = 0;

    virtual Status remove(const std::string& path, bool isDir) = 0;

    // Fails with Status::Exists when `to` exists and overwrite is false.
    virtual Status move(const std::string& from, const std::string& to, bool isDir,
                        bool overwrite) = 0;

    virtual Status quota(uint64_t& totalBytes, uint64_t& usedBytes) = 0;
};

}  // namespace panfs
