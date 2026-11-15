#include "fs_host.h"

#include <winfsp/winfsp.h>

#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <vector>

namespace panfs {

std::string wideToUtf8(const wchar_t* w, size_t len) {
    if (!len) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

namespace {

// Characters that are legal in cloud names but not in Windows names are shown
// in the Unicode private use area (same convention as WSL / Cygwin / rclone).
const wchar_t kPrivateBase = 0xF000;

bool winInvalid(wchar_t c) {
    return c < 0x20 || c == L'\\' || c == L':' || c == L'*' || c == L'?' || c == L'"' ||
           c == L'<' || c == L'>' || c == L'|';
}

// Remote name (UTF-8) -> name shown on Windows.
std::wstring toWinName(const std::string& name) {
    std::wstring w = utf8ToWide(name);
    for (auto& c : w)
        if (winInvalid(c)) c = static_cast<wchar_t>(kPrivateBase + c);
    // A trailing dot or space is silently stripped by Win32; keep it addressable.
    if (!w.empty() && (w.back() == L'.' || w.back() == L' '))
        w.back() = static_cast<wchar_t>(kPrivateBase + w.back());
    return w;
}

// Core path ("/dir/file") -> Windows path ("\dir\file") with the remote case.
std::wstring toWinPath(const std::string& corePath) {
    auto parts = splitPath(corePath);
    if (parts.empty()) return L"\\";
    std::wstring out;
    for (auto& p : parts) {
        out += L'\\';
        out += toWinName(p);
    }
    return out;
}

// Windows path ("\dir\file") -> core path ("/dir/file").
std::string toCorePath(const wchar_t* path) {
    std::wstring w(path ? path : L"");
    for (auto& c : w) {
        if (c == L'\\') c = L'/';
        else if (c >= kPrivateBase && c < kPrivateBase + 0x80) c = static_cast<wchar_t>(c - kPrivateBase);
    }
    if (w.empty()) w = L"/";
    return wideToUtf8(w.data(), w.size());
}

NTSTATUS toNt(Status s) {
    switch (s) {
        case Status::Ok: return STATUS_SUCCESS;
        case Status::NotFound: return STATUS_OBJECT_NAME_NOT_FOUND;
        case Status::PathNotFound: return STATUS_OBJECT_PATH_NOT_FOUND;
        case Status::Exists: return STATUS_OBJECT_NAME_COLLISION;
        case Status::NotEmpty: return STATUS_DIRECTORY_NOT_EMPTY;
        case Status::AccessDenied: return STATUS_ACCESS_DENIED;
        case Status::AuthRequired: return STATUS_ACCESS_DENIED;
        case Status::QuotaExceeded: return STATUS_DISK_FULL;
        case Status::Conflict: return STATUS_FILE_INVALID;  // "externally altered"
        case Status::Network: return STATUS_NETWORK_UNREACHABLE;
        case Status::Timeout: return STATUS_IO_TIMEOUT;
        case Status::Busy: return STATUS_DEVICE_BUSY;
        case Status::InvalidName: return STATUS_OBJECT_NAME_INVALID;
        case Status::IsDirectory: return STATUS_FILE_IS_A_DIRECTORY;
        case Status::NotDirectory: return STATUS_NOT_A_DIRECTORY;
        case Status::Cancelled: return STATUS_CANCELLED;
        case Status::IoError: return STATUS_UNEXPECTED_IO_ERROR;
        case Status::DiskFull: return STATUS_DISK_FULL;
        case Status::EndOfFile: return STATUS_END_OF_FILE;
        case Status::InvalidParameter: return STATUS_INVALID_PARAMETER;
        case Status::Unknown: return STATUS_UNEXPECTED_NETWORK_ERROR;
    }
    return STATUS_UNSUCCESSFUL;
}

struct Ctx {
    OpenFile* h = nullptr;
    bool isDir = false;
    bool isRoot = false;
    std::mutex dirMu;
    std::vector<DirEntry> snapshot;
    bool snapshotValid = false;
};

FsHost* hostOf(FSP_FILE_SYSTEM* fs) { return static_cast<FsHost*>(fs->UserContext); }

// Attribute bits kept for the session (directory / reparse bits are structural).
const UINT32 kSettableAttrs = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                              FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
                              FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;

// New and overwritten files get ARCHIVE like on NTFS; directories do not.
UINT32 newAttrs(UINT32 requested, bool dir) {
    UINT32 a = requested & kSettableAttrs;
    return dir ? a : (a | FILE_ATTRIBUTE_ARCHIVE);
}

// The volume is case-insensitive. Without a normalized name WinFsp records the
// upper-cased name the file was opened with, which (among other things) turns
// a case-only rename into a no-op before it ever reaches us.
void setNormalizedName(FsHost* host, OpenFile* h, FSP_FSCTL_FILE_INFO* info) {
    std::wstring w = toWinPath(host->vfs().pathOf(h));
    FSP_FSCTL_OPEN_FILE_INFO* oi = FspFileSystemGetOpenFileInfo(info);
    size_t bytes = w.size() * sizeof(WCHAR);
    if (!oi->NormalizedName || bytes > oi->NormalizedNameSize) return;
    memcpy(oi->NormalizedName, w.data(), bytes);
    oi->NormalizedNameSize = static_cast<UINT16>(bytes);
}

const ULONG kAllocUnit = 4096;

void fill(FsHost* host, const FileInfo& in, FSP_FSCTL_FILE_INFO* out) {
    memset(out, 0, sizeof *out);
    if (in.isDir) {
        out->FileAttributes = FILE_ATTRIBUTE_DIRECTORY | (in.hasAttrs ? in.attrs : 0);
    } else {
        out->FileAttributes = in.hasAttrs ? in.attrs : FILE_ATTRIBUTE_ARCHIVE;
        if (host->options().recallAttribute)
            out->FileAttributes |= FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    }
    out->FileSize = in.size;
    uint64_t alloc = (std::max)(in.size, in.alloc);  // parenthesised: windows.h defines max
    out->AllocationSize = (alloc + kAllocUnit - 1) / kAllocUnit * kAllocUnit;
    out->CreationTime = in.ctime;
    out->LastAccessTime = in.mtime;
    out->LastWriteTime = in.mtime;
    out->ChangeTime = in.mtime;
    out->IndexNumber = in.id;
}

NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM* fs, FSP_FSCTL_VOLUME_INFO* vi) {
    FsHost* host = hostOf(fs);
    uint64_t total = 0, free = 0;
    if (host->vfs().volumeInfo(total, free) != Status::Ok) {
        // Explorer refuses to show a drive whose size query fails; report a
        // placeholder instead of an error when the quota is unavailable.
        total = 1ull << 40;
        free = 1ull << 40;
    }
    vi->TotalSize = total;
    vi->FreeSize = free;
    const std::wstring& label = host->options().volumeLabel;
    size_t n = std::min<size_t>(label.size(), 32);
    memcpy(vi->VolumeLabel, label.data(), n * sizeof(WCHAR));
    vi->VolumeLabelLength = static_cast<UINT16>(n * sizeof(WCHAR));
    return STATUS_SUCCESS;
}

NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM* fs, PWSTR name, PUINT32 attrs,
                           PSECURITY_DESCRIPTOR sd, SIZE_T* sdSize) {
    FsHost* host = hostOf(fs);
    FileInfo fi;
    Status s = host->vfs().getInfo(toCorePath(name), fi);
    if (s != Status::Ok) return toNt(s);
    if (attrs) {
        FSP_FSCTL_FILE_INFO tmp;
        fill(host, fi, &tmp);
        *attrs = tmp.FileAttributes;
    }
    if (sdSize) {
        SIZE_T need = host->securityDescriptorSize();
        if (*sdSize < need) {
            *sdSize = need;
            return STATUS_BUFFER_OVERFLOW;
        }
        *sdSize = need;
        if (sd) memcpy(sd, host->securityDescriptor(), need);
    }
    return STATUS_SUCCESS;
}

// The process behind a Create / Open and what it may do with the data.
Opener openerOf(UINT32 grantedAccess) {
    Opener who;
    who.pid = FspFileSystemOperationProcessId();
    who.readsData = (grantedAccess & FILE_READ_DATA) != 0;
    who.writesData = (grantedAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    return who;
}

NTSTATUS Create(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32 createOptions, UINT32 grantedAccess,
                UINT32 fileAttributes, PSECURITY_DESCRIPTOR, UINT64 allocationSize, PVOID* pctx,
                FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    bool dir = (createOptions & FILE_DIRECTORY_FILE) != 0;
    OpenFile* h = nullptr;
    FileInfo fi;
    Status s = host->vfs().create(toCorePath(name), dir, h, fi, newAttrs(fileAttributes, dir),
                                  dir ? 0 : allocationSize, openerOf(grantedAccess));
    if (s != Status::Ok) return toNt(s);
    auto* ctx = new Ctx;
    ctx->h = h;
    ctx->isDir = dir;
    *pctx = ctx;
    fill(host, fi, info);
    setNormalizedName(host, h, info);
    return STATUS_SUCCESS;
}

NTSTATUS Open(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32, UINT32 grantedAccess, PVOID* pctx,
              FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    OpenFile* h = nullptr;
    FileInfo fi;
    Status s = host->vfs().open(toCorePath(name), h, fi, openerOf(grantedAccess));
    if (s != Status::Ok) return toNt(s);
    auto* ctx = new Ctx;
    ctx->h = h;
    ctx->isDir = fi.isDir;
    ctx->isRoot = name && name[0] == L'\\' && name[1] == L'\0';
    *pctx = ctx;
    fill(host, fi, info);
    setNormalizedName(host, h, info);
    return STATUS_SUCCESS;
}

NTSTATUS Overwrite(FSP_FILE_SYSTEM* fs, PVOID c, UINT32 fileAttributes,
                   BOOLEAN replaceFileAttributes, UINT64 allocationSize,
                   FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    FileInfo fi;
    Status s = host->vfs().overwrite(static_cast<Ctx*>(c)->h, fi, newAttrs(fileAttributes, false),
                                     replaceFileAttributes != 0, allocationSize);
    if (s != Status::Ok) return toNt(s);
    fill(host, fi, info);
    return STATUS_SUCCESS;
}

VOID Cleanup(FSP_FILE_SYSTEM* fs, PVOID c, PWSTR, ULONG flags) {
    // Cleanup cannot fail. Deletion errors are surfaced through Vfs events.
    Vfs& vfs = hostOf(fs)->vfs();
    auto* ctx = static_cast<Ctx*>(c);
    if ((flags & FspCleanupSetAllocationSize) && !ctx->isDir) {
        FileInfo fi;
        vfs.info(ctx->h, fi);
        vfs.setAllocation(ctx->h, fi.size, fi);  // drop unused preallocation
    }
    vfs.cleanup(ctx->h, (flags & FspCleanupDelete) != 0);
}

VOID Close(FSP_FILE_SYSTEM* fs, PVOID c) {
    auto* ctx = static_cast<Ctx*>(c);
    hostOf(fs)->vfs().close(ctx->h);
    delete ctx;
}

NTSTATUS Read(FSP_FILE_SYSTEM* fs, PVOID c, PVOID buffer, UINT64 offset, ULONG length,
              PULONG transferred) {
    size_t n = 0;
    Status s = hostOf(fs)->vfs().read(static_cast<Ctx*>(c)->h, offset, length,
                                      static_cast<char*>(buffer), n);
    *transferred = static_cast<ULONG>(n);
    return toNt(s);
}

NTSTATUS Write(FSP_FILE_SYSTEM* fs, PVOID c, PVOID buffer, UINT64 offset, ULONG length,
               BOOLEAN toEof, BOOLEAN constrained, PULONG transferred,
               FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    size_t n = 0;
    FileInfo fi;
    Status s = host->vfs().write(static_cast<Ctx*>(c)->h, offset, length,
                                 static_cast<const char*>(buffer), toEof != 0, constrained != 0,
                                 n, fi);
    *transferred = static_cast<ULONG>(n);
    if (s != Status::Ok) return toNt(s);
    fill(host, fi, info);
    return STATUS_SUCCESS;
}

NTSTATUS Flush(FSP_FILE_SYSTEM* fs, PVOID c, FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    if (!c) return STATUS_SUCCESS;  // volume flush
    auto* ctx = static_cast<Ctx*>(c);
    Status s = host->vfs().flush(ctx->h);
    if (s != Status::Ok) return toNt(s);
    FileInfo fi;
    host->vfs().info(ctx->h, fi);
    fill(host, fi, info);
    return STATUS_SUCCESS;
}

NTSTATUS GetFileInfo(FSP_FILE_SYSTEM* fs, PVOID c, FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    FileInfo fi;
    host->vfs().info(static_cast<Ctx*>(c)->h, fi);
    fill(host, fi, info);
    return STATUS_SUCCESS;
}

NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM* fs, PVOID c, UINT32 fileAttributes, UINT64 creationTime,
                      UINT64, UINT64 lastWriteTime, UINT64, FSP_FSCTL_FILE_INFO* info) {
    // Attributes and times cannot be stored remotely; they are kept for the
    // mount session, which keeps copy tools and Office working.
    FsHost* host = hostOf(fs);
    auto* ctx = static_cast<Ctx*>(c);
    FileInfo fi;
    if (fileAttributes != INVALID_FILE_ATTRIBUTES) {
        Status s = host->vfs().setAttributes(ctx->h, fileAttributes & kSettableAttrs, fi);
        if (s != Status::Ok) return toNt(s);
    }
    host->vfs().setTimes(ctx->h, creationTime, lastWriteTime, fi);
    fill(host, fi, info);
    return STATUS_SUCCESS;
}

NTSTATUS SetFileSize(FSP_FILE_SYSTEM* fs, PVOID c, UINT64 newSize, BOOLEAN setAllocation,
                     FSP_FSCTL_FILE_INFO* info) {
    FsHost* host = hostOf(fs);
    auto* ctx = static_cast<Ctx*>(c);
    FileInfo fi;
    Status s = setAllocation ? host->vfs().setAllocation(ctx->h, newSize, fi)
                             : host->vfs().setSize(ctx->h, newSize, fi);
    if (s != Status::Ok) return toNt(s);
    fill(host, fi, info);
    return STATUS_SUCCESS;
}

NTSTATUS CanDelete(FSP_FILE_SYSTEM* fs, PVOID c, PWSTR) {
    return toNt(hostOf(fs)->vfs().canDelete(static_cast<Ctx*>(c)->h));
}

NTSTATUS Rename(FSP_FILE_SYSTEM* fs, PVOID c, PWSTR, PWSTR newName, BOOLEAN replace) {
    return toNt(hostOf(fs)->vfs().rename(static_cast<Ctx*>(c)->h, toCorePath(newName),
                                         replace != 0));
}

NTSTATUS GetSecurity(FSP_FILE_SYSTEM* fs, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T* sdSize) {
    FsHost* host = hostOf(fs);
    SIZE_T need = host->securityDescriptorSize();
    if (*sdSize < need) {
        *sdSize = need;
        return STATUS_BUFFER_OVERFLOW;
    }
    *sdSize = need;
    if (sd) memcpy(sd, host->securityDescriptor(), need);
    return STATUS_SUCCESS;
}

NTSTATUS SetSecurity(FSP_FILE_SYSTEM*, PVOID, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR) {
    return STATUS_SUCCESS;  // ACLs are not persisted
}

bool addDirInfo(FsHost* host, const std::wstring& name, const FileInfo& fi, PVOID buffer,
                ULONG length, PULONG transferred) {
    if (name.empty() || name.size() > 255) return true;  // not representable: skip
    union {
        UINT8 bytes[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + 256 * sizeof(WCHAR)];
        FSP_FSCTL_DIR_INFO d;
    } u;
    FSP_FSCTL_DIR_INFO* d = &u.d;
    memset(d->Padding, 0, sizeof d->Padding);
    d->Size = static_cast<UINT16>(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) +
                                  name.size() * sizeof(WCHAR));
    fill(host, fi, &d->FileInfo);
    memcpy(d->FileNameBuf, name.data(), name.size() * sizeof(WCHAR));
    return FspFileSystemAddDirInfo(d, buffer, length, transferred) != 0;
}

