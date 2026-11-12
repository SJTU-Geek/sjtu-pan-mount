// Minimal positional file I/O used for the local cache (Win32 + POSIX).
#pragma once
#include <cstdint>
#include <string>

#include "types.h"

namespace panfs {

class LocalFile {
public:
    LocalFile() = default;
    ~LocalFile() { close(); }
    LocalFile(const LocalFile&) = delete;
    LocalFile& operator=(const LocalFile&) = delete;

    // Opens (creating if needed) a file for read/write. `path` is UTF-8.
    Status open(const std::string& path);
    bool isOpen() const;
    void close();

    // Both transfer exactly `len` bytes or fail. Reads past EOF yield zeros.
    Status pread(uint64_t off, char* buf, size_t len);
    Status pwrite(uint64_t off, const char* buf, size_t len);
    Status truncate(uint64_t size);
    Status sync();

    static void remove(const std::string& path);

private:
#ifdef _WIN32
    void* h_ = nullptr;
#else
    int fd_ = -1;
#endif
};

}  // namespace panfs
