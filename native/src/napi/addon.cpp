// panfs.node — the panfs App inside the host process (Node / Electron main),
// over Node-API. Same JSON-RPC messages as panfs.exe, but delivered by
// function calls instead of stdin/stdout, plus direct cache-file I/O for the
// data handoff (no Node fs thread pool involved).
//
//   const fs = require('panfs.node')
//   const h = fs.start({ cacheDir }, (line) => { /* message from panfs, or undefined = exit */ })
//   fs.send(h, '{"jsonrpc":"2.0","id":1,"method":"initialize",...}')
//   fs.pwrite(file, position, buffer)  -> bytes written
//   fs.pread(file, position, length)   -> Buffer (zeros past the end)
//   fs.stop(h)                          // unmounts; no more messages afterwards
#include <node_api.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

#include "../app/app.h"

using namespace panfs;

namespace {

struct Instance {
    std::unique_ptr<App> app;
    napi_threadsafe_function tsfn = nullptr;
};

#define CHECK_NAPI(call)                                     \
    do {                                                     \
        if ((call) != napi_ok) {                             \
            napi_throw_error(env, nullptr, "napi: " #call); \
            return nullptr;                                  \
        }                                                    \
    } while (0)

void callJs(napi_env env, napi_value fn, void*, void* data) {
    std::unique_ptr<std::string> line(static_cast<std::string*>(data));
    if (!env || !fn) return;  // tearing down
    napi_value self, arg;
    napi_get_undefined(env, &self);
    if (line) napi_create_string_utf8(env, line->data(), line->size(), &arg);
    else napi_get_undefined(env, &arg);
    napi_call_function(env, self, fn, 1, &arg, nullptr);
}

std::string getString(napi_env env, napi_value v) {
    size_t len = 0;
    if (napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return {};
    std::string s(len, '\0');
    napi_get_value_string_utf8(env, v, s.data(), len + 1, &len);
    return s;
}

napi_value prop(napi_env env, napi_value obj, const char* name) {
    napi_value v = nullptr;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok || !has) return nullptr;
    napi_get_named_property(env, obj, name, &v);
    napi_valuetype t;
    napi_typeof(env, v, &t);
    return t == napi_undefined || t == napi_null ? nullptr : v;
}

int64_t getInt(napi_env env, napi_value v, int64_t def) {
    int64_t x = def;
    if (v) napi_get_value_int64(env, v, &x);
    return x;
}

Instance* instanceOf(napi_env env, napi_value v) {
    void* p = nullptr;
    if (napi_get_value_external(env, v, &p) != napi_ok) return nullptr;
    return static_cast<Instance*>(p);
}

void stopInstance(Instance* inst) {
    if (inst->app) {
        inst->app.reset();  // unmounts and joins every thread that could still send
        napi_release_threadsafe_function(inst->tsfn, napi_tsfn_release);
        inst->tsfn = nullptr;
    }
}

// start(options, onMessage) -> handle
napi_value Start(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    CHECK_NAPI(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "start(options, onMessage)");
        return nullptr;
    }
    AppConfig cfg;
    if (napi_value v = prop(env, argv[0], "cacheDir")) cfg.vfs.cacheDir = getString(env, v);
    if (napi_value v = prop(env, argv[0], "uploadWorkers"))
        cfg.vfs.uploadWorkers = static_cast<int>(getInt(env, v, cfg.vfs.uploadWorkers));
    if (napi_value v = prop(env, argv[0], "dirTtlMs"))
        cfg.vfs.dirTtlMs = static_cast<int>(getInt(env, v, cfg.vfs.dirTtlMs));
    if (napi_value v = prop(env, argv[0], "uploadDelayMs"))
        cfg.vfs.uploadDelayMs = static_cast<int>(getInt(env, v, cfg.vfs.uploadDelayMs));
    if (napi_value v = prop(env, argv[0], "mem")) napi_get_value_bool(env, v, &cfg.mem);
    if (cfg.vfs.cacheDir.empty()) {
        napi_throw_type_error(env, nullptr, "options.cacheDir is required");
        return nullptr;
    }

    auto* inst = new Instance;
    napi_value name;
    napi_create_string_utf8(env, "panfs", NAPI_AUTO_LENGTH, &name);
    if (napi_create_threadsafe_function(env, argv[1], nullptr, name, 0, 1, nullptr, nullptr, nullptr,
                                        callJs, &inst->tsfn) != napi_ok) {
        delete inst;
        napi_throw_error(env, nullptr, "cannot create the message callback");
        return nullptr;
    }
    napi_threadsafe_function tsfn = inst->tsfn;
    inst->app = std::make_unique<App>(
        std::move(cfg),
        [tsfn](const rpc::json& j) {
            auto* line = new std::string(j.dump(-1, ' ', false, rpc::json::error_handler_t::replace));
            if (napi_call_threadsafe_function(tsfn, line, napi_tsfn_nonblocking) != napi_ok) delete line;
        },
        [tsfn] { napi_call_threadsafe_function(tsfn, nullptr, napi_tsfn_nonblocking); });

    napi_value handle;
    CHECK_NAPI(napi_create_external(
        env, inst,
        [](napi_env, void* p, void*) {
            auto* i = static_cast<Instance*>(p);
            stopInstance(i);
            delete i;
        },
        nullptr, &handle));
    return handle;
}

// send(handle, line)
napi_value Send(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    CHECK_NAPI(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    Instance* inst = argc >= 2 ? instanceOf(env, argv[0]) : nullptr;
    if (!inst || !inst->app) {
        napi_throw_error(env, nullptr, "panfs is not running");
        return nullptr;
    }
    std::string line = getString(env, argv[1]);
    if (!line.empty()) inst->app->server().handleLine(line);
    return nullptr;
}

// stop(handle)
napi_value Stop(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    CHECK_NAPI(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    if (Instance* inst = argc >= 1 ? instanceOf(env, argv[0]) : nullptr) stopInstance(inst);
    return nullptr;
}

HANDLE openShared(const std::string& path, bool write) {
    int n = MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), w.data(), n);
    return CreateFileW(w.c_str(), write ? GENERIC_WRITE : GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

// pwrite(file, position, buffer) -> bytes written (throws on failure)
napi_value PWrite(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    CHECK_NAPI(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    std::string path = getString(env, argv[0]);
    int64_t pos = getInt(env, argv[1], -1);
    void* data = nullptr;
    size_t len = 0;
    bool isBuf = false;
    napi_is_buffer(env, argv[2], &isBuf);
    if (argc < 3 || pos < 0 || !isBuf || napi_get_buffer_info(env, argv[2], &data, &len) != napi_ok) {
        napi_throw_type_error(env, nullptr, "pwrite(file, position, buffer)");
        return nullptr;
    }
    HANDLE h = openShared(path, true);
    if (h == INVALID_HANDLE_VALUE) {
        napi_throw_error(env, "EIO", ("cannot open " + path).c_str());
        return nullptr;
    }
    size_t done = 0;
    bool ok = true;
    while (done < len && ok) {
        OVERLAPPED ov = {};
        uint64_t at = static_cast<uint64_t>(pos) + done;
        ov.Offset = static_cast<DWORD>(at);
        ov.OffsetHigh = static_cast<DWORD>(at >> 32);
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 1u << 30)), wrote = 0;
        ok = WriteFile(h, static_cast<char*>(data) + done, chunk, &wrote, &ov) && wrote > 0;
        done += wrote;
    }
    CloseHandle(h);
    if (!ok) {
        napi_throw_error(env, "EIO", "write failed");
        return nullptr;
    }
    napi_value r;
    napi_create_int64(env, static_cast<int64_t>(done), &r);
    return r;
}

// pread(file, position, length) -> Buffer
napi_value PRead(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    CHECK_NAPI(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    std::string path = getString(env, argv[0]);
    int64_t pos = getInt(env, argv[1], -1), len = getInt(env, argv[2], -1);
    if (argc < 3 || pos < 0 || len < 0) {
        napi_throw_type_error(env, nullptr, "pread(file, position, length)");
        return nullptr;
    }
    void* data = nullptr;
    napi_value buf;
    CHECK_NAPI(napi_create_buffer(env, static_cast<size_t>(len), &data, &buf));
    HANDLE h = openShared(path, false);
    if (h == INVALID_HANDLE_VALUE) {
        napi_throw_error(env, "EIO", ("cannot open " + path).c_str());
        return nullptr;
    }
    size_t done = 0;
    while (done < static_cast<size_t>(len)) {
        OVERLAPPED ov = {};
        uint64_t at = static_cast<uint64_t>(pos) + done;
        ov.Offset = static_cast<DWORD>(at);
        ov.OffsetHigh = static_cast<DWORD>(at >> 32);
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(len) - done, 1u << 30)), got = 0;
        if (!ReadFile(h, static_cast<char*>(data) + done, chunk, &got, &ov) || got == 0) break;
        done += got;
    }
    CloseHandle(h);
    if (done < static_cast<size_t>(len)) memset(static_cast<char*>(data) + done, 0, static_cast<size_t>(len) - done);
    return buf;
}

napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor props[] = {
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"send", nullptr, Send, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stop", nullptr, Stop, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pwrite", nullptr, PWrite, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pread", nullptr, PRead, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof props / sizeof props[0], props);
    return exports;
}

}  // namespace

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