NTSTATUS ReadDirectory(FSP_FILE_SYSTEM* fs, PVOID c, PWSTR, PWSTR marker, PVOID buffer,
                       ULONG length, PULONG transferred) {
    FsHost* host = hostOf(fs);
    auto* ctx = static_cast<Ctx*>(c);
    std::lock_guard<std::mutex> g(ctx->dirMu);

    // A fresh enumeration takes a new snapshot; continuations reuse it so that
    // paging stays consistent while the directory changes.
    if (!marker || !ctx->snapshotValid) {
        Status s = host->vfs().readDir(ctx->h, ctx->snapshot);
        if (s != Status::Ok) return toNt(s);
        ctx->snapshotValid = true;
    }

    bool markerIsDot = marker && marker[0] == L'.' && marker[1] == L'\0';
    bool markerIsDotDot = marker && marker[0] == L'.' && marker[1] == L'.' && marker[2] == L'\0';
    if (!ctx->isRoot) {
        FileInfo self;
        host->vfs().info(ctx->h, self);
        if (!marker && !addDirInfo(host, L".", self, buffer, length, transferred))
            return STATUS_SUCCESS;
        if ((!marker || markerIsDot) && !addDirInfo(host, L"..", self, buffer, length, transferred))
            return STATUS_SUCCESS;
    }

    size_t start = 0;
    if (marker && !((markerIsDot || markerIsDotDot) && !ctx->isRoot)) {
        std::string m = baseName(toCorePath(marker));
        start = std::upper_bound(ctx->snapshot.begin(), ctx->snapshot.end(), m,
                                 [](const std::string& v, const DirEntry& e) { return v < e.name; }) -
                ctx->snapshot.begin();
    }
    for (size_t i = start; i < ctx->snapshot.size(); i++) {
        if (!addDirInfo(host, toWinName(ctx->snapshot[i].name), ctx->snapshot[i].info, buffer,
                        length, transferred))
            return STATUS_SUCCESS;  // buffer full; the caller comes back with a marker
    }
    FspFileSystemAddDirInfo(nullptr, buffer, length, transferred);  // end of directory
    return STATUS_SUCCESS;
}

