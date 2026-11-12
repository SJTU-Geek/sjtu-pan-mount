#include "http.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

#include <algorithm>

namespace panfs {

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w, size_t len) {
    if (!len) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), s.data(), n, nullptr, nullptr);
    return s;
}

Status transportError() {
    switch (GetLastError()) {
        case ERROR_WINHTTP_TIMEOUT:
            return Status::Timeout;
        case ERROR_WINHTTP_OPERATION_CANCELLED:
            return Status::Cancelled;
        default:
            return Status::Network;
    }
}

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
};

}  // namespace

std::string urlEscape(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string urlEscapePath(const std::string& path) {
    std::string out;
    size_t i = 0;
    while (i <= path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        out += urlEscape(path.substr(i, j - i));
        if (j < path.size()) out += '/';
        i = j + 1;
    }
    return out;
}

HttpClient::HttpClient() {
    session_ = WinHttpOpen(L"sjtu-pan-mount/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session_)  // Windows 8.0 and older do not know AUTOMATIC_PROXY
        session_ = WinHttpOpen(L"sjtu-pan-mount/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session_) {
        DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(session_, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);
    }
}

HttpClient::~HttpClient() {
    if (session_) WinHttpCloseHandle(session_);
}

Status HttpClient::request(const HttpRequest& req, HttpResponse& resp) {
    resp = HttpResponse{};
    if (!session_) return Status::Network;

    std::wstring wurl = widen(req.url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc))
        return Status::InvalidParameter;
    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring object(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.lpszExtraInfo) object.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

    Handle conn, hreq;
    conn.h = WinHttpConnect(session_, host.c_str(), uc.nPort, 0);
    if (!conn.h) return transportError();
    hreq.h = WinHttpOpenRequest(conn.h, widen(req.method).c_str(), object.c_str(), nullptr,
                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                secure ? WINHTTP_FLAG_SECURE : 0);
    if (!hreq.h) return transportError();
    WinHttpSetTimeouts(hreq.h, req.timeoutMs, req.timeoutMs, req.timeoutMs, req.timeoutMs);
    if (!req.followRedirects) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(hreq.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    }

    std::wstring headers;
    for (auto& [k, v] : req.headers) headers += widen(k) + L": " + widen(v) + L"\r\n";
    if (!headers.empty() &&
        !WinHttpAddRequestHeaders(hreq.h, headers.c_str(), static_cast<DWORD>(headers.size()),
                                  WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
        return transportError();

    if (req.bodyLen > 0xFFFFFFFFull) return Status::InvalidParameter;
    DWORD total = static_cast<DWORD>(req.bodyLen);
    if (!WinHttpSendRequest(hreq.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            req.bodyLen ? const_cast<char*>(req.body) : WINHTTP_NO_REQUEST_DATA,
                            total, total, 0))
        return transportError();
    if (!WinHttpReceiveResponse(hreq.h, nullptr)) return transportError();

    DWORD status = 0, sz = sizeof status;
    if (!WinHttpQueryHeaders(hreq.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX))
        return transportError();
    resp.status = static_cast<int>(status);

    // Raw headers: "Name: value\r\n..." (first line is the status line).
    DWORD hlen = 0;
    WinHttpQueryHeaders(hreq.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                        nullptr, &hlen, WINHTTP_NO_HEADER_INDEX);
    if (hlen) {
        std::wstring raw(hlen / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(hreq.h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &hlen,
                                WINHTTP_NO_HEADER_INDEX)) {
            std::string all = narrow(raw.data(), hlen / sizeof(wchar_t));
            size_t pos = 0;
            while (pos < all.size()) {
                size_t eol = all.find("\r\n", pos);
                if (eol == std::string::npos) eol = all.size();
                std::string line = all.substr(pos, eol - pos);
                pos = eol + 2;
                size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                std::string name = line.substr(0, colon);
                std::transform(name.begin(), name.end(), name.begin(),
                               [](unsigned char c) { return static_cast<char>(tolower(c)); });
                size_t v = colon + 1;
                while (v < line.size() && line[v] == ' ') v++;
                resp.headers[name] = line.substr(v);
            }
        }
    }

    bool toSink = req.sink && resp.status >= 200 && resp.status < 300;
    const size_t kBodyCap = 8u << 20;  // metadata replies are far smaller
    char tmp[64 * 1024];
    for (;;) {
        DWORD got = 0;
        char* dst = tmp;
        DWORD cap = sizeof tmp;
        if (toSink && resp.sinkLen < req.sinkCap) {
            dst = req.sink + resp.sinkLen;
            cap = static_cast<DWORD>(std::min<size_t>(req.sinkCap - resp.sinkLen, 1u << 20));
        }
        if (!WinHttpReadData(hreq.h, dst, cap, &got)) return transportError();
        if (got == 0) break;
        if (toSink) {
            if (dst == tmp) {  // more data than the caller asked for: stop downloading
                resp.sinkOverflow = true;
                break;
            }
            resp.sinkLen += got;
        } else if (resp.body.size() < kBodyCap) {
            resp.body.append(tmp, got);
        }
    }
    return Status::Ok;
}

}  // namespace panfs
