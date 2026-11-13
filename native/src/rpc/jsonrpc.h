// Minimal JSON-RPC 2.0 server over newline-delimited JSON (one message per
// line), the framing used by LSP-style stdio tools. Portable; no I/O of its own.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "../../third_party/nlohmann/json.hpp"

namespace panfs::rpc {

using json = nlohmann::json;

constexpr int kProtocolVersion = 1;

enum ErrorCode : int {
    // JSON-RPC 2.0
    kParseError = -32700,
    kInvalidRequest = -32600,
    kMethodNotFound = -32601,
    kInvalidParams = -32602,
    kInternalError = -32603,
    // Server-defined (-32000..-32099)
    kRequestFailed = -32000,         // the operation failed; error.data.reason says why
    kServerNotInitialized = -32002,  // same code as LSP
};

// Answers one request. Copies share state: only the first ok()/fail() counts,
// later calls are ignored. Safe to call from any thread, also after the
// handler returned (asynchronous completion). For notifications all calls are
// no-ops.
class Responder {
public:
    void ok(json result = json::object()) const;
    void fail(int code, const std::string& message, json data = nullptr) const;
    // kRequestFailed with error.data.reason = reason (stable, machine-readable).
    void failReason(const std::string& reason, const std::string& message,
                    json extra = json::object()) const;
    bool isNotification() const;

private:
    friend class Server;
    struct State;
    std::shared_ptr<State> st_;
};

class Server {
public:
    using Send = std::function<void(const json&)>;  // must be thread-safe
    using Handler = std::function<void(const json& params, const Responder& r)>;

    explicit Server(Send send);

    // beforeInit: callable before initialize succeeded (only "initialize" and
    // "exit" should be).
    void on(const std::string& method, Handler handler, bool beforeInit = false);
    void setInitialized();
    bool initialized() const;

    // Parses and dispatches one line. Batches are rejected (as in LSP).
    void handleLine(const std::string& line);

    // Server -> client notification.
    void notify(const std::string& method, json params = json::object());

private:
    struct Entry {
        Handler handler;
        bool beforeInit;
    };
    void error(const json& id, int code, const std::string& message);

    Send send_;
    mutable std::mutex mu_;
    std::map<std::string, Entry> handlers_;
    bool initialized_ = false;
};

// Parameter helpers: return false (and answer with kInvalidParams) when the
// field has the wrong type or, if required, is missing.
bool getString(const json& params, const char* key, std::string& out, bool required,
               const Responder& r);
bool getInt(const json& params, const char* key, int64_t& out, bool required,
            const Responder& r);
bool getBool(const json& params, const char* key, bool& out, const Responder& r);

}  // namespace panfs::rpc
