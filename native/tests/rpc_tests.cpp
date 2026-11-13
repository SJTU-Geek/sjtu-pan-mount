// JSON-RPC 2.0 dispatcher tests.
// Build (Linux): g++ -std=c++20 -pthread src/rpc/jsonrpc.cpp tests/rpc_tests.cpp -o rpc_tests
#include <iostream>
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
    h.server.handleLine(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":1}})");
    CHECK(h.last()["result"]["protocolVersion"] == 1);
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

int main() {
    testFraming();
    testInitialization();
    testResponders();
    testParams();
    std::cout << (g_failed ? "FAILED: " : "all passed, failures: ") << g_failed << "\n";
    return g_failed ? 1 : 0;
}