FSP_FILE_SYSTEM_INTERFACE makeInterface() {
    FSP_FILE_SYSTEM_INTERFACE i{};
    i.GetVolumeInfo = GetVolumeInfo;
    i.GetSecurityByName = GetSecurityByName;
    i.Create = Create;
    i.Open = Open;
    i.Overwrite = Overwrite;
    i.Cleanup = Cleanup;
    i.Close = Close;
    i.Read = Read;
    i.Write = Write;
    i.Flush = Flush;
    i.GetFileInfo = GetFileInfo;
    i.SetBasicInfo = SetBasicInfo;
    i.SetFileSize = SetFileSize;
    i.CanDelete = CanDelete;
    i.Rename = Rename;
    i.GetSecurity = GetSecurity;
    i.SetSecurity = SetSecurity;
    i.ReadDirectory = ReadDirectory;
    return i;
}

const FSP_FILE_SYSTEM_INTERFACE kInterface = makeInterface();

}  // namespace

namespace {
// SID string of the user running panfs ("" if it cannot be determined).
std::wstring currentUserSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return L"";
    std::vector<BYTE> buf(256);
    DWORD len = 0;
    std::wstring out;
    if (!GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &len) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        buf.resize(len);
        if (!GetTokenInformation(token, TokenUser, buf.data(), len, &len)) buf.clear();
    }
    LPWSTR str = nullptr;
    if (!buf.empty() && ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &str)) {
        out = str;
        LocalFree(str);
    }
    CloseHandle(token);
    return out;
}
}  // namespace

