// panfs.exe — mounts the SJTU cloud drive as a local disk through WinFsp.
//
// The process is meant to be spawned by a host application (J-AIDE) and is
// controlled with JSON lines:
//   stdin  (commands):  {"cmd":"credentials","accessToken":"..","libraryId":"..","spaceId":"..","userToken":".."}
//                       {"cmd":"refresh"}   {"cmd":"status"}   {"cmd":"unmount","flushTimeoutMs":30000}
//   stdout (events):    {"event":"mounted","mountPoint":"P:"}  {"event":"authRequired"}
//                       {"event":"uploadDone","path":"/a.txt"} {"event":"error","code":"..","message":".."} ...
// Closing stdin unmounts and exits, so the drive never outlives the host.
// Secrets are only accepted on stdin, never on the command line.
#include <winfsp/winfsp.h>

#include <fcntl.h>
#include <io.h>
#include <shellapi.h>
#include <shlobj.h>

#include <atomic>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>

#include "../third_party/nlohmann/json.hpp"
#include "core/mem_backend.h"
#include "core/vfs.h"
#include "smh/smh_backend.h"
#include "winfsp/fs_host.h"

using namespace panfs;
using json = nlohmann::json;

namespace {

std::mutex g_outMu;
HANDLE g_stopEvent = nullptr;
std::atomic<int> g_flushTimeoutMs{0};

void emitJson(const json& j) {
    std::string line = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    std::lock_guard<std::mutex> g(g_outMu);
    fwrite(line.data(), 1, line.size(), stdout);
    fflush(stdout);
}

void emitError(const std::string& code, const std::string& message, long ntstatus = 0) {
    json j = {{"event", "error"}, {"code", code}, {"message", message}};
    if (ntstatus) {
        char buf[16];
        snprintf(buf, sizeof buf, "0x%08lX", static_cast<unsigned long>(ntstatus));
        j["ntstatus"] = buf;
    }
    emitJson(j);
}

void emitLog(const std::string& message) { emitJson({{"event", "log"}, {"message", message}}); }

BOOL WINAPI consoleHandler(DWORD) {
    if (g_stopEvent) SetEvent(g_stopEvent);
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
        "panfs.exe [options]\n"
        "  --mount <X:|dir>       mount point (default: first free drive letter)\n"
        "  --cache-dir <dir>      local cache (default: %LOCALAPPDATA%\\sjtu-pan-mount\\cache)\n"
        "  --cache-limit-mb <n>   soft limit for cached remote data (default 4096)\n"
        "  --dir-ttl-ms <n>       directory listing freshness (default 10000)\n"
        "  --upload-delay-ms <n>  wait after the last close before uploading (default 2000)\n"
        "  --upload-workers <n>   files uploaded concurrently (default 6)\n"
        "  --label <text>         volume label\n"
        "  --read-only            mount read-only\n"
        "  --recall-attr          flag files as recall-on-data-access (no Explorer thumbnails)\n"
        "  --no-read-verify       do not check the content checksum of range reads\n"
        "  --base-url <url>       API endpoint (default https://pan.sjtu.edu.cn)\n"
        "  --debug-log <file>     write a WinFsp request trace\n"
        "  --mem                  use an in-memory demo backend (no account needed)\n",
        stderr);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);

    FsHostOptions fo;
    VfsOptions vo;
    std::wstring cacheDir = defaultCacheDir();
    std::string baseUrl = "https://pan.sjtu.edu.cn";
    bool mem = false, verify = true;

    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--mount") fo.mountPoint = next();
        else if (a == L"--cache-dir") cacheDir = next();
        else if (a == L"--cache-limit-mb") vo.cacheLimit = _wtoi64(next().c_str()) * (1ull << 20);
        else if (a == L"--dir-ttl-ms") vo.dirTtlMs = _wtoi(next().c_str());
        else if (a == L"--upload-delay-ms") vo.uploadDelayMs = _wtoi(next().c_str());
        else if (a == L"--upload-workers") vo.uploadWorkers = _wtoi(next().c_str());
        else if (a == L"--label") fo.volumeLabel = next();
        else if (a == L"--read-only") fo.readOnly = vo.readOnly = true;
        else if (a == L"--recall-attr") fo.recallAttribute = true;
        else if (a == L"--no-read-verify") verify = false;
        else if (a == L"--base-url") {
            std::wstring w = next();
            baseUrl = wideToUtf8(w.data(), w.size());
        } else if (a == L"--debug-log") fo.debugLogPath = next();
        else if (a == L"--mem") mem = true;
        else {
            usage();
            return 2;
        }
    }
    vo.cacheDir = wideToUtf8(cacheDir.data(), cacheDir.size());

    if (!FsHost::loadWinFsp()) {
        emitError("winfspMissing", "WinFsp is not installed (https://winfsp.dev/rel/)");
        return 3;
    }

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(consoleHandler, TRUE);

    std::shared_ptr<IBackend> backend;
    std::shared_ptr<SmhBackend> smh;
    if (mem) {
        auto be = std::make_shared<MemBackend>();
        fillDemo(*be);
        backend = be;
    } else {
        smh = std::make_shared<SmhBackend>(baseUrl);
        smh->verifyReads = verify;
        smh->onAuthRequired = [] { emitJson({{"event", "authRequired"}}); };
        smh->log = [](const std::string& m) { emitLog(m); };
        backend = smh;
    }

    Vfs vfs(backend, vo, [](const Event& e) {
        json j = {{"event", e.type}, {"path", e.path}, {"pendingUploads", e.pending}};
        if (!e.detail.empty()) j["detail"] = e.detail;
        emitJson(j);
    });
    if (vfs.start() != Status::Ok) {
        emitError("cacheDir", "cannot prepare cache directory: " + vo.cacheDir);
        return 4;
    }

    // Reader thread: commands from the host. EOF means the host is gone.
    std::thread reader([&] {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            json j = json::parse(line, nullptr, false);
            if (!j.is_object()) {
                emitError("badCommand", "not a JSON object");
                continue;
            }
            std::string cmd = j.value("cmd", "");
            if (cmd == "credentials") {
                if (smh) {
                    SmhCredentials c;
                    c.accessToken = j.value("accessToken", "");
                    c.libraryId = j.value("libraryId", "");
                    c.spaceId = j.value("spaceId", "");
                    c.userToken = j.value("userToken", "");
                    if (!c.valid()) emitError("badCommand", "credentials are incomplete");
                    else smh->setCredentials(c);
                }
            } else if (cmd == "refresh") {
                vfs.invalidateAll();
            } else if (cmd == "status") {
                emitJson({{"event", "status"}, {"pendingUploads", vfs.pendingUploads()}});
            } else if (cmd == "unmount") {
                g_flushTimeoutMs = j.value("flushTimeoutMs", 0);
                break;
            } else {
                emitError("badCommand", "unknown cmd: " + cmd);
            }
        }
        SetEvent(g_stopEvent);
    });
    reader.detach();

    int rc = 0;
    {
        FsHost host(vfs, fo);
        std::string err;
        long st = host.mount(err);
        if (st != 0) {
            emitError("mountFailed", err, st);
            rc = 5;
        } else {
            std::wstring mp = host.mountPoint();
            emitJson({{"event", "mounted"}, {"mountPoint", wideToUtf8(mp.data(), mp.size())}});
            WaitForSingleObject(g_stopEvent, INFINITE);
            host.unmount();  // no new writes can arrive after this
            vfs.releaseHandles();
        }
    }
    if (rc == 0) {
        // Give queued uploads a chance; whatever is left stays in the journal
        // and is uploaded on the next start.
        int wait = g_flushTimeoutMs.load();
        if (wait > 0) vfs.waitIdle(wait);
        size_t pending = vfs.pendingUploads();
        vfs.stop();
        emitJson({{"event", "unmounted"}, {"pendingUploads", pending}});
    } else {
        vfs.stop();
    }
    fflush(stdout);
    ExitProcess(static_cast<UINT>(rc));  // the reader thread may still block on stdin
}
