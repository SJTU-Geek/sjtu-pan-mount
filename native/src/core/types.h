// Common types shared by the portable core (no Windows headers here).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace panfs {

enum class Status {
    Ok = 0,
    NotFound,          // final path component does not exist
    PathNotFound,      // an intermediate component does not exist
    Exists,            // name collision
    NotEmpty,          // directory not empty
    AccessDenied,
    AuthRequired,      // credentials missing or expired and could not be refreshed
    QuotaExceeded,     // remote quota exhausted
    Conflict,          // remote object changed behind our back
    Network,           // connection level failure
    Timeout,
    Busy,              // throttled / server temporarily unavailable
    InvalidName,
    IsDirectory,
    NotDirectory,
    Cancelled,
    IoError,           // local cache I/O failure
    DiskFull,          // local cache disk full
    EndOfFile,
    InvalidParameter,
    Unknown,
};

const char* statusName(Status s);

// True for failures that are worth retrying automatically.
bool isTransient(Status s);

// Windows FILETIME units: 100ns ticks since 1601-01-01 UTC.
using FileTime = uint64_t;

FileTime nowFileTime();
FileTime unixMsToFileTime(int64_t ms);

// Paths inside the core are UTF-8, '/'-separated and absolute ("/" is the root).
std::string parentPath(const std::string& path);
std::string baseName(const std::string& path);
std::string joinPath(const std::string& dir, const std::string& name);
std::vector<std::string> splitPath(const std::string& path);

// Case-insensitive lookup key. Only ASCII is folded; see README (known limits).
std::string lowerKey(const std::string& name);

}  // namespace panfs
