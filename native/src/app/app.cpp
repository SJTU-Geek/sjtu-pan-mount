#include "app.h"

#include <condition_variable>
#include <cstdio>
#include <deque>
#include <thread>

#include "../core/mem_backend.h"
#include "../version.h"

namespace panfs {

using json = rpc::json;

namespace {

void fillDemo(MemBackend& be) {
    be.putDir("/文档");
    be.putDir("/空文件夹");
    be.put("/readme.txt", "panfs demo volume (in-memory backend)\r\n");
    be.put("/文档/hello.txt", "你好，交大云盘\r\n");
    std::string big(5 * 1024 * 1024 + 123, '\0');
    for (size_t i = 0; i < big.size(); i++) big[i] = static_cast<char>('a' + (i * 7 + i / 4096) % 26);
    be.put("/文档/big.bin", big);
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

}  // namespace

// Runs mount / unmount / shutdown one after another on its own thread, so a
// long upload flush never blocks status requests or the replies that
// in-flight uploads are waiting for.
class SerialQueue {
public:
    SerialQueue() : thread_([this] { run(); }) {}
    ~SerialQueue() {
        post(nullptr);  // stop marker
        if (thread_.joinable()) {
            if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
            else thread_.join();
        }
    }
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
            if (!task) return;
            task();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    std::thread thread_;
};

struct App::Mounted {
    std::shared_ptr<Vfs> vfs;
    std::shared_ptr<FsHost> host;
    std::string mountPoint;
};

App::App(AppConfig cfg, rpc::Server::Send send, std::function<void()> onExit)
    : cfg_(std::move(cfg)), server_(std::move(send)), onExit_(std::move(onExit)),
      queue_(std::make_unique<SerialQueue>()) {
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

App::~App() {
    emergencyStop();
    queue_.reset();
}

std::shared_ptr<App::Mounted> App::current() {
    std::lock_guard<std::mutex> g(stateMu_);
    return mounted_;
}

void App::emergencyStop() {
    server_.disconnect();  // calls waiting for the host fail now instead of timing out
    // A running flush holds lifeMu_ for at most its timeout; do not wait forever.
    std::unique_lock<std::timed_mutex> lk(lifeMu_, std::defer_lock);
    if (lk.try_lock_for(std::chrono::seconds(5))) unmountLocked(0);
}

void App::registerMethods() {
    server_.on("initialize", [this](const json& p, const rpc::Responder& r) { initialize(p, r); },
               true);
    server_.on("exit", [this](const json&, const rpc::Responder&) { onExit_(); }, true);
    server_.on("status", [this](const json&, const rpc::Responder& r) { status(r); });
    server_.on("refresh", [this](const json&, const rpc::Responder& r) {
        if (auto m = current()) {
            m->vfs->invalidateAll();
            m->vfs->retryFailedUploads();  // e.g. the user just logged in again
        }
        r.ok();
    });
    server_.on("mount", [this](const json& p, const rpc::Responder& r) {
        queue_->post([this, p, r] { mount(p, r); });
    });
    server_.on("unmount", [this](const json& p, const rpc::Responder& r) {
        int64_t flush = 0;
        if (!rpc::getInt(p, "flushTimeoutMs", flush, false, r)) return;
        queue_->post([this, flush, r] {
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
        queue_->post([this, flush, r] {
            size_t pending = 0;
            {
                std::lock_guard<std::timed_mutex> lk(lifeMu_);
                pending = unmountLocked(static_cast<int>(flush));
            }
            r.ok({{"pendingUploads", pending}});
            onExit_();  // after the reply is written
        });
    });
}

void App::initialize(const json& p, const rpc::Responder& r) {
    if (server_.initialized()) return r.fail(rpc::kInvalidRequest, "already initialized");
    int64_t version = 0;
    if (!rpc::getInt(p, "protocolVersion", version, true, r)) return;
    if (version != rpc::kProtocolVersion) {
        return r.failReason("unsupportedProtocol",
                            "protocol version " + std::to_string(version) + " is not supported",
                            {{"supported", json::array({rpc::kProtocolVersion})}});
    }
    // How file data moves (see README "文件内容不走消息通道"): through panfs's
    // cache files (default), or a local HTTP gateway run by the host.
    std::string channel = "file";
    if (p.contains("dataChannel")) {
        const json& dc = p["dataChannel"];
        channel = dc.is_object() ? dc.value("type", "") : "";
        if (channel == "http" && hostBackend_ && HostBackend::httpSupported()) {
            std::string url = dc.value("url", ""), token = dc.value("token", "");
            if (url.rfind("http://127.0.0.1:", 0) != 0 || token.empty())
                return r.fail(rpc::kInvalidParams, "dataChannel.url must be http://127.0.0.1:<port>");
            hostBackend_->useHttpChannel(url, token);
        } else if (channel != "file") {
            return r.fail(rpc::kInvalidParams, "unsupported dataChannel: " + channel);
        }
    }
    server_.setInitialized();
    json channels = json::array({"file"});
    if (HostBackend::httpSupported()) channels.push_back("http");
    r.ok({{"protocolVersion", rpc::kProtocolVersion},
          {"serverInfo", {{"name", "panfs"}, {"version", PANFS_VERSION}}},
          {"capabilities",
           {{"winfsp", winfsp_},
            {"backend", cfg_.mem ? "memory" : "host"},
            {"dataChannels", channels},
            {"dataChannel", channel}}}});
}

void App::status(const rpc::Responder& r) {
    auto m = current();
    json res = {{"mounted", m != nullptr}, {"pendingUploads", m ? m->vfs->pendingUploads() : 0}};
    if (m) res["mountPoint"] = m->mountPoint;
    r.ok(res);
}

void App::mount(const json& p, const rpc::Responder& r) {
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
size_t App::unmountLocked(int flushTimeoutMs) {
    std::shared_ptr<Mounted> m;
    {
        std::lock_guard<std::mutex> g(stateMu_);
        m.swap(mounted_);
    }
    if (!m) return 0;
    m->host->unmount();        // no new reads or writes after this
    m->vfs->releaseHandles();  // files still open in apps upload right away
    if (flushTimeoutMs > 0) m->vfs->waitIdle(flushTimeoutMs);
    size_t pending = m->vfs->pendingUploads();
    m->host.reset();  // FsHost references the Vfs: destroy it first
    m->vfs->stop();
    return pending;
}

}  // namespace panfs
