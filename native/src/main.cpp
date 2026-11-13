// panfs.exe — mounts the SJTU cloud drive as a local disk through WinFsp.
//
// panfs owns the file system model (caching, write-back, semantics); the host
// application (J-AIDE) owns the cloud: login, HTTP, retries. They talk JSON-RPC
// 2.0 in both directions, one message per line on stdin / stdout (stderr
// carries free-form logs). File contents never cross that channel: they go
// through panfs's cache files, or a local HTTP gateway run by the host. See
// README "与宿主的协议". The same App also runs inside Node as panfs.node
// (src/napi/addon.cpp).
//
// Closing stdin (or the "exit" notification) unmounts without waiting for
// uploads and exits, so the drive never outlives the host. Unfinished uploads
// stay in the journal and resume on the next start.
#include <winfsp/winfsp.h>

#include <fcntl.h>
#include <io.h>
#include <shlobj.h>

#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#include "app/app.h"
#include "version.h"

using namespace panfs;
using json = rpc::json;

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

void usage() {
    fputs(
        "panfs.exe [options]   (controlled with JSON-RPC 2.0 over stdin/stdout)\n"
        "  --cache-dir <dir>      local cache (default: %LOCALAPPDATA%\\sjtu-pan-mount\\cache)\n"
        "  --cache-limit-mb <n>   soft limit for cached remote data (default 4096)\n"
        "  --dir-ttl-ms <n>       directory listing freshness (default 10000)\n"
        "  --upload-delay-ms <n>  wait after the last close before uploading (default 2000)\n"
        "  --upload-workers <n>   files uploaded concurrently (default 6)\n"
        "  --recall-attr          flag files as recall-on-data-access (no Explorer thumbnails)\n"
        "  --debug-log <file>     write a WinFsp request trace\n"
        "  --mem                  use an in-memory demo backend instead of the host\n"
        "  --version              print the version and exit\n",
        stderr);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);

    AppConfig cfg;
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
        else if (a == L"--debug-log") cfg.host.debugLogPath = next();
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

    // static: lives until ExitProcess
    static App app(std::move(cfg), writeMessage, [] { SetEvent(g_exitEvent); });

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
