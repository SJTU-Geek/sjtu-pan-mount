// JSON-RPC 2.0 dispatcher tests.
// Build (Linux): g++ -std=c++20 -pthread src/rpc/jsonrpc.cpp tests/rpc_tests.cpp -o rpc_tests
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../src/rpc/jsonrpc.h"

using namespace panfs::rpc;

static int g_failed = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            g_failed++;                                                                   \
            std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << "  " #cond "\n";     \
        }                                                                                 \
    } while (0)

struct Harness {
    std::mutex mu;
    std::vector<json> out;
    Server server{[this](const json& m) {
        std::lock_guard<std::mutex> g(mu);
        out.push_back(m);
    }};
    json last() {
        std::lock_guard<std::mutex> g(mu);
        return out.empty() ? json() : out.back();
    }
    size_t count() {
        std::lock_guard<std::mutex> g(mu);
        return out.size();
    }
    int lastCode() { return last()["error"]["code"].get<int>(); }
};

static void testFraming() {
    Harness h;
    h.server.on("ping", [](const json&, const Responder& r) { r.ok({{"pong", true}}); }, true);

    h.server.handleLine("{not json");
    CHECK(h.lastCode() == kParseError && h.last()["id"].is_null());
    h.server.handleLine(R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])");
    CHECK(h.lastCode() == kInvalidRequest);
    h.server.handleLine("42");
    CHECK(h.lastCode() == kInvalidRequest);
    h.server.handleLine(R"({"jsonrpc":"1.0","id":7,"method":"ping"})");
    CHECK(h.lastCode() == kInvalidRequest && h.last()["id"] == 7);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":{"x":1},"method":"ping"})");
    CHECK(h.lastCode() == kInvalidRequest && h.last()["id"].is_null());
    h.server.handleLine(R"({"jsonrpc":"2.0","id":8,"method":"ping","params":[1,2]})");
    CHECK(h.lastCode() == kInvalidParams && h.last()["id"] == 8);

    h.server.handleLine(R"({"jsonrpc":"2.0","id":9,"method":"ping"})");
    CHECK(h.last()["id"] == 9 && h.last()["result"]["pong"] == true);
    CHECK(h.last()["jsonrpc"] == "2.0" && !h.last().contains("error"));
    h.server.handleLine(R"({"jsonrpc":"2.0","id":"req-a","method":"ping"})");
    CHECK(h.last()["id"] == "req-a");

    h.server.handleLine(R"({"jsonrpc":"2.0","id":10,"method":"nope"})");
    CHECK(h.lastCode() == kMethodNotFound && h.last()["id"] == 10);

    // Notifications never get a reply, not even for errors.
    size_t n = h.count();
    h.server.handleLine(R"({"jsonrpc":"2.0","method":"ping"})");
    h.server.handleLine(R"({"jsonrpc":"2.0","method":"nope"})");
    h.server.handleLine(R"({"jsonrpc":"2.0","method":"ping","params":[1]})");
    CHECK(h.count() == n);
}

static void testInitialization() {
    Harness h;
    h.server.on("initialize", [&](const json&, const Responder& r) {
        h.server.setInitialized();
        r.ok({{"protocolVersion", kProtocolVersion}});
    }, true);
    h.server.on("status", [](const json&, const Responder& r) { r.ok({{"mounted", false}}); });

    h.server.handleLine(R"({"jsonrpc":"2.0","id":1,"method":"status"})");
    CHECK(h.lastCode() == kServerNotInitialized);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":2}})");
    CHECK(h.last()["result"]["protocolVersion"] == kProtocolVersion);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":3,"method":"status"})");
    CHECK(h.last()["result"]["mounted"] == false);
}

