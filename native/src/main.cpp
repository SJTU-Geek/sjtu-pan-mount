// panfs.exe — mounts the SJTU cloud drive as a local disk through WinFsp.
//
// panfs owns the file system model (caching, write-back, semantics); the host
// application (J-AIDE) owns the cloud: login, HTTP, retries. They talk JSON-RPC
// 2.0 in both directions, one message per line on stdin / stdout (stderr
// carries free-form logs). File contents never cross that channel: for
// remote/read the host writes the range straight into panfs's cache file, for
// remote/upload it reads the cache file. See README "与宿主的协议".
//
//   host -> panfs: initialize, mount, status, refresh, unmount, shutdown
//   panfs -> host: remote/list, remote/read, remote/upload, remote/mkdir,
//                  remote/remove, remote/move, remote/quota
//   host -> panfs: upload/commit (asked right before an upload is confirmed)
//
// Closing stdin (or the "exit" notification) unmounts without waiting for
// uploads and exits, so the drive never outlives the host. Unfinished uploads
// stay in the journal and resume on the next start.
#include <winfsp/winfsp.h>

#include <fcntl.h>
#include <io.h>
#include <shlobj.h>
#include <winnetwk.h>
#pragma comment(lib, "mpr.lib")

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "../third_party/nlohmann/json.hpp"
#include "core/mem_backend.h"
#include "core/vfs.h"
#include "host/host_backend.h"
#include "rpc/jsonrpc.h"
#include "version.h"
#include "winfsp/fs_host.h"

using namespace panfs;
using json = nlohmann::json;

namespace {

std::mutex g_outMu;
HANDLE g_exitEvent = nullptr;

void writeMessage(const json& j) {
    std::string line = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    std::lock_guard<std::mutex> g(g_outMu);
    fwrite(line.data(), 1, line.size(), stdout);
    fflush(stdout);
}

BOOL WINAPI consoleHandler(DWORD) {
    if (g_exitEvent) SetEvent(g_exitEvent);
    return TRUE;
}

std::wstring defaultCacheDir() {
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)) && p) dir = p;
    if (p) CoTaskMemFree(p);
    if (dir.empty()) dir = L".";
    return dir + L"\\sjtu-pan-mount\\cache";
}

void fillDemo(MemBackend& be) {
    be.putDir("/文档");
    be.putDir("/空文件夹");
    be.put("/readme.txt", "panfs demo volume (in-memory backend)\r\n");
    be.put("/文档/hello.txt", "你好，交大云盘\r\n");
    std::string big(5 * 1024 * 1024 + 123, '\0');
    for (size_t i = 0; i < big.size(); i++) big[i] = static_cast<char>('a' + (i * 7 + i / 4096) % 26);
    be.put("/文档/big.bin", big);
}

// --list-drives: drive letters a mount can use, as one JSON line. Letters of
// remembered network connections that are not connected right now count as
// used: Windows would reconnect them.
void listDrives() {
    DWORD mask = GetLogicalDrives();
    json free = json::array(), used = json::array();
    for (int i = 2; i < 26; i++) {  // C: .. Z: (A: and B: are left alone)
        wchar_t local[3] = {static_cast<wchar_t>(L'A' + i), L':', 0};
        bool taken = (mask & (1u << i)) != 0;
        if (!taken) {
            wchar_t remote[1024];
            DWORD len = 1024;
            DWORD r = WNetGetConnectionW(local, remote, &len);
            taken = r == NO_ERROR || r == ERROR_CONNECTION_UNAVAIL || r == ERROR_MORE_DATA;
        }
        (taken ? used : free).push_back(std::string{static_cast<char>('A' + i), ':'});
    }
    // globalMount: drives can be created for all logon sessions (see FsHostOptions::global).
    writeMessage({{"free", free}, {"used", used}, {"globalMount", globalMountAllowed()}});
}

void usage() {
    fputs(
        "panfs.exe [options]   (controlled with JSON-RPC 2.0 over stdin/stdout)\n"
        "  --cache-dir <dir>      local cache (default: %LOCALAPPDATA%\\sjtu-pan-mount\\cache)\n"
        "  --cache-limit-mb <n>   soft limit for cached remote data (default 4096)\n"
        "  --cache-idle-ms <n>    drop the local copy of files unused this long (default 60000)\n"
        "  --keep-uploaded        keep a file's local copy after it was uploaded\n"
        "  --dir-ttl-ms <n>       directory listing freshness (default 10000)\n"
        "  --upload-delay-ms <n>  wait after the last close before uploading (default 2000)\n"
        "  --upload-workers <n>   files uploaded concurrently (default 6)\n"
        "  --recall-attr          flag files as recall-on-data-access (no Explorer thumbnails)\n"
        "  --debug-log <file>     write a WinFsp request trace\n"
        "  --mem                  use an in-memory demo backend instead of the host\n"
        "  --list-drives          print the drive letters a mount can use and exit\n"
        "  --version              print the version and exit\n",
        stderr);
}

