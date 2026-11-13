#include "jsonrpc.h"

#include <atomic>
#include <chrono>
#include <exception>

namespace panfs::rpc {

struct Responder::State {
    Server::Send send;
    json id;
    bool notification = false;
    std::atomic<bool> done{false};
};

void Responder::ok(json result) const {
    if (!st_ || st_->notification || st_->done.exchange(true)) return;
    st_->send({{"jsonrpc", "2.0"}, {"id", st_->id}, {"result", std::move(result)}});
}

void Responder::fail(int code, const std::string& message, json data) const {
    if (!st_ || st_->notification || st_->done.exchange(true)) return;
    json err = {{"code", code}, {"message", message}};
    if (!data.is_null()) err["data"] = std::move(data);
    st_->send({{"jsonrpc", "2.0"}, {"id", st_->id}, {"error", std::move(err)}});
}

void Responder::failReason(const std::string& reason, const std::string& message,
                           json extra) const {
    if (!extra.is_object()) extra = json::object();
    extra["reason"] = reason;
    fail(kRequestFailed, message, std::move(extra));
}

bool Responder::isNotification() const { return !st_ || st_->notification; }

json Responder::id() const { return st_ ? st_->id : json(nullptr); }

Server::Server(Send send) : send_(std::move(send)) {}

void Server::on(const std::string& method, Handler handler, bool beforeInit) {
    std::lock_guard<std::mutex> g(mu_);
    handlers_[method] = Entry{std::move(handler), beforeInit};
}

void Server::setInitialized() {
    std::lock_guard<std::mutex> g(mu_);
    initialized_ = true;
}

bool Server::initialized() const {
    std::lock_guard<std::mutex> g(mu_);
    return initialized_;
}

void Server::error(const json& id, int code, const std::string& message) {
    send_({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}});
}