bool globalMountAllowed() {
    DWORD value = 0, size = sizeof value;
    // WinFsp keeps its settings in the 32-bit registry view.
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinFsp", L"MountUseMountmgrFromFSD",
                        RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6432KEY, nullptr, &value, &size) == ERROR_SUCCESS &&
           value != 0;
}

FsHost::FsHost(Vfs& vfs, FsHostOptions opt) : vfs_(vfs), opt_(std::move(opt)) {
    // Single-user mount: everyone who can reach the drive gets full access.
    // A global drive can be reached from every logon session on the machine,
    // other users' included: then only this user (in any of their sessions,
    // elevated or not) and the system get access.
    std::wstring sddl = L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)";
    if (opt_.global) {
        std::wstring me = currentUserSid();
        if (!me.empty()) sddl = L"O:" + me + L"G:" + me + L"D:P(A;;FA;;;SY)(A;;FA;;;" + me + L")";
    }
    PSECURITY_DESCRIPTOR sd = nullptr;
    ULONG size = 0;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd,
                                                             &size)) {
        sd_ = sd;
        sdSize_ = size;
    }
}

FsHost::~FsHost() {
    unmount();
    if (sd_) LocalFree(sd_);
}

bool FsHost::loadWinFsp() { return NT_SUCCESS(FspLoad(nullptr)); }

