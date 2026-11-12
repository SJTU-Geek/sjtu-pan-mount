#include "types.h"

#include <chrono>

namespace panfs {

const char* statusName(Status s) {
    switch (s) {
        case Status::Ok: return "Ok";
        case Status::NotFound: return "NotFound";
        case Status::PathNotFound: return "PathNotFound";
        case Status::Exists: return "Exists";
        case Status::NotEmpty: return "NotEmpty";
        case Status::AccessDenied: return "AccessDenied";
        case Status::AuthRequired: return "AuthRequired";
        case Status::QuotaExceeded: return "QuotaExceeded";
        case Status::Conflict: return "Conflict";
        case Status::Network: return "Network";
        case Status::Timeout: return "Timeout";
        case Status::Busy: return "Busy";
        case Status::InvalidName: return "InvalidName";
        case Status::IsDirectory: return "IsDirectory";
        case Status::NotDirectory: return "NotDirectory";
        case Status::Cancelled: return "Cancelled";
        case Status::IoError: return "IoError";
        case Status::DiskFull: return "DiskFull";
        case Status::EndOfFile: return "EndOfFile";
        case Status::InvalidParameter: return "InvalidParameter";
        case Status::Unknown: return "Unknown";
    }
    return "?";
}

bool isTransient(Status s) {
    switch (s) {
        case Status::Network:
        case Status::Timeout:
        case Status::Busy:
        case Status::Unknown:
        case Status::AuthRequired:  // becomes retryable once the user logs in again
            return true;
        default:
            return false;
    }
}

static const uint64_t kEpochDiff = 116444736000000000ULL;  // 1601 -> 1970 in 100ns

FileTime nowFileTime() {
    using namespace std::chrono;
    auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    return static_cast<uint64_t>(ns / 100) + kEpochDiff;
}

FileTime unixMsToFileTime(int64_t ms) {
    if (ms <= 0) return kEpochDiff;
    return static_cast<uint64_t>(ms) * 10000ULL + kEpochDiff;
}

std::string parentPath(const std::string& path) {
    auto pos = path.find_last_of('/');
    if (pos == std::string::npos || pos == 0) return "/";
    return path.substr(0, pos);
}

std::string baseName(const std::string& path) {
    auto pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

std::string joinPath(const std::string& dir, const std::string& name) {
    if (dir.empty() || dir == "/") return "/" + name;
    return dir + "/" + name;
}

std::vector<std::string> splitPath(const std::string& path) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') i++;
        size_t j = i;
        while (j < path.size() && path[j] != '/') j++;
        if (j > i) out.push_back(path.substr(i, j - i));
        i = j;
    }
    return out;
}

std::string lowerKey(const std::string& name) {
    std::string k = name;
    for (auto& c : k)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return k;
}

}  // namespace panfs
