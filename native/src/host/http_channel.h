// Data channel to a local HTTP gateway run by the host (alternative to handing
// data over through the cache files). Loopback only, no proxy, bearer token.
//
//   GET  /read?path=&version=&offset=&length=      -> exactly `length` bytes
//   PUT  /upload?path=&size=&uploadId=[&ifAbsent=1][&ifVersion=]  body: the file
//                                                   -> JSON entry
// Errors: non-2xx with {"reason": "<Status name>", "message": "..."}.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "../core/types.h"

namespace panfs {

class HttpChannel {
public:
    // baseUrl: http://127.0.0.1:<port>
    HttpChannel(const std::string& baseUrl, const std::string& token);
    ~HttpChannel();
    HttpChannel(const HttpChannel&) = delete;
    HttpChannel& operator=(const HttpChannel&) = delete;

    struct Result {
        Status st = Status::Unknown;  // transport outcome; Ok when a reply arrived
        int status = 0;               // HTTP status
        std::string body;             // body of a non-streamed reply (capped)
    };

    // Streams the reply body of a 2xx GET into `sink` (offset within the body,
    // data). A non-2xx body is returned in Result::body.
    Result get(const std::string& target, const std::function<Status(uint64_t, const char*, size_t)>& sink,
               int timeoutMs);
    // PUT with a body of `size` bytes pulled from `source` (offset, buffer,
    // length). Aborts with Cancelled when `cancelled` becomes true.
    Result put(const std::string& target, uint64_t size,
               const std::function<Status(uint64_t, char*, size_t)>& source,
               const std::function<bool()>& cancelled, int timeoutMs);

    static bool supported();
    static std::string escape(const std::string& s);  // percent-encode a query value

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace panfs
