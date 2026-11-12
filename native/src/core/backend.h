// Abstraction of the remote cloud drive. The VFS only talks to this interface,
// so the semantics layer can be tested against an in-memory implementation.
#pragma once
#include <functional>
#include <string>
#include <vector>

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

    // Reads exactly `len` bytes at `off`. When `version` is non-empty the
    // implementation must fail with Status::Conflict if the object changed.
    virtual Status read(const std::string& path, const std::string& version,
                        uint64_t off, size_t len, char* buf) = 0;

    // Pull-style source for uploads; must fill exactly `len` bytes.
    using Reader = std::function<Status(uint64_t off, char* buf, size_t len)>;

    // Creates or replaces a whole object.
    virtual Status upload(const std::string& path, uint64_t size, const Reader& reader,
                          const UploadCondition& cond, RemoteEntry& out) = 0;

    // Fails with Status::Exists when the name is taken.
    virtual Status mkdir(const std::string& path, RemoteEntry& out) = 0;

    virtual Status remove(const std::string& path, bool isDir) = 0;

    // Fails with Status::Exists when `to` exists and overwrite is false.
    virtual Status move(const std::string& from, const std::string& to, bool isDir,
                        bool overwrite) = 0;

    virtual Status quota(uint64_t& totalBytes, uint64_t& usedBytes) = 0;
};

}  // namespace panfs
