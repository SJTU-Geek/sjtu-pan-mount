// panfs.exe — mounts the SJTU cloud drive as a local disk through WinFsp.
//
// Spawned by a host application (J-AIDE) and controlled with JSON-RPC 2.0,
// one message per line on stdin / stdout (stderr carries free-form logs).
// See README "与宿主的协议" for the method and notification reference.
//
//   -> {"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1}}
//   <- {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1,"serverInfo":{...},...}}
//   -> {"jsonrpc":"2.0","id":2,"method":"setCredentials","params":{"accessToken":"..",...}}
//   -> {"jsonrpc":"2.0","id":3,"method":"mount","params":{"mountPoint":"P:"}}
//   <- {"jsonrpc":"2.0","method":"upload/done","params":{"path":"/a.txt","durationMs":120,...}}
//   -> {"jsonrpc":"2.0","id":9,"method":"shutdown","params":{"flushTimeoutMs":15000}}
//
// Closing stdin (or the "exit" notification) unmounts without waiting for
// uploads and exits, so the drive never outlives the host. Unfinished uploads
// stay in the journal and resume on the next start. Secrets are only accepted
// over stdin, never on the command line.
#include <winfsp/winfsp.h>

#include <fcntl.h>
#include <io.h>
#include <shlobj.h>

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
#include "rpc/jsonrpc.h"
#include "smh/smh_backend.h"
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

void usage() {
    fputs(
        "panfs.exe [options]   (controlled with JSON-RPC 2.0 over stdin/stdout)\n"
        "  --cache-dir <dir>      local cache (default: %LOCALAPPDATA%\\sjtu-pan-mount\\cache)\n"
        "  --cache-limit-mb <n>   soft limit for cached remote data (default 4096)\n"
        "  --dir-ttl-ms <n>       directory listing freshness (default 10000)\n"
        "  --upload-delay-ms <n>  wait after the last close before uploading (default 2000)\n"
        "  --upload-workers <n>   files uploaded concurrently (default 6)\n"
        "  --recall-attr          flag files as recall-on-data-access (no Explorer thumbnails)\n"
        "  --no-read-verify       do not check the ETag of range reads\n"
        "  --base-url <url>       API endpoint (default https://pan.sjtu.edu.cn)\n"
        "  --debug-log <file>     write a WinFsp request trace\n"
        "  --mem                  use an in-memory demo backend (no account needed)\n"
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
// long upload flush never blocks setCredentials or status requests.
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
    std::string baseUrl = "https://pan.sjtu.edu.cn";
    bool mem = false;
    bool verifyReads = true;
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
            smh_ = std::make_shared<SmhBackend>(cfg_.baseUrl);
            smh_->verifyReads = cfg_.verifyReads;
            smh_->onAuthRequired = [this] { server_.notify("auth/required"); };
            smh_->log = [this](const std::string& m) {
                server_.notify("log", {{"level", "warn"}, {"message", m}});
            };
            backend_ = smh_;
        }
        registerMethods();
    }

    rpc::Server& server() { return server_; }

    // stdin closed / "exit" / Ctrl+C: unmount without waiting for uploads.
    void emergencyStop() {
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
        server_.on("setCredentials",
                   [this](const json& p, const rpc::Responder& r) { setCredentials(p, r); });
        server_.on("status", [this](const json&, const rpc::Responder& r) { status(r); });
        server_.on("refresh", [this](const json&, const rpc::Responder& r) {
            if (auto m = current()) m->vfs->invalidateAll();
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
        server_.setInitialized();
        r.ok({{"protocolVersion", rpc::kProtocolVersion},
              {"serverInfo", {{"name", "panfs"}, {"version", PANFS_VERSION}}},
              {"capabilities",
               {{"winfsp", winfsp_}, {"backend", cfg_.mem ? "memory" : "pan.sjtu.edu.cn"}}}});
    }

    void setCredentials(const json& p, const rpc::Responder& r) {
        SmhCredentials c;
        if (!rpc::getString(p, "accessToken", c.accessToken, true, r)) return;
        if (!rpc::getString(p, "libraryId", c.libraryId, true, r)) return;
        if (!rpc::getString(p, "spaceId", c.spaceId, true, r)) return;
        if (!rpc::getString(p, "userToken", c.userToken, false, r)) return;
        if (!c.valid()) return r.fail(rpc::kInvalidParams, "credentials must not be empty");
        if (smh_) smh_->setCredentials(c);  // the demo backend needs none
        r.ok();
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
        bool readOnly = cfg_.vfs.readOnly;
        if (!rpc::getString(p, "mountPoint", mountPoint, false, r)) return;
        if (!rpc::getString(p, "volumeLabel", label, false, r)) return;
        if (!rpc::getBool(p, "readOnly", readOnly, r)) return;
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
        r.ok({{"mountPoint", m->mountPoint}});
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
    std::shared_ptr<SmhBackend> smh_;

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
        else if (a == L"--recall-attr") cfg.host.recallAttribute = true;
        else if (a == L"--no-read-verify") cfg.verifyReads = false;
        else if (a == L"--base-url") {
            std::wstring w = next();
            cfg.baseUrl = wideToUtf8(w.data(), w.size());
        } else if (a == L"--debug-log") cfg.host.debugLogPath = next();
        else if (a == L"--mem") cfg.mem = true;
        else if (a == L"--version") {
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
