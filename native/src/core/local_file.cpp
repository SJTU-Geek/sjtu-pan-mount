#include "local_file.h"

#include <cstring>
#include <filesystem>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace panfs {

static std::filesystem::path toFsPath(const std::string& utf8) {
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

void LocalFile::remove(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(toFsPath(path), ec);
}

#ifdef _WIN32

static Status lastErrorStatus() {
    DWORD e = GetLastError();
    return (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL) ? Status::DiskFull
                                                                 : Status::IoError;
}

Status LocalFile::open(const std::string& path) {
    close();
    // FILE_SHARE_WRITE: the host process writes downloaded ranges into the
    // cache file and reads it for uploads (file handoff, see HostBackend).
    HANDLE h = CreateFileW(toFsPath(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return lastErrorStatus();
    // Sparse so that partially cached large files do not occupy real disk space.
    DWORD ret = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr);
    h_ = h;
    return Status::Ok;
}

bool LocalFile::isOpen() const { return h_ != nullptr; }

void LocalFile::close() {
    if (h_) CloseHandle(static_cast<HANDLE>(h_));
    h_ = nullptr;
}

Status LocalFile::pread(uint64_t off, char* buf, size_t len) {
    while (len > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD chunk = len > (1u << 30) ? (1u << 30) : static_cast<DWORD>(len);
        DWORD got = 0;
        if (!ReadFile(static_cast<HANDLE>(h_), buf, chunk, &got, &ov)) {
            if (GetLastError() != ERROR_HANDLE_EOF) return Status::IoError;
            got = 0;
        }
        if (got == 0) {  // past EOF: zero fill
            memset(buf, 0, len);
            return Status::Ok;
        }
        off += got;
        buf += got;
        len -= got;
    }
    return Status::Ok;
}

Status LocalFile::pwrite(uint64_t off, const char* buf, size_t len) {
    while (len > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD chunk = len > (1u << 30) ? (1u << 30) : static_cast<DWORD>(len);
        DWORD put = 0;
        if (!WriteFile(static_cast<HANDLE>(h_), buf, chunk, &put, &ov)) return lastErrorStatus();
        if (put == 0) return Status::IoError;
        off += put;
        buf += put;
        len -= put;
    }
    return Status::Ok;
}

Status LocalFile::truncate(uint64_t size) {
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(static_cast<HANDLE>(h_), FileEndOfFileInfo, &info,
                                    sizeof info))
        return lastErrorStatus();
    return Status::Ok;
}

Status LocalFile::sync() {
    return FlushFileBuffers(static_cast<HANDLE>(h_)) ? Status::Ok : Status::IoError;
}

#else  // POSIX

static Status errnoStatus() {
    return (errno == ENOSPC || errno == EDQUOT) ? Status::DiskFull : Status::IoError;
}

Status LocalFile::open(const std::string& path) {
    close();
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return errnoStatus();
    fd_ = fd;
    return Status::Ok;
}

bool LocalFile::isOpen() const { return fd_ >= 0; }

void LocalFile::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

Status LocalFile::pread(uint64_t off, char* buf, size_t len) {
    while (len > 0) {
        ssize_t got = ::pread(fd_, buf, len, static_cast<off_t>(off));
        if (got < 0) {
            if (errno == EINTR) continue;
            return Status::IoError;
        }
        if (got == 0) {
            memset(buf, 0, len);
            return Status::Ok;
        }
        off += static_cast<uint64_t>(got);
        buf += got;
        len -= static_cast<size_t>(got);
    }
    return Status::Ok;
}

Status LocalFile::pwrite(uint64_t off, const char* buf, size_t len) {
    while (len > 0) {
        ssize_t put = ::pwrite(fd_, buf, len, static_cast<off_t>(off));
        if (put < 0) {
            if (errno == EINTR) continue;
            return errnoStatus();
        }
        off += static_cast<uint64_t>(put);
        buf += put;
        len -= static_cast<size_t>(put);
    }
    return Status::Ok;
}

Status LocalFile::truncate(uint64_t size) {
    return ::ftruncate(fd_, static_cast<off_t>(size)) == 0 ? Status::Ok : errnoStatus();
}

Status LocalFile::sync() { return ::fsync(fd_) == 0 ? Status::Ok : Status::IoError; }

#endif

}  // namespace panfs
