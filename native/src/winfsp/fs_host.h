// Glue between WinFsp's native API (FSP_FILE_SYSTEM_INTERFACE) and the Vfs.
#pragma once
#include <string>

#include "../core/vfs.h"

struct _FSP_FILE_SYSTEM;

namespace panfs {

struct FsHostOptions {
    std::wstring mountPoint;       // "P:" or a directory; empty = first free drive letter
    std::wstring volumeLabel = L"交大云盘";
    bool readOnly = false;
    // Mount as a network file system (UNC prefix kNetworkPrefix): Windows and
    // most applications treat it as a network drive (no indexing, no thumbnail
    // pre-scans, longer timeouts) instead of a local disk.
    bool network = false;
    // Mark files with FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS so that Explorer
    // does not download them just to draw thumbnails.
    bool recallAttribute = false;
    std::wstring debugLogPath;     // WinFsp request trace; empty = off
    unsigned threads = 16;
};

// UNC name of the drive when mounted as a network file system.
inline constexpr const wchar_t* kNetworkPrefix = L"\\sjtu-pan\\pan";

class FsHost {
public:
    FsHost(Vfs& vfs, FsHostOptions opt);
    ~FsHost();

    // Loads the WinFsp DLL. Returns false when WinFsp is not installed.
    static bool loadWinFsp();

    // Returns an NTSTATUS (0 on success) and fills `error` on failure.
    long mount(std::string& error);
    void unmount();
    std::wstring mountPoint() const { return actualMount_; }

    Vfs& vfs() { return vfs_; }
    const FsHostOptions& options() const { return opt_; }
    void* securityDescriptor() const { return sd_; }
    unsigned long securityDescriptorSize() const { return sdSize_; }

private:
    Vfs& vfs_;
    FsHostOptions opt_;
    _FSP_FILE_SYSTEM* fs_ = nullptr;
    void* sd_ = nullptr;
    unsigned long sdSize_ = 0;
    std::wstring actualMount_;
};

std::string wideToUtf8(const wchar_t* w, size_t len);
std::wstring utf8ToWide(const std::string& s);

}  // namespace panfs