long FsHost::mount(std::string& error) {
    if (!sd_) {
        error = "cannot build security descriptor";
        return STATUS_UNSUCCESSFUL;
    }
    FSP_FSCTL_VOLUME_PARAMS vp{};
    vp.SectorSize = kAllocUnit;
    vp.SectorsPerAllocationUnit = 1;
    vp.MaxComponentLength = 255;
    vp.VolumeCreationTime = nowFileTime();
    vp.VolumeSerialNumber = static_cast<UINT32>(nowFileTime() / 10000000ull);
    vp.FileInfoTimeout = 1000;
    vp.CaseSensitiveSearch = 0;
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 0;
    vp.ReadOnlyVolume = opt_.readOnly ? 1 : 0;
    vp.PostCleanupWhenModifiedOnly = 1;
    // Purge the kernel cache when the last handle goes away: remote changes
    // become visible and Close (our upload trigger) is not delayed.
    vp.FlushAndPurgeOnCleanup = 1;
    vp.UmFileContextIsUserContext2 = 1;
    wcscpy_s(vp.FileSystemName, sizeof vp.FileSystemName / sizeof(WCHAR), L"PanFS");

    wchar_t disk[] = L"" FSP_FSCTL_DISK_DEVICE_NAME;
    wchar_t net[] = L"" FSP_FSCTL_NET_DEVICE_NAME;
    if (opt_.network) wcscpy_s(vp.Prefix, sizeof vp.Prefix / sizeof(WCHAR), kNetworkPrefix);
    NTSTATUS st = FspFileSystemCreate(opt_.network ? net : disk, &vp, &kInterface, &fs_);
    if (!NT_SUCCESS(st)) {
        fs_ = nullptr;
        error = "FspFileSystemCreate failed";
        return st;
    }
    fs_->UserContext = this;

    if (!opt_.debugLogPath.empty()) {
        HANDLE h = CreateFileW(opt_.debugLogPath.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FspDebugLogSetHandle(h);
            FspFileSystemSetDebugLog(fs_, static_cast<UINT32>(-1));
        }
    }

    std::wstring mp = opt_.mountPoint;
    global_ = false;
    globalError_.clear();
    bool isLetter = mp.empty() || (mp.size() == 2 && mp[1] == L':' && iswalpha(mp[0]));
    if (opt_.global && isLetter) {
        std::wstring letter = mp;
        if (letter.empty()) {  // the Mount Manager needs an explicit letter
            DWORD used = GetLogicalDrives();
            for (wchar_t d = L'Z'; d >= L'D' && letter.empty(); d--)
                if (!(used & (1u << (d - L'A')))) letter = std::wstring{d, L':'};
        }
        std::wstring global = L"\\\\.\\" + letter;
        st = letter.empty() ? STATUS_NO_SUCH_DEVICE : FspFileSystemSetMountPoint(fs_, global.data());
        if (NT_SUCCESS(st)) {
            global_ = true;
            mp = letter;
        } else {
            char code[16];
            std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(st));
            globalError_ = globalMountAllowed()
                               ? std::string("Mount Manager drive failed (") + code + ")"
                               : std::string("WinFsp setting MountUseMountmgrFromFSD is not set (") + code + ")";
        }
    }
    if (!global_) st = FspFileSystemSetMountPoint(fs_, mp.empty() ? nullptr : mp.data());
    if (!NT_SUCCESS(st)) {
        error = "cannot use mount point (already in use?)";
        FspFileSystemDelete(fs_);
        fs_ = nullptr;
        return st;
    }
    st = FspFileSystemStartDispatcher(fs_, opt_.threads);
    if (!NT_SUCCESS(st)) {
        error = "cannot start dispatcher";
        FspFileSystemDelete(fs_);
        fs_ = nullptr;
        return st;
    }
    PWSTR actual = FspFileSystemMountPoint(fs_);
    actualMount_ = actual ? actual : mp;
    if (actualMount_.rfind(L"\\\\.\\", 0) == 0) actualMount_ = actualMount_.substr(4);  // \\.\X: -> X:
    notifyStop_ = false;
    notifier_ = std::thread([this] { notifyLoop(); });
    vfs_.setChangeListener([this](const std::vector<DirChange>& changes) {
        std::lock_guard<std::mutex> g(notifyMu_);
        if (notifyQueue_.size() < 200000) notifyQueue_.insert(notifyQueue_.end(), changes.begin(), changes.end());
        notifyCv_.notify_one();
    });
    return STATUS_SUCCESS;
}

