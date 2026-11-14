// Test double for the host process (J-AIDE) behind HostBackend.
//
// Two rpc::Server peers are connected by in-memory pipes that deliver on their
// own threads, like two processes over stdio. The host side answers remote/*
// from a MemBackend "cloud" and does the real file handoff: it writes fetched
// ranges into panfs's cache file, reads the cache file for uploads, asks
// upload/commit before committing, and honours $/cancelRequest. Ranges marked
// `reuse` come from the stored object (like a server-side copy), never from
// the cache file.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/core/local_file.h"
#include "../src/core/mem_backend.h"
#include "../src/host/host_backend.h"
#include "../src/rpc/jsonrpc.h"

namespace panfs::test {

using rpc::json;

class LinePipe {
public:
    explicit LinePipe(std::function<void(const std::string&)> deliver)
        : deliver_(std::move(deliver)), thread_([this] { run(); }) {}
    ~LinePipe() { stop(); }
    void push(const json& m) {
        {
            std::lock_guard<std::mutex> g(mu_);
            q_.push_back(m.dump());
        }
        cv_.notify_all();
    }
    void stop() {
        {
            std::lock_guard<std::mutex> g(mu_);
            if (stop_) return;
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

private:
    void run() {
        for (;;) {
            std::string line;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (stop_) return;
                line = std::move(q_.front());
                q_.pop_front();
            }
            deliver_(line);
        }
    }
    std::function<void(const std::string&)> deliver_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> q_;
    bool stop_ = false;
    std::thread thread_;
};

class FakeHost {
public:
    // reusePartSize: announce reuse of unchanged upload parts (0 = off).
    explicit FakeHost(std::shared_ptr<MemBackend> store, uint64_t reusePartSize = 4ull << 20)
        : store_(std::move(store)),
          toHost_([this](const std::string& l) { host_.handleLine(l); }),
          toFs_([this](const std::string& l) { fs_.handleLine(l); }),
          fs_([this](const json& m) { toHost_.push(m); }),
          host_([this](const json& m) { toFs_.push(m); }) {
        fs_.setInitialized();
        host_.setInitialized();
        backend_ = std::make_shared<HostBackend>(fs_);
        backend_->attach();
        backend_->setReusePartSize(reusePartSize);
        backend_->setStreamPartSize(store_->streamPartBytes.load());  // as the store supports
        registerHost();
    }

    ~FakeHost() {
        {
            std::lock_guard<std::mutex> g(mu_);
            closing_ = true;
        }
        fs_.disconnect();
        host_.disconnect();
        std::vector<std::thread> ws;
        {
            std::lock_guard<std::mutex> g(mu_);
            ws.swap(workers_);
        }
        for (auto& w : ws) w.join();
        toHost_.stop();
        toFs_.stop();
    }

    std::shared_ptr<IBackend> backend() { return backend_; }

    std::atomic<int> commitRefusals{0}, cancels{0}, fileReads{0}, fileUploads{0};
    std::atomic<uint64_t> reusedBytes{0}, fileBytes{0};  // upload data by source
    // Runs after the host read an upload's data and before it asks to commit.
    std::function<void()> beforeCommit;
    // Simulates the host going away.
    void disconnect() { fs_.disconnect(); }

private:
    static int64_t toMs(FileTime t) {
        return t > 116444736000000000ULL ? static_cast<int64_t>((t - 116444736000000000ULL) / 10000)
                                         : 0;
    }
    static json entryJson(const RemoteEntry& e) {
        return {{"name", e.name},       {"isDir", e.isDir},       {"size", e.size},
                {"ctimeMs", toMs(e.ctime)}, {"mtimeMs", toMs(e.mtime)}, {"version", e.version}};
    }
    static void reply(const rpc::Responder& r, Status s, json result = json::object()) {
        if (s == Status::Ok) r.ok(std::move(result));
        else r.failReason(statusName(s), std::string("host: ") + statusName(s));
    }

    // Host handlers run on their own threads, as an async host would.
    void async(std::function<void()> fn) {
        std::lock_guard<std::mutex> g(mu_);
        if (closing_) return;
        workers_.emplace_back(std::move(fn));
    }

    std::shared_ptr<std::atomic<bool>> cancelFlag(const json& id) {
        std::lock_guard<std::mutex> g(mu_);
        auto& f = cancel_[id.dump()];
        if (!f) f = std::make_shared<std::atomic<bool>>(false);
        return f;
    }

