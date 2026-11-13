// The panfs application: JSON-RPC methods (initialize, mount, unmount, ...),
// the mounted Vfs + WinFsp host, and the backend. Transport-agnostic: panfs.exe
// wires it to stdin/stdout, the Node addon (panfs.node) to function calls.
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "../core/vfs.h"
#include "../host/host_backend.h"
#include "../rpc/jsonrpc.h"
#include "../winfsp/fs_host.h"

namespace panfs {

struct AppConfig {
    VfsOptions vfs;
    FsHostOptions host;
    bool mem = false;  // in-memory demo backend instead of the host
};

class SerialQueue;

class App {
public:
    // send: writes one message to the host (any thread). onExit: the host asked
    // the process to end (shutdown finished, or the "exit" notification).
    App(AppConfig cfg, rpc::Server::Send send, std::function<void()> onExit);
    ~App();

    rpc::Server& server() { return server_; }
    // stdin closed / "exit" / Ctrl+C / addon unloaded: unmount without waiting
    // for uploads.
    void emergencyStop();

private:
    struct Mounted;
    std::shared_ptr<Mounted> current();
    void registerMethods();
    void initialize(const rpc::json& p, const rpc::Responder& r);
    void status(const rpc::Responder& r);
    void mount(const rpc::json& p, const rpc::Responder& r);
    size_t unmountLocked(int flushTimeoutMs);

    AppConfig cfg_;
    rpc::Server server_;
    std::function<void()> onExit_;
    bool winfsp_ = false;
    std::shared_ptr<IBackend> backend_;
    std::shared_ptr<HostBackend> hostBackend_;  // when backend_ is the host

    std::timed_mutex lifeMu_;  // serialises mount / unmount / shutdown
    std::mutex stateMu_;       // guards mounted_
    std::shared_ptr<Mounted> mounted_;
    std::atomic<bool> shuttingDown_{false};
    std::unique_ptr<SerialQueue> queue_;
};

}  // namespace panfs
