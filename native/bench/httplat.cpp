// Data-channel experiment: GET latency/throughput against the J-AIDE HTTP gateway
// (scripts/pan-transport-bench/gw-probe.mjs), WinHTTP vs raw Winsock.
// GET latency/throughput against the local gateway: WinHTTP vs raw Winsock.
//   httplat winhttp|raw <port> <token> <count> <len>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

static double now() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static std::string target(int i, size_t len) {
    uint64_t block = (uint64_t)((i * 2654435761u) % 1000);
    return "/read?path=%2Fbench%2Fbig1.bin&version=v&offset=" + std::to_string(block << 20) + "&length=" + std::to_string(len);
}

int main(int argc, char** argv) {
    std::string mode = argv[1];
    int port = atoi(argv[2]);
    std::string token = argv[3];
    int count = atoi(argv[4]);
    size_t len = strtoull(argv[5], nullptr, 10);
    std::vector<char> buf(std::max<size_t>(len, 1 << 20));
    std::vector<double> lat;
    double t0 = now();
    if (mode == "winhttp") {
        HINTERNET s = WinHttpOpen(L"lat", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
        HINTERNET c = WinHttpConnect(s, L"127.0.0.1", (INTERNET_PORT)port, 0);
        std::wstring auth = L"Authorization: Bearer " + std::wstring(token.begin(), token.end()) + L"\r\n";
        for (int i = 0; i < count; i++) {
            double t = now();
            std::string tg = target(i, len);
            HINTERNET r = WinHttpOpenRequest(c, L"GET", std::wstring(tg.begin(), tg.end()).c_str(), nullptr, nullptr, nullptr, 0);
            WinHttpSendRequest(r, auth.c_str(), (DWORD)-1, nullptr, 0, 0, 0);
            WinHttpReceiveResponse(r, nullptr);
            size_t got = 0; DWORD n = 0;
            while (WinHttpReadData(r, buf.data() + got, (DWORD)(buf.size() - got), &n) && n) got += n;
            WinHttpCloseHandle(r);
            if (got != len) { printf("short %zu\n", got); return 1; }
            lat.push_back(now() - t);
        }
    } else {
        WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
        SOCKET so = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int one = 1; setsockopt(so, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof one);
        int rb = 4 << 20; setsockopt(so, SOL_SOCKET, SO_RCVBUF, (char*)&rb, sizeof rb);
        sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((u_short)port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(so, (sockaddr*)&a, sizeof a)) { printf("connect failed\n"); return 1; }
        std::string hdr;
        for (int i = 0; i < count; i++) {
            double t = now();
            std::string req = "GET " + target(i, len) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + token + "\r\n\r\n";
            send(so, req.data(), (int)req.size(), 0);
            hdr.clear();
            char ch[4096]; size_t body = 0; size_t clen = 0; bool inBody = false;
            while (!inBody) {
                int n = recv(so, ch, sizeof ch, 0);
                if (n <= 0) { printf("recv failed\n"); return 1; }
                hdr.append(ch, n);
                size_t e = hdr.find("\r\n\r\n");
                if (e != std::string::npos) {
                    size_t p = hdr.find("Content-Length: "); if (p == std::string::npos) p = hdr.find("content-length: ");
                    clen = strtoull(hdr.c_str() + p + 16, nullptr, 10);
                    body = hdr.size() - (e + 4);
                    memcpy(buf.data(), hdr.data() + e + 4, body);
                    inBody = true;
                }
            }
            while (body < clen) { int n = recv(so, buf.data() + body, (int)std::min<size_t>(clen - body, 1 << 20), 0); if (n <= 0) { printf("recv body failed\n"); return 1; } body += n; }
            lat.push_back(now() - t);
        }
    }
    double total = now() - t0;
    std::sort(lat.begin(), lat.end());
    printf("%s len=%zu n=%d p50=%.2fms p90=%.2fms mean=%.2fms throughput=%.0f MB/s\n", mode.c_str(), len, count,
           lat[lat.size() / 2], lat[lat.size() * 9 / 10], total / count, (double)len * count / (1 << 20) / (total / 1000));
}