    void registerHost() {
        host_.on("$/cancelRequest", [this](const json& p, const rpc::Responder&) {
            cancels++;
            cancelFlag(p.value("id", json(nullptr)))->store(true);
        });
        host_.on("remote/list", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                std::vector<RemoteEntry> ents;
                bool more = false;
                uint64_t total = 0;
                int page = p.value("page", 0);
                Status s = page > 0 ? store_->listPage(p.value("path", ""), page, ents, more, total)
                                    : store_->list(p.value("path", ""), ents);
                json arr = json::array();
                for (auto& e : ents) arr.push_back(entryJson(e));
                json res = {{"entries", arr}};
                if (more) res["more"] = true;
                if (total) res["total"] = total;
                reply(r, s, res);
            });
        });
        host_.on("remote/read", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                uint64_t off = p.value("offset", uint64_t{0});
                size_t len = p.value("length", size_t{0});
                std::vector<char> buf(len);
                Status s = store_->read(p.value("path", ""), p.value("version", ""), off, len,
                                        buf.data());
                if (s == Status::Ok) {
                    LocalFile f;  // the host writes panfs's cache file directly
                    s = f.open(p.value("file", ""));
                    if (s == Status::Ok) s = f.pwrite(off, buf.data(), len);
                    fileReads++;
                }
                reply(r, s, {{"bytes", s == Status::Ok ? len : 0}});
            });
        });
        host_.on("remote/upload", [this](const json& p, const rpc::Responder& r) {
            auto flag = cancelFlag(r.id());
            async([this, p, r, flag] { upload(p, r, *flag); });
        });
        host_.on("remote/streamOpen", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                UploadCondition cond;
                cond.expectAbsent = p.value("ifAbsent", false);
                cond.expectedVersion = p.value("ifVersion", "");
                std::string id;
                Status s = store_->streamOpen(p.value("path", ""), p.value("file", ""),
                                              p.value("sizeHint", uint64_t{0}), cond, id);
                reply(r, s, {{"streamId", id}});
            });
        });
        host_.on("remote/streamPart", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                reply(r, store_->streamPart(p.value("streamId", ""), p.value("part", 0),
                                            p.value("offset", uint64_t{0}), p.value("length", uint64_t{0})));
            });
        });
        host_.on("remote/streamFinish", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                RemoteEntry e;
                Status s = store_->streamFinish(p.value("streamId", ""), p.value("size", uint64_t{0}), e);
                reply(r, s, entryJson(e));
            });
        });
        host_.on("remote/streamAbort", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                store_->streamAbort(p.value("streamId", ""));
                reply(r, Status::Ok);
            });
        });
        host_.on("remote/copy", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                UploadCondition cond;
                cond.expectAbsent = p.value("ifAbsent", false);
                cond.expectedVersion = p.value("ifVersion", "");
                RemoteEntry e;
                Status s = store_->copyFile(p.value("from", ""), p.value("fromVersion", ""),
                                            p.value("to", ""), cond, e);
                reply(r, s, entryJson(e));
            });
        });
        host_.on("remote/mkdir", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                RemoteEntry e;
                Status s = store_->mkdir(p.value("path", ""), e);
                reply(r, s, entryJson(e));
            });
        });
        host_.on("remote/remove", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] { reply(r, store_->remove(p.value("path", ""), p.value("isDir", false))); });
        });
        host_.on("remote/move", [this](const json& p, const rpc::Responder& r) {
            async([this, p, r] {
                reply(r, store_->move(p.value("from", ""), p.value("to", ""), p.value("isDir", false),
                                      p.value("overwrite", false)));
            });
        });
        host_.on("remote/quota", [this](const json&, const rpc::Responder& r) {
            async([this, r] {
                uint64_t t = 0, u = 0;
                Status s = store_->quota(t, u);
                reply(r, s, {{"total", t}, {"used", u}});
            });
        });
    }

    void upload(const json& p, const rpc::Responder& r, std::atomic<bool>& cancelled) {
        struct Active {  // lets tests observe concurrent uploads
            MemBackend& b;
            explicit Active(MemBackend& s) : b(s) {
                int now = ++b.activeUploads, seen = b.maxActiveUploads.load();
                while (now > seen && !b.maxActiveUploads.compare_exchange_weak(seen, now)) {
                }
            }
            ~Active() { --b.activeUploads; }
        } active(*store_);

        uint64_t size = p.value("size", uint64_t{0});
        std::string data(size, '\0');
        std::vector<std::pair<uint64_t, uint64_t>> reuse;
        if (p.contains("reuse"))
            for (auto& e : p["reuse"]) reuse.emplace_back(e[0].get<uint64_t>(), e[1].get<uint64_t>());
        auto reused = [&](uint64_t off) {
            for (auto& [o, l] : reuse)
                if (off >= o && off < o + l) return true;
            return false;
        };
        LocalFile f;
        Status s = f.open(p.value("file", ""));
        const size_t chunk = 256 * 1024;
        for (uint64_t off = 0; s == Status::Ok && off < size; off += chunk) {
            if (int d = store_->uploadChunkDelayMs.load(); d > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(d));
            if (cancelled) return r.fail(rpc::kRequestCancelled, "cancelled");
            size_t n = static_cast<size_t>(std::min<uint64_t>(chunk, size - off));
            if (reused(off)) {
                // "Server-side copy" from the version the edit is based on.
                s = store_->copyRange(p.value("path", ""), p.value("ifVersion", ""), off, n, data.data() + off);
                reusedBytes += n;
            } else {
                s = f.pread(off, data.data() + off, n);
                fileBytes += n;
            }
        }
        if (s != Status::Ok) return reply(r, s);
        if (cancelled) return r.fail(rpc::kRequestCancelled, "cancelled");
        fileUploads++;
        if (beforeCommit) beforeCommit();

        rpc::CallResult c = host_.call("upload/commit", {{"uploadId", p.value("uploadId", "")}}, 5000);
        if (!c.ok || c.result.value("commit", false) != true) {
            commitRefusals++;
            return reply(r, Status::Cancelled);
        }
        UploadCondition cond;
        cond.expectAbsent = p.value("ifAbsent", false);
        cond.expectedVersion = p.value("ifVersion", "");
        RemoteEntry e;
        s = store_->commitData(p.value("path", ""), data, cond, e);
        reply(r, s, entryJson(e));
    }

    std::shared_ptr<MemBackend> store_;
    LinePipe toHost_, toFs_;
    rpc::Server fs_, host_;
    std::shared_ptr<HostBackend> backend_;
    std::mutex mu_;
    bool closing_ = false;
    std::vector<std::thread> workers_;
    std::map<std::string, std::shared_ptr<std::atomic<bool>>> cancel_;
};

}  // namespace panfs::test