uint64_t toU64(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 10); }

// Vfs events -> JSON-RPC notifications with structured parameters.
void forwardEvent(rpc::Server& srv, const Event& e) {
    json p = {{"path", e.path}, {"pendingUploads", e.pending}};
    if (e.type == "uploadQueued") {
        srv.notify("upload/queued", p);
    } else if (e.type == "uploadStart") {
        p["size"] = toU64(e.detail);
        srv.notify("upload/started", p);
    } else if (e.type == "uploadDone") {
        p["durationMs"] = toU64(e.detail);
        srv.notify("upload/done", p);
    } else if (e.type == "uploadFailed") {
        p["reason"] = e.detail;
        srv.notify("upload/failed", p);
    } else if (e.type == "copied") {
        p["from"] = e.detail;  // copied server-side instead of uploaded
        srv.notify("upload/copied", p);
    } else if (e.type == "conflict") {
        p["savedAs"] = e.detail;
        srv.notify("file/conflict", p);
    } else if (e.type == "deleteFailed") {
        p["reason"] = e.detail;
        srv.notify("file/deleteFailed", p);
    } else if (e.type == "recovered") {
        srv.notify("journal/recovered", p);
    } else if (e.type == "recoverFailed") {
        p["reason"] = e.detail;
        srv.notify("journal/recoverFailed", p);
    } else {
        srv.notify("log", {{"level", "warn"}, {"message", e.detail}, {"path", e.path}});
    }
}

// Runs mount / unmount / shutdown one after another on its own thread, so a
// long upload flush never blocks status requests or the replies that
// in-flight uploads are waiting for.
class SerialQueue {
public:
    SerialQueue() : thread_([this] { run(); }) {}
    ~SerialQueue() { thread_.detach(); }  // the process ends with ExitProcess
    void post(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> g(mu_);
            tasks_.push_back(std::move(task));
        }
        cv_.notify_one();
    }

private:
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return !tasks_.empty(); });
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    std::thread thread_;
};

struct Config {
    VfsOptions vfs;
    FsHostOptions host;
    bool mem = false;
};

class App {
public:
    explicit App(Config cfg) : cfg_(std::move(cfg)), server_(writeMessage) {
        winfsp_ = FsHost::loadWinFsp();
        if (cfg_.mem) {
            auto be = std::make_shared<MemBackend>();
            fillDemo(*be);
            backend_ = be;
        } else {
            hostBackend_ = std::make_shared<HostBackend>(server_);
            hostBackend_->attach();  // host -> panfs "upload/commit"
            backend_ = hostBackend_;
        }
        registerMethods();
    }

    rpc::Server& server() { return server_; }

    // stdin closed / "exit" / Ctrl+C: unmount without waiting for uploads.
    void emergencyStop() {
        server_.disconnect();  // calls waiting for the host fail now instead of timing out
        // A running flush holds lifeMu_ for at most its timeout; do not wait forever.
        std::unique_lock<std::timed_mutex> lk(lifeMu_, std::defer_lock);
        if (lk.try_lock_for(std::chrono::seconds(5))) unmountLocked(0);
    }

private:
    struct Mounted {
        std::shared_ptr<Vfs> vfs;
        std::shared_ptr<FsHost> host;
        std::string mountPoint;
    };

    std::shared_ptr<Mounted> current() {
        std::lock_guard<std::mutex> g(stateMu_);
        return mounted_;
    }