void FsHost::notifyLoop() {
    std::vector<char> buf(64 * 1024);
    std::unique_lock<std::mutex> lk(notifyMu_);
    for (;;) {
        notifyCv_.wait(lk, [&] { return notifyStop_ || !notifyQueue_.empty(); });
        if (notifyStop_) return;
        std::deque<DirChange> batch;
        batch.swap(notifyQueue_);
        lk.unlock();
        // Blocks renames while notifying; STATUS_CANT_WAIT: one is running, retry.
        NTSTATUS st;
        for (int i = 0; (st = FspFileSystemNotifyBegin(fs_, 1000)) == STATUS_CANT_WAIT && i < 50; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (NT_SUCCESS(st)) {
            ULONG used = 0;
            auto flush = [&] {
                if (used) FspFileSystemNotify(fs_, reinterpret_cast<FSP_FSCTL_NOTIFY_INFO*>(buf.data()), used);
                used = 0;
            };
            alignas(8) char one[sizeof(FSP_FSCTL_NOTIFY_INFO) + 1024 * sizeof(WCHAR)];
            for (auto& c : batch) {
                std::wstring name = toWinPath(c.path);
                if (name.size() > 1024) continue;
                auto* ni = reinterpret_cast<FSP_FSCTL_NOTIFY_INFO*>(one);
                ni->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_NOTIFY_INFO) + name.size() * sizeof(WCHAR));
                if (c.kind == DirChange::Modified) {
                    ni->Filter = FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
                    ni->Action = FILE_ACTION_MODIFIED;
                } else {
                    ni->Filter = c.isDir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME;
                    ni->Action = c.kind == DirChange::Added ? FILE_ACTION_ADDED : FILE_ACTION_REMOVED;
                }
                memcpy(ni->FileNameBuf, name.data(), name.size() * sizeof(WCHAR));
                if (!FspFileSystemAddNotifyInfo(ni, buf.data(), static_cast<ULONG>(buf.size()), &used)) {
                    flush();
                    FspFileSystemAddNotifyInfo(ni, buf.data(), static_cast<ULONG>(buf.size()), &used);
                }
            }
            flush();
            FspFileSystemNotifyEnd(fs_);
        }
        lk.lock();
    }
}

void FsHost::unmount() {
    if (!fs_) return;
    vfs_.setChangeListener(nullptr);
    {
        std::lock_guard<std::mutex> g(notifyMu_);
        notifyStop_ = true;
        notifyQueue_.clear();
    }
    notifyCv_.notify_all();
    if (notifier_.joinable()) notifier_.join();
    FspFileSystemStopDispatcher(fs_);
    FspFileSystemDelete(fs_);  // also removes the mount point
    fs_ = nullptr;
}

}  // namespace panfs