void Server::notify(const std::string& method, json params) {
    send_({{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
}

std::string CallResult::reason() const {
    if (data.is_object()) {
        auto it = data.find("reason");
        if (it != data.end() && it->is_string()) return *it;
    }
    return "";
}

// A reply to one of our own requests: has an id, no method, and a result or an error.
bool Server::routeReply(const json& msg) {
    if (msg.contains("method") || !msg.contains("id")) return false;
    if (!msg.contains("result") && !msg.contains("error")) return false;
    const json& id = msg["id"];
    if (!id.is_number_integer()) return true;  // not ours (we only send integer ids)
    std::lock_guard<std::mutex> g(callMu_);
    auto it = pending_.find(id.get<int64_t>());
    if (it == pending_.end()) return true;  // late reply to a timed-out call
    it->second->done = true;
    it->second->reply = msg;
    pending_.erase(it);
    callCv_.notify_all();
    return true;
}

CallResult Server::call(const std::string& method, json params, int timeoutMs,
                        const std::function<bool()>& cancelled) {
    CallResult res;
    auto p = std::make_shared<Pending>();
    int64_t id;
    {
        std::lock_guard<std::mutex> g(callMu_);
        if (disconnected_) {
            res.code = kDisconnected;
            res.message = "host disconnected";
            return res;
        }
        id = nextId_++;
        pending_[id] = p;
    }
    send_({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool cancelSent = false;
    std::unique_lock<std::mutex> lk(callMu_);
    while (!p->done && !disconnected_) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        if (cancelled && !cancelSent) {
            lk.unlock();
            bool c = cancelled();
            if (c) send_({{"jsonrpc", "2.0"}, {"method", "$/cancelRequest"}, {"params", {{"id", id}}}});
            lk.lock();
            cancelSent = c;
            if (p->done) break;
        }
        callCv_.wait_for(lk, std::chrono::milliseconds(cancelled && !cancelSent ? 50 : 1000));
    }
    if (!p->done) {
        pending_.erase(id);
        res.code = disconnected_ ? kDisconnected : kCallTimeout;
        res.message = disconnected_ ? "host disconnected" : "no reply from host: " + method;
        return res;
    }
    lk.unlock();
    const json& reply = p->reply;
    if (reply.contains("error")) {
        const json& e = reply["error"];
        res.code = e.is_object() && e.contains("code") && e["code"].is_number_integer()
                       ? e["code"].get<int>()
                       : kInternalError;
        res.message = e.is_object() ? e.value("message", "") : "";
        if (e.is_object() && e.contains("data")) res.data = e["data"];
        return res;
    }
    res.ok = true;
    res.result = reply["result"];
    return res;
}

void Server::disconnect() {
    std::lock_guard<std::mutex> g(callMu_);
    disconnected_ = true;
    pending_.clear();
    callCv_.notify_all();
}

void Server::handleLine(const std::string& line) {
    json msg = json::parse(line, nullptr, false);
    if (msg.is_discarded()) return error(nullptr, kParseError, "parse error");
    if (msg.is_array()) return error(nullptr, kInvalidRequest, "batch requests are not supported");
    if (!msg.is_object()) return error(nullptr, kInvalidRequest, "request must be an object");
    if (routeReply(msg)) return;

    bool notification = !msg.contains("id");
    json id = notification ? json(nullptr) : msg["id"];
    if (!id.is_null() && !id.is_string() && !id.is_number_integer()) {
        return error(nullptr, kInvalidRequest, "id must be a string or an integer");
    }
    auto it = msg.find("method");
    if (msg.value("jsonrpc", "") != "2.0" || it == msg.end() || !it->is_string()) {
        if (!notification) error(id, kInvalidRequest, "not a JSON-RPC 2.0 request");
        return;
    }
    std::string method = *it;

    json params = json::object();
    if (auto p = msg.find("params"); p != msg.end()) {
        if (!p->is_object()) {
            if (!notification) error(id, kInvalidParams, "params must be an object");
            return;
        }
        params = *p;
    }

    Entry entry;
    bool initialized;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto h = handlers_.find(method);
        if (h == handlers_.end()) {
            if (!notification) error(id, kMethodNotFound, "method not found: " + method);
            return;
        }
        entry = h->second;
        initialized = initialized_;
    }
    if (!initialized && !entry.beforeInit) {
        if (!notification) error(id, kServerNotInitialized, "initialize must be called first");
        return;
    }

    Responder r;
    r.st_ = std::make_shared<Responder::State>();
    r.st_->send = send_;
    r.st_->id = id;
    r.st_->notification = notification;
    try {
        entry.handler(params, r);
    } catch (const std::exception& e) {
        r.fail(kInternalError, std::string("internal error: ") + e.what());
    } catch (...) {
        r.fail(kInternalError, "internal error");
    }
}

bool getString(const json& params, const char* key, std::string& out, bool required,
               const Responder& r) {
    auto it = params.find(key);
    if (it == params.end() || it->is_null()) {
        if (required) r.fail(kInvalidParams, std::string("missing parameter: ") + key);
        return !required;
    }
    if (!it->is_string()) {
        r.fail(kInvalidParams, std::string("parameter must be a string: ") + key);
        return false;
    }
    out = it->get<std::string>();
    return true;
}

bool getInt(const json& params, const char* key, int64_t& out, bool required,
            const Responder& r) {
    auto it = params.find(key);
    if (it == params.end() || it->is_null()) {
        if (required) r.fail(kInvalidParams, std::string("missing parameter: ") + key);
        return !required;
    }
    if (!it->is_number_integer()) {
        r.fail(kInvalidParams, std::string("parameter must be an integer: ") + key);
        return false;
    }
    out = it->get<int64_t>();
    return true;
}

bool getBool(const json& params, const char* key, bool& out, const Responder& r) {
    auto it = params.find(key);
    if (it == params.end() || it->is_null()) return true;
    if (!it->is_boolean()) {
        r.fail(kInvalidParams, std::string("parameter must be a boolean: ") + key);
        return false;
    }
    out = it->get<bool>();
    return true;
}

}  // namespace panfs::rpc