    void registerMethods() {
        server_.on("initialize", [this](const json& p, const rpc::Responder& r) { initialize(p, r); },
                   true);
        server_.on("exit", [](const json&, const rpc::Responder&) { SetEvent(g_exitEvent); }, true);
        server_.on("status", [this](const json&, const rpc::Responder& r) { status(r); });
        server_.on("refresh", [this](const json&, const rpc::Responder& r) {
            if (auto m = current()) {
                m->vfs->invalidateAll();
                m->vfs->retryFailedUploads();  // e.g. the user just logged in again
            }
            r.ok();
        });
        server_.on("mount", [this](const json& p, const rpc::Responder& r) {
            queue_.post([this, p, r] { mount(p, r); });
        });
        server_.on("unmount", [this](const json& p, const rpc::Responder& r) {
            int64_t flush = 0;
            if (!rpc::getInt(p, "flushTimeoutMs", flush, false, r)) return;
            queue_.post([this, flush, r] {
                std::lock_guard<std::timed_mutex> lk(lifeMu_);
                if (!current()) return r.failReason("notMounted", "the drive is not mounted");
                size_t pending = unmountLocked(static_cast<int>(flush));
                r.ok({{"pendingUploads", pending}});
            });
        });
        server_.on("shutdown", [this](const json& p, const rpc::Responder& r) {
            int64_t flush = 0;
            if (!rpc::getInt(p, "flushTimeoutMs", flush, false, r)) return;
            shuttingDown_ = true;
            queue_.post([this, flush, r] {
                size_t pending = 0;
                {
                    std::lock_guard<std::timed_mutex> lk(lifeMu_);
                    pending = unmountLocked(static_cast<int>(flush));
                }
                r.ok({{"pendingUploads", pending}});
                SetEvent(g_exitEvent);  // exit once the reply is written
            });
        });
    }

    void initialize(const json& p, const rpc::Responder& r) {
        if (server_.initialized()) {
            return r.fail(rpc::kInvalidRequest, "already initialized");
        }
        int64_t version = 0;
        if (!rpc::getInt(p, "protocolVersion", version, true, r)) return;
        if (version != rpc::kProtocolVersion) {
            return r.failReason("unsupportedProtocol",
                                "protocol version " + std::to_string(version) + " is not supported",
                                {{"supported", json::array({rpc::kProtocolVersion})}});
        }
        // The host can reuse unchanged upload parts (server-side copy): it tells
        // us its part size, a multiple of our 1 MiB block.
        uint64_t partSize = 0, streamPart = 0;
        if (p.contains("capabilities") && p["capabilities"].is_object()) {
            const json& reuse = p["capabilities"].value("uploadReuse", json::object());
            if (reuse.is_object()) partSize = reuse.value("partSize", uint64_t{0});
            // And it can upload a file part by part while it is being written.
            const json& stream = p["capabilities"].value("uploadStream", json::object());
            if (stream.is_object()) streamPart = stream.value("partSize", uint64_t{0});
        }
        bool reuse = hostBackend_ && partSize >= Vfs::kBlock && partSize % Vfs::kBlock == 0;
        if (reuse) hostBackend_->setReusePartSize(partSize);
        bool stream = hostBackend_ && streamPart >= Vfs::kBlock && streamPart % Vfs::kBlock == 0;
        if (stream) hostBackend_->setStreamPartSize(streamPart);
        server_.setInitialized();
        r.ok({{"protocolVersion", rpc::kProtocolVersion},
              {"serverInfo", {{"name", "panfs"}, {"version", PANFS_VERSION}}},
              {"capabilities",
               {{"winfsp", winfsp_}, {"backend", cfg_.mem ? "memory" : "host"}, {"uploadReuse", reuse}, {"uploadStream", stream}}}});
    }

    void status(const rpc::Responder& r) {
        auto m = current();
        json res = {{"mounted", m != nullptr}, {"pendingUploads", m ? m->vfs->pendingUploads() : 0}};
        if (m) res["mountPoint"] = m->mountPoint;
        r.ok(res);
    }