static void testResponders() {
    Harness h;
    h.server.setInitialized();
    Responder saved;
    h.server.on("later", [&](const json&, const Responder& r) { saved = r; });
    h.server.on("twice", [](const json&, const Responder& r) {
        r.ok({{"n", 1}});
        r.ok({{"n", 2}});
        r.fail(kInternalError, "ignored");
    });
    h.server.on("throws", [](const json&, const Responder&) { throw std::runtime_error("boom"); });
    h.server.on("reason", [](const json&, const Responder& r) {
        r.failReason("mountFailed", "cannot mount", {{"ntstatus", "0xC0000035"}});
    });

    // Asynchronous completion from another thread.
    size_t n = h.count();
    h.server.handleLine(R"({"jsonrpc":"2.0","id":5,"method":"later"})");
    CHECK(h.count() == n);
    std::thread([&] { saved.ok({{"done", true}}); }).join();
    CHECK(h.last()["id"] == 5 && h.last()["result"]["done"] == true);
    saved.fail(kInternalError, "too late");  // ignored
    CHECK(h.count() == n + 1);

    h.server.handleLine(R"({"jsonrpc":"2.0","id":6,"method":"twice"})");
    CHECK(h.count() == n + 2 && h.last()["result"]["n"] == 1);

    h.server.handleLine(R"({"jsonrpc":"2.0","id":7,"method":"throws"})");
    CHECK(h.lastCode() == kInternalError && h.last()["id"] == 7);

    h.server.handleLine(R"({"jsonrpc":"2.0","id":8,"method":"reason"})");
    CHECK(h.lastCode() == kRequestFailed);
    CHECK(h.last()["error"]["data"]["reason"] == "mountFailed");
    CHECK(h.last()["error"]["data"]["ntstatus"] == "0xC0000035");

    h.server.notify("upload/done", {{"path", "/a"}, {"durationMs", 12}});
    CHECK(h.last()["method"] == "upload/done" && !h.last().contains("id"));
    CHECK(h.last()["params"]["durationMs"] == 12);
}

static void testParams() {
    Harness h;
    h.server.setInitialized();
    h.server.on("creds", [](const json& p, const Responder& r) {
        std::string token, user;
        int64_t timeout = 0;
        bool ro = false;
        if (!getString(p, "accessToken", token, true, r)) return;
        if (!getString(p, "userToken", user, false, r)) return;
        if (!getInt(p, "timeoutMs", timeout, false, r)) return;
        if (!getBool(p, "readOnly", ro, r)) return;
        r.ok({{"token", token}, {"user", user}, {"timeout", timeout}, {"ro", ro}});
    });
    h.server.handleLine(R"({"jsonrpc":"2.0","id":1,"method":"creds"})");
    CHECK(h.lastCode() == kInvalidParams);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":2,"method":"creds","params":{"accessToken":5}})");
    CHECK(h.lastCode() == kInvalidParams);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":3,"method":"creds","params":{"accessToken":"t","timeoutMs":"x"}})");
    CHECK(h.lastCode() == kInvalidParams);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":4,"method":"creds","params":{"accessToken":"t","readOnly":1}})");
    CHECK(h.lastCode() == kInvalidParams);
    h.server.handleLine(R"({"jsonrpc":"2.0","id":5,"method":"creds","params":{"accessToken":"t","timeoutMs":30,"readOnly":true}})");
    CHECK(h.last()["result"]["token"] == "t" && h.last()["result"]["user"] == "");
    CHECK(h.last()["result"]["timeout"] == 30 && h.last()["result"]["ro"] == true);
}

