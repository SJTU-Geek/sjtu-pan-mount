#include "http_channel.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#endif

namespace panfs {

std::string HttpChannel::escape(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

#ifdef _WIN32

namespace {
struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
};
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
Status transportError() {
    return GetLastError() == ERROR_WINHTTP_TIMEOUT ? Status::Timeout : Status::Network;
}
}  // namespace

struct HttpChannel::Impl {
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    std::wstring auth;
};

HttpChannel::HttpChannel(const std::string& baseUrl, const std::string& token) : impl_(new Impl) {
    // baseUrl is validated by the caller: http://127.0.0.1:<port>
    INTERNET_PORT port = static_cast<INTERNET_PORT>(std::atoi(baseUrl.c_str() + baseUrl.rfind(':') + 1));
    impl_->session = WinHttpOpen(L"panfs", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                 WINHTTP_NO_PROXY_BYPASS, 0);
    if (impl_->session) impl_->connect = WinHttpConnect(impl_->session, L"127.0.0.1", port, 0);
    impl_->auth = L"Authorization: Bearer " + widen(token) + L"\r\n";
}

HttpChannel::~HttpChannel() {
    if (impl_->connect) WinHttpCloseHandle(impl_->connect);
    if (impl_->session) WinHttpCloseHandle(impl_->session);
    delete impl_;
}

bool HttpChannel::supported() { return true; }

namespace {
Status readStatus(HINTERNET h, int& status) {
    DWORD code = 0, len = sizeof code;
    if (!WinHttpQueryHeaders(h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX))
        return Status::Network;
    status = static_cast<int>(code);
    return Status::Ok;
}
Status readSmallBody(HINTERNET h, std::string& body) {
    char buf[4096];
    DWORD got = 0;
    for (;;) {
        if (!WinHttpReadData(h, buf, sizeof buf, &got)) return transportError();
        if (got == 0) return Status::Ok;
        if (body.size() < 65536) body.append(buf, got);
    }
}
}  // namespace

HttpChannel::Result HttpChannel::get(const std::string& target,
                                     const std::function<Status(uint64_t, const char*, size_t)>& sink,
                                     int timeoutMs) {
    Result res;
    if (!impl_->connect) return res.st = Status::Network, res;
    Handle req;
    req.h = WinHttpOpenRequest(impl_->connect, L"GET", widen(target).c_str(), nullptr,
                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req.h) return res.st = Status::Network, res;
    WinHttpSetTimeouts(req.h, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    if (!WinHttpSendRequest(req.h, impl_->auth.c_str(), static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA,
                            0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr))
        return res.st = transportError(), res;
    if ((res.st = readStatus(req.h, res.status)) != Status::Ok) return res;
    if (res.status < 200 || res.status >= 300) {
        res.st = readSmallBody(req.h, res.body);
        return res;
    }
    // Large reads straight into a reusable buffer; WinHTTP hands out what has
    // arrived, so ask for a lot at a time.
    thread_local std::vector<char> buf(1 << 20);
    uint64_t off = 0;
    for (bool eof = false; !eof;) {
        size_t fill = 0;  // fill the buffer before handing it on: fewer, larger writes
        while (fill < buf.size()) {
            DWORD got = 0;
            if (!WinHttpReadData(req.h, buf.data() + fill, static_cast<DWORD>(buf.size() - fill), &got))
                return res.st = transportError(), res;
            if (got == 0) {
                eof = true;
                break;
            }
            fill += got;
        }
        if (fill == 0) break;
        Status s = sink(off, buf.data(), fill);
        if (s != Status::Ok) return res.st = s, res;
        off += fill;
    }
    res.st = Status::Ok;
    return res;
}

HttpChannel::Result HttpChannel::put(const std::string& target, uint64_t size,
                                     const std::function<Status(uint64_t, char*, size_t)>& source,
                                     const std::function<bool()>& cancelled, int timeoutMs) {
    Result res;
    if (!impl_->connect) return res.st = Status::Network, res;
    Handle req;
    req.h = WinHttpOpenRequest(impl_->connect, L"PUT", widen(target).c_str(), nullptr,
                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req.h) return res.st = Status::Network, res;
    WinHttpSetTimeouts(req.h, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    // Content-Length by hand: the total-length argument is 32-bit.
    std::wstring headers = impl_->auth + L"Content-Type: application/octet-stream\r\nContent-Length: " +
                           std::to_wstring(size) + L"\r\n";
    if (!WinHttpSendRequest(req.h, headers.c_str(), static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0,
                            WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH, 0))
        return res.st = transportError(), res;
    thread_local std::vector<char> buf(1 << 20);
    for (uint64_t off = 0; off < size;) {
        if (cancelled && cancelled()) return res.st = Status::Cancelled, res;  // closing aborts it
        size_t n = static_cast<size_t>(std::min<uint64_t>(buf.size(), size - off));
        Status s = source(off, buf.data(), n);
        if (s != Status::Ok) return res.st = s, res;
        for (size_t done = 0; done < n;) {
            DWORD wrote = 0;
            if (!WinHttpWriteData(req.h, buf.data() + done, static_cast<DWORD>(n - done), &wrote))
                return res.st = transportError(), res;
            done += wrote;
        }
        off += n;
    }
    if (!WinHttpReceiveResponse(req.h, nullptr)) return res.st = transportError(), res;
    if ((res.st = readStatus(req.h, res.status)) != Status::Ok) return res;
    res.st = readSmallBody(req.h, res.body);
    return res;
}

#else  // portable builds (tests): no HTTP channel

struct HttpChannel::Impl {};
HttpChannel::HttpChannel(const std::string&, const std::string&) {}
HttpChannel::~HttpChannel() = default;
bool HttpChannel::supported() { return false; }
HttpChannel::Result HttpChannel::get(const std::string&,
                                     const std::function<Status(uint64_t, const char*, size_t)>&, int) {
    return {};
}
HttpChannel::Result HttpChannel::put(const std::string&, uint64_t,
                                     const std::function<Status(uint64_t, char*, size_t)>&,
                                     const std::function<bool()>&, int) {
    return {};
}

#endif

}  // namespace panfs
