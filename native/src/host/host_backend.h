// IBackend implemented by the host process (J-AIDE) over JSON-RPC: panfs owns
// the file system model, the host owns the cloud API (HTTP, login, retries).
//
// File contents never travel over the control channel. For a read, the host
// writes the requested range straight into panfs's cache file; for an upload it
// reads the cache file itself. See README "与宿主的协议" for the wire format.
#pragma once
#include <atomic>
#include <map>
#include <mutex>

#include "../core/backend.h"
#include "../rpc/jsonrpc.h"

namespace panfs {

class HostBackend : public IBackend {
public:
    explicit HostBackend(rpc::Server& peer);
    // Registers the host -> panfs "upload/commit" method on the peer.
    void attach();
    // The host can reuse unchanged parts of this size (initialize capability).
    void setReusePartSize(uint64_t bytes) { reusePartSize_ = bytes; }
    void setStreamPartSize(uint64_t bytes) { streamPartSize_ = bytes; }

    int metaTimeoutMs = 60000;
    int readTimeoutMs = 120000;

    Status list(const std::string& dir, std::vector<RemoteEntry>& out) override;
    Status listPage(const std::string& dir, int page, std::vector<RemoteEntry>& out, bool& more,
                    uint64_t& total) override;
    Status read(const std::string& path, const std::string& version, uint64_t off, size_t len,
                char* buf) override;  // unsupported: use readToFile
    Status readToFile(const std::string& path, const std::string& version, uint64_t off,
                      size_t len, LocalFile& file, const std::string& filePath) override;
    Status upload(const std::string& path, uint64_t size, const Reader& reader,
                  const UploadCondition& cond, RemoteEntry& out) override;  // unsupported
    bool uploadsFromFile() const override { return true; }
    uint64_t reusePartSize() const override { return reusePartSize_; }
    uint64_t streamPartSize() const override { return streamPartSize_; }
    Status streamOpen(const std::string& path, const std::string& file, uint64_t sizeHint,
                      const UploadCondition& cond, std::string& streamId) override;
    Status streamPart(const std::string& streamId, int part, uint64_t off, uint64_t len) override;
    Status streamFinish(const std::string& streamId, uint64_t size, RemoteEntry& out) override;
    void streamAbort(const std::string& streamId) override;
    Status uploadFile(const std::string& path, uint64_t size, const std::string& filePath,
                      const UploadCondition& cond, const std::function<bool()>& mayCommit,
                      const std::function<bool()>& cancelled, const Ranges& reuse,
                      RemoteEntry& out) override;
    Status copyFile(const std::string& from, const std::string& fromVersion, const std::string& to,
                    const UploadCondition& cond, RemoteEntry& out) override;
    Status mkdir(const std::string& path, RemoteEntry& out) override;
    Status remove(const std::string& path, bool isDir) override;
    Status move(const std::string& from, const std::string& to, bool isDir,
                bool overwrite) override;
    Status quota(uint64_t& totalBytes, uint64_t& usedBytes) override;

    // Host error reason (a Status name such as "NotFound") -> Status.
    static Status statusFromReason(const std::string& reason);

private:
    Status toStatus(const rpc::CallResult& r) const;
    static RemoteEntry toEntry(const rpc::json& j);

    rpc::Server& peer_;
    std::mutex mu_;
    std::map<std::string, std::function<bool()>> commits_;  // uploadId -> mayCommit
    std::atomic<uint64_t> nextUpload_{1};
    std::atomic<uint64_t> reusePartSize_{0};
    std::atomic<uint64_t> streamPartSize_{0};
};

}  // namespace panfs