// One direction of a pipe: messages are delivered on a separate thread, like
// two processes connected by stdio.
class Pipe {
public:
    explicit Pipe(Server*& target) : target_(target), thread_([this] { run(); }) {}
    ~Pipe() {
        {
            std::lock_guard<std::mutex> g(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    void push(const json& m) {
        {
            std::lock_guard<std::mutex> g(mu_);
            q_.push_back(m.dump());
        }
        cv_.notify_all();
    }
    std::vector<json> seen() {
        std::lock_guard<std::mutex> g(mu_);
        return seen_;
    }

private:
    void run() {
        for (;;) {
            std::string line;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;
                line = std::move(q_.front());
                q_.pop_front();
                seen_.push_back(json::parse(line));
            }
            target_->handleLine(line);
        }
    }
    Server*& target_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> q_;
    std::vector<json> seen_;
    bool stop_ = false;
    std::thread thread_;
};

static void testOutgoingCalls() {
    Server* hostPtr = nullptr;
    Server* fsPtr = nullptr;
    // Pipes are stopped explicitly before the servers go away (end of test).
    auto toHost = std::make_unique<Pipe>(hostPtr);
    auto toFs = std::make_unique<Pipe>(fsPtr);
    std::vector<std::thread> hostThreads;
    std::mutex hostThreadsMu;
    Server fs([&](const json& m) { toHost->push(m); });
    Server host([&](const json& m) { toFs->push(m); });
    fsPtr = &fs;
    hostPtr = &host;
    host.setInitialized();

    std::atomic<bool> cancelSeen{false};
    std::mutex slowMu;
    Responder slow;
    host.on("remote/echo", [](const json& p, const Responder& r) { r.ok(p); });
    host.on("remote/fail", [](const json&, const Responder& r) {
        r.failReason("NotFound", "no such file", {{"path", "/x"}});
    });
    host.on("remote/never", [](const json&, const Responder&) {});
    host.on("remote/slow", [&](const json&, const Responder& r) {
        std::lock_guard<std::mutex> g(slowMu);
        slow = r;
    });
    host.on("$/cancelRequest", [&](const json&, const Responder&) {
        cancelSeen = true;
        std::lock_guard<std::mutex> g(slowMu);
        slow.fail(kRequestCancelled, "cancelled");
    });
    // Nested: the host calls back into panfs while handling a request.
    fs.setInitialized();
    fs.on("upload/commit", [](const json& p, const Responder& r) { r.ok({{"commit", p["n"] == 1}}); });
    host.on("remote/upload", [&](const json&, const Responder& r) {
        std::lock_guard<std::mutex> g(hostThreadsMu);
        hostThreads.emplace_back([&host, r] {
            CallResult c = host.call("upload/commit", {{"n", 1}}, 2000);
            r.ok({{"committed", c.ok && c.result["commit"] == true}});
        });
    });

    CallResult a = fs.call("remote/echo", {{"path", "/a"}}, 2000);
    CHECK(a.ok && a.result["path"] == "/a");
    CallResult b = fs.call("remote/fail", json::object(), 2000);
    CHECK(!b.ok && b.code == kRequestFailed && b.reason() == "NotFound" && b.message == "no such file");
    CallResult c = fs.call("remote/never", json::object(), 200);
    CHECK(!c.ok && c.code == kCallTimeout);
    CallResult d = fs.call("remote/upload", json::object(), 2000);
    CHECK(d.ok && d.result["committed"] == true);

    auto start = std::chrono::steady_clock::now();
    std::atomic<bool> stopNow{false};
    std::thread trigger([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stopNow = true;
    });
    CallResult e = fs.call("remote/slow", json::object(), 5000, [&] { return stopNow.load(); });
    trigger.join();
    CHECK(cancelSeen.load() && !e.ok && e.code == kRequestCancelled);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    bool sentCancel = false;
    for (auto& m : toHost->seen())
        if (m.value("method", "") == "$/cancelRequest" && !m.contains("id")) sentCancel = true;
    CHECK(sentCancel);

    // Concurrent calls from several threads get their own replies.
    std::vector<std::thread> ts;
    std::atomic<int> good{0};
    for (int i = 0; i < 8; i++)
        ts.emplace_back([&, i] {
            CallResult r = fs.call("remote/echo", {{"i", i}}, 2000);
            if (r.ok && r.result["i"] == i) good++;
        });
    for (auto& t : ts) t.join();
    CHECK(good.load() == 8);

    // The host going away fails waiting and later calls immediately.
    std::thread late([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        fs.disconnect();
    });
    CallResult f = fs.call("remote/never", json::object(), 5000);
    late.join();
    CHECK(!f.ok && f.code == kDisconnected);
    CHECK(fs.call("remote/echo", json::object(), 1000).code == kDisconnected);

    for (auto& t : hostThreads) t.join();
    toHost.reset();
    toFs.reset();
}

int main() {
    testFraming();
    testInitialization();
    testResponders();
    testParams();
    testOutgoingCalls();
    std::cout << (g_failed ? "FAILED: " : "all passed, failures: ") << g_failed << "\n";
    return g_failed ? 1 : 0;
}
