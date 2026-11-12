// Small synchronous HTTPS client on top of WinHTTP (no third-party dependency).
#pragma once
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../core/types.h"

namespace panfs {

struct HttpRequest {
    std::string method = "GET";
    std::string url;  // absolute https URL (already percent-encoded)
    std::vector<std::pair<std::string, std::string>> headers;
    const char* body = nullptr;
    size_t bodyLen = 0;
    int timeoutMs = 30000;  // applies to resolve/connect/send/receive individually
    bool followRedirects = true;
    // When set, the response body of a 2xx reply is written here (at most
    // sinkCap bytes) instead of into HttpResponse::body.
    char* sink = nullptr;
    size_t sinkCap = 0;
};

struct HttpResponse {
    int status = 0;
    std::string body;        // small bodies / error bodies (capped)
    size_t sinkLen = 0;      // bytes written to the sink
    bool sinkOverflow = false;
    std::map<std::string, std::string> headers;  // lower-cased names
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // Returns Ok whenever an HTTP response was received (any status code);
    // Network / Timeout for transport failures.
    Status request(const HttpRequest& req, HttpResponse& resp);

private:
    void* session_ = nullptr;
};

// Percent-encodes every byte except RFC 3986 unreserved characters.
std::string urlEscape(const std::string& s);
// Encodes each path segment, keeping '/' separators.
std::string urlEscapePath(const std::string& path);

}  // namespace panfs