    void mount(const json& p, const rpc::Responder& r) {
        std::lock_guard<std::timed_mutex> lk(lifeMu_);
        std::string mountPoint, label;
        bool readOnly = cfg_.vfs.readOnly, network = false, global = false;
        if (!rpc::getString(p, "mountPoint", mountPoint, false, r)) return;
        if (!rpc::getString(p, "volumeLabel", label, false, r)) return;
        if (!rpc::getBool(p, "readOnly", readOnly, r)) return;
        if (!rpc::getBool(p, "network", network, r)) return;
        if (!rpc::getBool(p, "global", global, r)) return;
        if (shuttingDown_) return r.failReason("shuttingDown", "shutdown is in progress");
        if (auto m = current()) {
            return r.failReason("alreadyMounted", "already mounted at " + m->mountPoint,
                                {{"mountPoint", m->mountPoint}});
        }
        if (!winfsp_) {
            return r.failReason("winfspMissing", "WinFsp is not installed (https://winfsp.dev/rel/)");
        }

        VfsOptions vo = cfg_.vfs;
        vo.readOnly = readOnly;
        auto vfs = std::make_shared<Vfs>(backend_, vo,
                                         [this](const Event& e) { forwardEvent(server_, e); });
        if (vfs->start() != Status::Ok) {
            return r.failReason("cacheDir", "cannot prepare the cache directory",
                                {{"cacheDir", vo.cacheDir}});
        }
        FsHostOptions fo = cfg_.host;
        fo.readOnly = readOnly;
        fo.network = network;
        fo.global = global;
        fo.mountPoint = utf8ToWide(mountPoint);
        if (!label.empty()) fo.volumeLabel = utf8ToWide(label);
        auto host = std::make_shared<FsHost>(*vfs, fo);
        std::string err;
        long st = host->mount(err);
        if (st != 0) {
            host.reset();
            vfs->stop();
            char code[16];
            std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(st));
            return r.failReason("mountFailed", err, {{"ntstatus", code}});
        }
        std::wstring mp = host->mountPoint();
        auto m = std::make_shared<Mounted>(Mounted{vfs, host, wideToUtf8(mp.data(), mp.size())});
        {
            std::lock_guard<std::mutex> g(stateMu_);
            mounted_ = m;
        }
        json res = {{"mountPoint", m->mountPoint}, {"global", host->global()}};
        if (!host->globalError().empty()) res["globalError"] = host->globalError();
        r.ok(res);
    }

    // Caller holds lifeMu_. Returns the number of uploads left in the journal.
    size_t unmountLocked(int flushTimeoutMs) {
        std::shared_ptr<Mounted> m;
        {
            std::lock_guard<std::mutex> g(stateMu_);
            m.swap(mounted_);
        }
        if (!m) return 0;
        m->host->unmount();       // no new reads or writes after this
        m->vfs->releaseHandles();  // files still open in apps upload right away
        if (flushTimeoutMs > 0) m->vfs->waitIdle(flushTimeoutMs);
        size_t pending = m->vfs->pendingUploads();
        m->host.reset();  // FsHost references the Vfs: destroy it first
        m->vfs->stop();
        return pending;
    }

    Config cfg_;
    rpc::Server server_;
    bool winfsp_ = false;
    std::shared_ptr<IBackend> backend_;
    std::shared_ptr<HostBackend> hostBackend_;  // when backend_ is the host

    std::timed_mutex lifeMu_;  // serialises mount / unmount / shutdown
    std::mutex stateMu_;       // guards mounted_
    std::shared_ptr<Mounted> mounted_;
    std::atomic<bool> shuttingDown_{false};
    SerialQueue queue_;
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);

    Config cfg;
    std::wstring cacheDir = defaultCacheDir();
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--cache-dir") cacheDir = next();
        else if (a == L"--cache-limit-mb") cfg.vfs.cacheLimit = _wtoi64(next().c_str()) * (1ull << 20);
        else if (a == L"--dir-ttl-ms") cfg.vfs.dirTtlMs = _wtoi(next().c_str());
        else if (a == L"--upload-delay-ms") cfg.vfs.uploadDelayMs = _wtoi(next().c_str());
        else if (a == L"--upload-workers") cfg.vfs.uploadWorkers = _wtoi(next().c_str());
        else if (a == L"--cache-idle-ms") cfg.vfs.cacheIdleMs = _wtoi(next().c_str());
        else if (a == L"--keep-uploaded") cfg.vfs.keepUploaded = true;
        else if (a == L"--recall-attr") cfg.host.recallAttribute = true;
        else if (a == L"--debug-log") cfg.host.debugLogPath = next();
        else if (a == L"--mem") cfg.mem = true;
        else if (a == L"--list-drives") {
            listDrives();
            return 0;
        } else if (a == L"--version") {
            fputs("panfs " PANFS_VERSION "\n", stdout);
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    cfg.vfs.cacheDir = wideToUtf8(cacheDir.data(), cacheDir.size());

    g_exitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(consoleHandler, TRUE);

    static App app(std::move(cfg));  // static: lives until ExitProcess

    // Reader thread: requests from the host. EOF means the host is gone.
    std::thread([] {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) app.server().handleLine(line);
        }
        SetEvent(g_exitEvent);
    }).detach();

    WaitForSingleObject(g_exitEvent, INFINITE);
    app.emergencyStop();  // no-op after a completed shutdown
    fflush(stdout);
    ExitProcess(0);  // the reader thread may still block on stdin
}
