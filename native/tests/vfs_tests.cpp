// Semantics tests for the VFS layer against the in-memory backend.
// Build (Linux):  g++ -std=c++20 -pthread -O1 -g src/core/*.cpp tests/vfs_tests.cpp -o vfs_tests
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/core/mem_backend.h"
#include "../src/core/vfs.h"
#include "fake_host.h"

using namespace panfs;

static int g_failed = 0;
static std::string g_current;
// When set, the Vfs talks to the MemBackend through HostBackend + FakeHost:
// JSON-RPC over threaded pipes and the cache-file handoff, as with J-AIDE.
static bool g_viaHost = false;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            g_failed++;                                                                  \
            std::cerr << "  FAIL [" << g_current << "] " << __FILE__ << ":" << __LINE__  \
                      << "  " #cond "\n";                                                \
        }                                                                                \
    } while (0)

#define CHECK_ST(expr, expected)                                                         \
    do {                                                                                 \
        Status _s = (expr);                                                              \
        if (_s != (expected)) {                                                          \
            g_failed++;                                                                  \
            std::cerr << "  FAIL [" << g_current << "] " << __FILE__ << ":" << __LINE__  \
                      << "  " #expr " = " << statusName(_s) << ", expected "             \
                      << statusName(expected) << "\n";                                   \
        }                                                                                \
    } while (0)

static const uint64_t MB = 1ull << 20;

static std::string pattern(size_t n, unsigned seed = 1) {
    std::string s(n, '\0');
    uint32_t x = seed * 2654435761u + 12345;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        s[i] = static_cast<char>(x >> 24);
    }
    return s;
}

struct Fixture {
    std::shared_ptr<MemBackend> be = std::make_shared<MemBackend>();
    std::unique_ptr<panfs::test::FakeHost> host;  // only when g_viaHost
    std::unique_ptr<Vfs> vfs;
    std::string dir;
    std::mutex evMu;
    std::vector<Event> events;

    int openIdleMs = 30000;
    int retryBaseMs = 20, retryMaxMs = 200;
    uint64_t cacheLimit = 4ull << 30;
    int cacheIdleMs = 0;          // tests that need expiry set it
    bool keepUploaded = true;     // most tests read back what they uploaded

    explicit Fixture(int uploadDelayMs = 30, const std::string& reuseDir = "",
                     std::shared_ptr<MemBackend> backend = nullptr, int openIdle = 30000) {
        if (backend) be = backend;
        openIdleMs = openIdle;
        static int seq = 0;
        dir = reuseDir.empty()
                  ? (std::filesystem::temp_directory_path() /
                     ("panfs-test-" + std::to_string(nowFileTime()) + "-" + std::to_string(seq++)))
                        .string()
                  : reuseDir;
        make(uploadDelayMs);
    }
    void make(int uploadDelayMs) {
        VfsOptions o;
        o.cacheDir = dir;
        o.uploadDelayMs = uploadDelayMs;
        o.retryBaseMs = retryBaseMs;
        o.retryMaxMs = retryMaxMs;
        o.cacheLimit = cacheLimit;
        o.cacheIdleMs = cacheIdleMs;
        o.keepUploaded = keepUploaded;
        // Tests refresh explicitly. As long as possible, so that "stale" markers
        // cannot pass for fresh on a machine that booted recently.
        o.dirTtlMs = std::numeric_limits<int>::max();
        o.openIdleMs = openIdleMs;
        std::shared_ptr<IBackend> backend = be;
        if (g_viaHost) {
            host = std::make_unique<panfs::test::FakeHost>(be);
            backend = host->backend();
        }
        vfs = std::make_unique<Vfs>(backend, o, [this](const Event& e) {
            std::lock_guard<std::mutex> g(evMu);
            events.push_back(e);
        });
        CHECK_ST(vfs->start(), Status::Ok);
    }
    ~Fixture() {
        vfs.reset();
        host.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    bool sawEvent(const std::string& type) {
        std::lock_guard<std::mutex> g(evMu);
        for (auto& e : events)
            if (e.type == type) return true;
        return false;
    }
    std::string remote(const std::string& path) {
        std::string d;
        return be->get(path, d) ? d : std::string("<missing>");
    }
    // Convenience wrappers
    std::string readAll(const std::string& path) {
        OpenFile* h = nullptr;
        FileInfo fi;
        if (vfs->open(path, h, fi) != Status::Ok) return "<open failed>";
        std::string out(fi.size, '\0');
        size_t n = 0;
        Status s = fi.size ? vfs->read(h, 0, out.size(), out.data(), n) : Status::Ok;
        vfs->close(h);
        if (s != Status::Ok) return std::string("<read failed: ") + statusName(s) + ">";
        out.resize(n);
        return out;
    }
    Status writeNew(const std::string& path, const std::string& data) {
        OpenFile* h = nullptr;
        FileInfo fi;
        Status s = vfs->create(path, false, h, fi);
        if (s != Status::Ok) return s;
        size_t n = 0;
        if (!data.empty()) s = vfs->write(h, 0, data.size(), data.data(), false, false, n, fi);
        vfs->cleanup(h, false);
        vfs->close(h);
        return s;
    }
    Status del(const std::string& path) {
        OpenFile* h = nullptr;
        FileInfo fi;
        Status s = vfs->open(path, h, fi);
        if (s != Status::Ok) return s;
        s = vfs->canDelete(h);
        vfs->cleanup(h, s == Status::Ok);
        vfs->close(h);
        return s;
    }
    Status ren(const std::string& from, const std::string& to, bool replace) {
        OpenFile* h = nullptr;
        FileInfo fi;
        Status s = vfs->open(from, h, fi);
        if (s != Status::Ok) return s;
        s = vfs->rename(h, to, replace);
        vfs->cleanup(h, false);
        vfs->close(h);
        return s;
    }
    bool idle() { return vfs->waitIdle(10000); }
    // Journal records and temp files left in the cache (must be 0 when idle).
    int journalLeft() {
        int n = 0;
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(dir + "/journal", ec)) {
            std::cerr << "  [journal left] " << e.path().filename().string() << "\n";
            n++;
        }
        return n;
    }
};

static void testPartialRead() {
    Fixture f;
    std::string data = pattern(5 * MB + 123);
    f.be->put("/big.bin", data);

    OpenFile* h = nullptr;
    FileInfo fi;
    CHECK_ST(f.vfs->open("/big.bin", h, fi), Status::Ok);
    CHECK(fi.size == data.size() && !fi.isDir);

    char buf[4096];
    size_t n = 0;
    CHECK_ST(f.vfs->read(h, 3 * MB + 5, 100, buf, n), Status::Ok);
    CHECK(n == 100 && memcmp(buf, data.data() + 3 * MB + 5, 100) == 0);
    CHECK(f.be->readBytes.load() == MB);  // exactly one block, not the whole file

    uint64_t before = f.be->readBytes.load();
    CHECK_ST(f.vfs->read(h, 3 * MB + 500, 100, buf, n), Status::Ok);
    CHECK(f.be->readBytes.load() == before);  // served from the cache

    // Read spanning a block boundary.
    CHECK_ST(f.vfs->read(h, 2 * MB - 50, 100, buf, n), Status::Ok);
    CHECK(n == 100 && memcmp(buf, data.data() + 2 * MB - 50, 100) == 0);

    // Tail: short read at EOF, then EOF.
    CHECK_ST(f.vfs->read(h, data.size() - 10, 4096, buf, n), Status::Ok);
    CHECK(n == 10 && memcmp(buf, data.data() + data.size() - 10, 10) == 0);
    CHECK_ST(f.vfs->read(h, data.size(), 10, buf, n), Status::EndOfFile);
    CHECK_ST(f.vfs->read(h, data.size() + 999, 10, buf, n), Status::EndOfFile);
    f.vfs->close(h);

    CHECK(f.readAll("/big.bin") == data);
    CHECK(f.vfs->pendingUploads() == 0);  // reading never dirties
    CHECK(f.be->uploadCalls.load() == 0);
}

static void testCreateWriteUpload() {
    Fixture f;
    std::string data = pattern(2 * MB + 77, 2);
    CHECK_ST(f.writeNew("/new.bin", data), Status::Ok);
    FileInfo fi;
    CHECK_ST(f.vfs->getInfo("/new.bin", fi), Status::Ok);  // visible before upload
    CHECK(fi.size == data.size());
    CHECK(f.readAll("/new.bin") == data);
    CHECK(f.idle());
    CHECK(f.remote("/new.bin") == data);
    CHECK(f.sawEvent("uploadDone"));

    CHECK_ST(f.writeNew("/empty.txt", ""), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/empty.txt") == "");

    OpenFile* h = nullptr;
    CHECK_ST(f.vfs->create("/new.bin", false, h, fi), Status::Exists);
    CHECK_ST(f.vfs->create("/NEW.BIN", false, h, fi), Status::Exists);
    CHECK_ST(f.vfs->create("/nodir/x.txt", false, h, fi), Status::PathNotFound);
    CHECK_ST(f.vfs->create("/new.bin/x.txt", false, h, fi), Status::PathNotFound);
    CHECK_ST(f.vfs->open("/missing", h, fi), Status::NotFound);
    CHECK_ST(f.vfs->open("/nodir/missing", h, fi), Status::PathNotFound);
}

static void testPartialModify() {
    Fixture f;
    std::string data = pattern(3 * MB + 10, 3);
    f.be->put("/doc.bin", data);

    OpenFile* h = nullptr;
    FileInfo fi;
    CHECK_ST(f.vfs->open("/doc.bin", h, fi), Status::Ok);
    size_t n = 0;
    std::string patch = "HELLO-PATCH";
    CHECK_ST(f.vfs->write(h, MB + 100, patch.size(), patch.data(), false, false, n, fi), Status::Ok);
    CHECK(n == patch.size() && fi.size == data.size());
    // Only the touched block was downloaded so far.
    CHECK(f.be->readBytes.load() == MB);
    // Append.
    std::string tail = "TAIL";
    CHECK_ST(f.vfs->write(h, 0, tail.size(), tail.data(), true, false, n, fi), Status::Ok);
    CHECK(fi.size == data.size() + 4);
    // Constrained write must not extend.
    CHECK_ST(f.vfs->write(h, fi.size - 2, 10, "XXXXXXXXXX", false, true, n, fi), Status::Ok);
    CHECK(n == 2 && fi.size == data.size() + 4);
    CHECK_ST(f.vfs->write(h, fi.size + 5, 10, "XXXXXXXXXX", false, true, n, fi), Status::Ok);
    CHECK(n == 0);
    CHECK_ST(f.vfs->flush(h), Status::Ok);
    f.vfs->close(h);

    std::string expect = data;
    expect.replace(MB + 100, patch.size(), patch);
    expect += "TAXX";
    CHECK(f.readAll("/doc.bin") == expect);
    CHECK(f.idle());
    CHECK(f.remote("/doc.bin") == expect);  // untouched blocks were hydrated for the upload
}

static void testOverwriteAndResize() {
    Fixture f;
    std::string data = pattern(2 * MB, 4);
    f.be->put("/a.bin", data);

    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->open("/a.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->overwrite(h, fi), Status::Ok);
    CHECK(fi.size == 0);
    CHECK_ST(f.vfs->write(h, 0, 3, "new", false, false, n, fi), Status::Ok);
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.remote("/a.bin") == "new");
    CHECK(f.be->readBytes.load() == 0);  // overwrite never downloads the old content

    // Shrink into the middle of an unfetched block, then extend: the tail must be zeros.
    f.be->put("/b.bin", data);
    f.vfs->invalidateAll();
    CHECK_ST(f.vfs->open("/b.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->setSize(h, MB + 10, fi), Status::Ok);
    CHECK_ST(f.vfs->setSize(h, MB + 20, fi), Status::Ok);
    CHECK(fi.size == MB + 20);
    CHECK_ST(f.vfs->setSize(h, MB + 20, fi), Status::Ok);
    f.vfs->close(h);
    std::string expect = data.substr(0, MB + 10) + std::string(10, '\0');
    CHECK(f.readAll("/b.bin") == expect);
    CHECK(f.idle());
    CHECK(f.remote("/b.bin") == expect);

    // Sparse extension by writing far beyond EOF.
    CHECK_ST(f.writeNew("/c.bin", "abc"), Status::Ok);
    CHECK_ST(f.vfs->open("/c.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 2 * MB + 5, 2, "zz", false, false, n, fi), Status::Ok);
    f.vfs->close(h);
    CHECK(f.idle());
    std::string c = "abc" + std::string(2 * MB + 2, '\0') + "zz";
    CHECK(f.remote("/c.bin") == c);

    // Opening and closing without changes must not upload.
    int uploads = f.be->uploadCalls.load();
    CHECK(f.readAll("/c.bin") == c);
    CHECK_ST(f.vfs->open("/c.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->setTimes(h, 0, 12345, fi), Status::Ok);
    CHECK(fi.mtime == 12345);
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.be->uploadCalls.load() == uploads);
}

static void testDelete() {
    Fixture f;
    f.be->put("/x.txt", "x");
    f.be->putDir("/d");
    f.be->put("/d/inner.txt", "i");
    f.be->putDir("/e");

    CHECK_ST(f.del("/x.txt"), Status::Ok);
    CHECK(!f.be->exists("/x.txt"));
    FileInfo fi;
    CHECK_ST(f.vfs->getInfo("/x.txt", fi), Status::NotFound);

    CHECK_ST(f.del("/d"), Status::NotEmpty);
    CHECK(f.be->exists("/d/inner.txt"));
    {
        // FILE_DELETE_ON_CLOSE: cleanup(delete) arrives without canDelete.
        OpenFile* h = nullptr;
        FileInfo fi;
        CHECK_ST(f.vfs->open("/d", h, fi), Status::Ok);
        f.vfs->cleanup(h, true);
        f.vfs->close(h);
        CHECK(f.be->exists("/d") && f.be->exists("/d/inner.txt"));
        CHECK_ST(f.vfs->getInfo("/d/inner.txt", fi), Status::Ok);
        // Same when the server cannot be asked: keep the folder.
        f.be->failNext("list", Status::Network);
        CHECK_ST(f.vfs->open("/e", h, fi), Status::Ok);
        f.vfs->cleanup(h, true);
        f.vfs->close(h);
        CHECK(f.be->exists("/e"));
    }
    CHECK_ST(f.del("/d/inner.txt"), Status::Ok);
    CHECK_ST(f.del("/d"), Status::Ok);
    CHECK(!f.be->exists("/d"));

    // The cache says /e is empty, but another client added a file meanwhile.
    CHECK_ST(f.vfs->getInfo("/e", fi), Status::Ok);
    f.be->put("/e/late.txt", "l");
    CHECK_ST(f.del("/e"), Status::NotEmpty);
    CHECK(f.be->exists("/e/late.txt"));

    // A file that was never uploaded disappears without any remote call.
    Fixture g(100000);
    CHECK_ST(g.writeNew("/tmp.txt", "t"), Status::Ok);
    CHECK(g.vfs->pendingUploads() == 1);
    CHECK_ST(g.del("/tmp.txt"), Status::Ok);
    CHECK(g.vfs->pendingUploads() == 0);
    CHECK(g.be->removeCalls.load() == 0 && g.be->uploadCalls.load() == 0);

    // Delete while still open elsewhere: reads on the other handle keep working from cache.
    f.be->put("/open.txt", "still here");
    f.vfs->invalidateAll();
    OpenFile* h = nullptr;
    CHECK_ST(f.vfs->open("/open.txt", h, fi), Status::Ok);
    char buf[16];
    size_t n = 0;
    CHECK_ST(f.vfs->read(h, 0, 10, buf, n), Status::Ok);
    CHECK_ST(f.del("/open.txt"), Status::Ok);
    CHECK_ST(f.vfs->read(h, 0, 10, buf, n), Status::Ok);
    CHECK(n == 10 && memcmp(buf, "still here", 10) == 0);
    f.vfs->close(h);
    CHECK_ST(f.vfs->getInfo("/open.txt", fi), Status::NotFound);

    // Remote delete failure: reported, and the entry comes back.
    f.be->put("/stuck.txt", "s");
    f.vfs->invalidateAll();
    f.be->failNext("remove", Status::Network);
    CHECK_ST(f.del("/stuck.txt"), Status::Ok);  // Cleanup cannot fail
    CHECK(f.sawEvent("deleteFailed"));
    CHECK_ST(f.vfs->getInfo("/stuck.txt", fi), Status::Ok);
}

static void testRename() {
    Fixture f;
    f.be->put("/a.txt", "AAA");
    f.be->put("/b.txt", "BBB");
    f.be->putDir("/dir");
    f.be->putDir("/dir/sub");
    f.be->put("/dir/sub/deep.txt", "deep");

    CHECK_ST(f.ren("/a.txt", "/b.txt", false), Status::Exists);
    CHECK(f.remote("/a.txt") == "AAA" && f.remote("/b.txt") == "BBB");
    CHECK_ST(f.ren("/a.txt", "/b.txt", true), Status::Ok);
    CHECK(!f.be->exists("/a.txt") && f.remote("/b.txt") == "AAA");
    CHECK(f.readAll("/b.txt") == "AAA");
    FileInfo fi;
    CHECK_ST(f.vfs->getInfo("/a.txt", fi), Status::NotFound);

    CHECK_ST(f.ren("/b.txt", "/dir/sub/moved.txt", false), Status::Ok);
    CHECK(f.remote("/dir/sub/moved.txt") == "AAA");
    CHECK_ST(f.ren("/b.txt", "/zzz.txt", false), Status::NotFound);
    CHECK_ST(f.ren("/dir/sub/moved.txt", "/nodir/x.txt", false), Status::PathNotFound);

    // Case-only rename.
    CHECK_ST(f.ren("/dir/sub/moved.txt", "/dir/sub/Moved.TXT", false), Status::Ok);
    std::vector<DirEntry> ents;
    OpenFile* h = nullptr;
    CHECK_ST(f.vfs->open("/dir/sub", h, fi), Status::Ok);
    CHECK_ST(f.vfs->readDir(h, ents), Status::Ok);
    f.vfs->close(h);
    CHECK(ents.size() == 2 && ents[0].name == "Moved.TXT" && ents[1].name == "deep.txt");

    // Directory: cannot replace / be replaced, cannot move into itself.
    CHECK_ST(f.ren("/dir/sub/deep.txt", "/dir", true), Status::AccessDenied);
    CHECK_ST(f.ren("/dir", "/dir/sub/deep.txt", true), Status::AccessDenied);
    CHECK_ST(f.ren("/dir", "/dir/sub/inside", false), Status::AccessDenied);

    // Directory rename carries cached children and a not-yet-uploaded file along.
    Fixture g(300);
    g.be->putDir("/p");
    g.be->put("/p/old.txt", "old");
    CHECK_ST(g.writeNew("/p/fresh.txt", "fresh"), Status::Ok);
    CHECK_ST(g.ren("/p", "/q", false), Status::Ok);
    CHECK(g.readAll("/q/old.txt") == "old");
    CHECK(g.readAll("/q/fresh.txt") == "fresh");
    CHECK(g.idle());
    CHECK(g.remote("/q/fresh.txt") == "fresh" && g.remote("/q/old.txt") == "old");
    CHECK(!g.be->exists("/p") && !g.be->exists("/p/fresh.txt"));

    // Remote failure is reported to the caller and nothing changes locally.
    f.be->failNext("move", Status::Network);
    CHECK_ST(f.ren("/dir/sub/deep.txt", "/top.txt", false), Status::Network);
    CHECK(f.readAll("/dir/sub/deep.txt") == "deep");
}

// The way Office and many editors save: write a temp file, then rename it over
// the original (optionally moving the original to a backup first).
static void testSafeSave() {
    Fixture f(100);
    f.be->put("/report.docx", "version-1");
    FileInfo fi;
    CHECK_ST(f.vfs->getInfo("/report.docx", fi), Status::Ok);

    CHECK_ST(f.writeNew("/~tmp123.tmp", "version-2"), Status::Ok);
    CHECK_ST(f.ren("/~tmp123.tmp", "/report.docx", true), Status::Ok);
    CHECK(f.readAll("/report.docx") == "version-2");
    CHECK(f.idle());
    CHECK(f.remote("/report.docx") == "version-2");
    CHECK(!f.be->exists("/~tmp123.tmp"));  // the temp name never reached the server
    CHECK(!f.sawEvent("conflict"));

    // Variant with a backup: original -> .bak, temp -> original, delete .bak.
    CHECK_ST(f.writeNew("/~tmp456.tmp", "version-3"), Status::Ok);
    CHECK_ST(f.ren("/report.docx", "/report.bak", false), Status::Ok);
    CHECK_ST(f.ren("/~tmp456.tmp", "/report.docx", false), Status::Ok);
    CHECK_ST(f.del("/report.bak"), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/report.docx") == "version-3");
    CHECK(!f.be->exists("/report.bak") && !f.be->exists("/~tmp456.tmp"));

    // Replace, then delete before the upload ran: the remote object must go too.
    Fixture g(100000);
    g.be->put("/keep.txt", "old");
    CHECK_ST(g.vfs->getInfo("/keep.txt", fi), Status::Ok);
    CHECK_ST(g.writeNew("/t.tmp", "newer"), Status::Ok);
    CHECK_ST(g.ren("/t.tmp", "/keep.txt", true), Status::Ok);
    CHECK_ST(g.del("/keep.txt"), Status::Ok);
    CHECK(!g.be->exists("/keep.txt"));
    g.vfs->invalidateAll();
    CHECK_ST(g.vfs->getInfo("/keep.txt", fi), Status::NotFound);
}

static void testConflict() {
    Fixture f(100);
    f.be->put("/shared.txt", "base");
    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->open("/shared.txt", h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 0, 4, "mine", false, false, n, fi), Status::Ok);
    f.be->put("/shared.txt", "theirs!");  // someone else saves first
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.sawEvent("conflict"));
    CHECK(f.remote("/shared.txt") == "theirs!");  // never silently overwritten
    int copies = 0;
    for (auto& p : f.be->paths())
        if (p.find("冲突副本") != std::string::npos) {
            copies++;
            CHECK(f.remote(p) == "mine");
            CHECK(p.size() > 4 && p.substr(p.size() - 4) == ".txt");
        }
    CHECK(copies == 1);
    CHECK(f.readAll("/shared.txt") == "theirs!");  // local view follows the remote original

    // A new local file whose name was taken remotely in the meantime.
    CHECK_ST(f.vfs->getInfo("/race.txt", fi), Status::NotFound);
    CHECK_ST(f.vfs->create("/race.txt", false, h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 0, 5, "local", false, false, n, fi), Status::Ok);
    f.be->put("/race.txt", "remote");
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.remote("/race.txt") == "remote");
}

static void testUploadRetry() {
    Fixture f;
    f.be->failNext("upload", Status::Network, 3);
    CHECK_ST(f.writeNew("/r.txt", "retry me"), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/r.txt") == "retry me");
    CHECK(f.sawEvent("uploadFailed"));
    CHECK(f.be->uploadCalls.load() == 4);

    // Permanent failures keep the data queued instead of dropping it.
    f.be->failNext("upload", Status::QuotaExceeded, -1);
    CHECK_ST(f.writeNew("/q.txt", "quota"), Status::Ok);
    CHECK(!f.vfs->waitIdle(300));
    CHECK(f.vfs->pendingUploads() == 1);
    CHECK(f.readAll("/q.txt") == "quota");
    f.be->clearFailures();
    CHECK(f.idle());
    CHECK(f.remote("/q.txt") == "quota");
}

// After an auth failure the host logs in again and calls refresh: the upload
// goes now instead of after its back-off.
static void testRetryNow() {
    Fixture f;
    f.vfs.reset();
    f.host.reset();
    f.retryBaseMs = f.retryMaxMs = 60000;
    f.make(30);
    f.be->failNext("upload", Status::AuthRequired, 1);
    CHECK_ST(f.writeNew("/later.txt", "after login"), Status::Ok);
    for (int i = 0; i < 300 && !f.sawEvent("uploadFailed"); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(f.sawEvent("uploadFailed"));
    CHECK(!f.vfs->waitIdle(300));  // backing off for a minute
    f.vfs->retryFailedUploads();
    CHECK(f.vfs->waitIdle(5000));
    CHECK(f.remote("/later.txt") == "after login");
    f.vfs->retryFailedUploads();  // nothing left to retry
    CHECK(f.vfs->pendingUploads() == 0);
}

// Local cache files of a given size (logical) in the cache directory.
static int cacheFilesOf(const std::string& dir, uint64_t size) {
    int n = 0;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(dir + "/data", ec))
        // Ask the file itself: on NTFS the size cached in the directory entry
        // lags behind while the file is open.
        if (e.path().extension() == ".bin" && std::filesystem::file_size(e.path(), ec) == size) n++;
    return n;
}

// Uploaded files count toward the cache limit like downloaded ones, and the
// least recently used file goes first.
static void testCacheLimit() {
    Fixture f;
    f.vfs.reset();
    f.host.reset();
    f.cacheLimit = 7 * MB;
    f.make(10);
    // Distinct sizes identify the cache files.
    const uint64_t A = 4 * MB + 1, B = 4 * MB + 2, C = 2 * MB + 3, D = 2 * MB + 4;
    CHECK_ST(f.writeNew("/a.bin", pattern(A, 1)), Status::Ok);
    CHECK(f.idle());
    CHECK(cacheFilesOf(f.dir, A) == 1);  // under the limit: kept
    CHECK_ST(f.writeNew("/b.bin", pattern(B, 2)), Status::Ok);
    CHECK(f.idle());
    CHECK(cacheFilesOf(f.dir, A) == 0);  // A + B > 7 MB: the older upload goes
    CHECK(cacheFilesOf(f.dir, B) == 1);

    // Least recently used goes first: reading B makes C the oldest.
    f.be->put("/c.bin", pattern(C, 3));
    f.be->put("/d.bin", pattern(D, 4));
    f.vfs->invalidateAll();
    CHECK(f.readAll("/c.bin") == pattern(C, 3));  // B + C fits
    CHECK(cacheFilesOf(f.dir, B) == 1 && cacheFilesOf(f.dir, C) == 1);
    CHECK(f.readAll("/b.bin") == pattern(B, 2));
    CHECK(f.readAll("/d.bin") == pattern(D, 4));  // B + C + D > 7 MB
    CHECK(cacheFilesOf(f.dir, C) == 0);
    CHECK(cacheFilesOf(f.dir, B) == 1 && cacheFilesOf(f.dir, D) == 1);
    CHECK(f.readAll("/a.bin") == pattern(A, 1));  // evicted data is fetched again
}

// Editing a little of a large file: only the parts with changes are fetched
// and sent; the host reuses the others from the remote version (server-side copy).
static void testPartialEditReuse() {
    if (!g_viaHost) return;
    Fixture f(10);
    const uint64_t size = 20 * MB + 123;  // host parts of 4 MiB: five full, one partial
    std::string expect = pattern(size, 5);
    f.be->put("/big.bin", expect);
    uint64_t fetched0 = f.be->readBytes.load();
    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->open("/big.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 9 * MB + 5, 7, "CHANGED", false, false, n, fi), Status::Ok);
    f.vfs->cleanup(h, false);
    f.vfs->close(h);
    CHECK(f.idle());
    expect.replace(9 * MB + 5, 7, "CHANGED");
    CHECK(f.remote("/big.bin") == expect);
    CHECK(f.be->readBytes.load() - fetched0 == 4 * MB);  // part [8, 12) MiB only
    CHECK(f.host->fileBytes.load() == 4 * MB);
    CHECK(f.host->reusedBytes.load() == size - 4 * MB);
    CHECK(f.readAll("/big.bin") == expect);  // never-fetched parts come from the new version

    // Appending: every old full part is reused.
    f.host->reusedBytes = 0;
    f.host->fileBytes = 0;
    CHECK_ST(f.vfs->open("/big.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 0, 5, "TAIL!", true, false, n, fi), Status::Ok);
    f.vfs->cleanup(h, false);
    f.vfs->close(h);
    CHECK(f.idle());
    expect += "TAIL!";
    CHECK(f.remote("/big.bin") == expect);
    CHECK(f.host->reusedBytes.load() == 20 * MB);
    CHECK(f.host->fileBytes.load() == 123 + 5);

    // A truncated-then-extended range is zeros, not old content: not reused.
    CHECK_ST(f.vfs->open("/big.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->setSize(h, 2 * MB, fi), Status::Ok);
    CHECK_ST(f.vfs->setSize(h, 10 * MB, fi), Status::Ok);
    f.vfs->cleanup(h, false);
    f.vfs->close(h);
    CHECK(f.idle());
    expect = expect.substr(0, 2 * MB) + std::string(8 * MB, '\0');
    CHECK(f.remote("/big.bin") == expect);
}

// The remote file changed before a partial edit was uploaded, and the parts
// left to the old version were never local: no conflict copy with holes.
static void testPartialEditConflict() {
    if (!g_viaHost) return;
    Fixture f(200);
    const uint64_t size = 12 * MB;
    f.be->put("/c.bin", pattern(size, 6));
    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->open("/c.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, MB + 1, 4, "MINE", false, false, n, fi), Status::Ok);
    f.vfs->cleanup(h, false);
    f.vfs->close(h);
    f.be->put("/c.bin", pattern(size, 7));  // someone else saves first
    for (int i = 0; i < 300 && !f.sawEvent("conflictKept"); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(f.sawEvent("conflictKept"));
    CHECK(f.remote("/c.bin") == pattern(size, 7));  // theirs is untouched
    for (auto& p : f.be->paths()) CHECK(p.find("冲突副本") == std::string::npos);
    CHECK(f.vfs->pendingUploads() == 1);  // ours is kept
}

// Issue #85: copying within the drive. A process that has a cloud file open
// for reading and writes a new file with exactly its bytes is copying it; the
// cloud copies the file server-side instead of panfs uploading it.
static void testCopyRecognition() {
    Fixture f(10);
    const uint64_t size = 3 * MB + 77;
    const std::string data = pattern(size, 8);
    f.be->put("/src.bin", data);
    f.be->put("/other.bin", pattern(size, 9));
    f.be->put("/busy1.bin", pattern(size, 11));
    f.be->put("/busy2.bin", pattern(size, 12));

    // Like CopyFileEx: open the source, create the target, set its size, then
    // write it chunk by chunk (not necessarily in order: overlapped I/O and the
    // lazy writer reorder). `mutate` may change a chunk before it is written.
    struct Copy {
        uint32_t readerPid = 42, writerPid = 42;
        bool reverse = false;
        uint64_t stopAt = UINT64_MAX;  // leave the rest unwritten
        std::function<void(uint64_t, std::string&)> mutate = nullptr;
    };
    auto copy = [&](const std::string& from, const std::string& to, const Copy& c) {
        OpenFile *src = nullptr, *dst = nullptr;
        FileInfo fi, di;
        CHECK_ST(f.vfs->open(from, src, fi, Opener{c.readerPid, true, false}), Status::Ok);
        CHECK_ST(f.vfs->create(to, false, dst, di, 0, 0, Opener{c.writerPid, true, true}), Status::Ok);
        CHECK_ST(f.vfs->setSize(dst, fi.size, di), Status::Ok);
        const uint64_t chunk = 768 * 1024;  // not block aligned
        std::vector<uint64_t> offs;
        for (uint64_t o = 0; o < fi.size && o < c.stopAt; o += chunk) offs.push_back(o);
        if (c.reverse) std::reverse(offs.begin(), offs.end());
        for (uint64_t o : offs) {
            std::string buf(std::min<uint64_t>(chunk, fi.size - o), '\0');
            size_t n = 0;
            CHECK_ST(f.vfs->read(src, o, buf.size(), buf.data(), n), Status::Ok);
            if (c.mutate) c.mutate(o, buf);
            CHECK_ST(f.vfs->write(dst, o, buf.size(), buf.data(), false, false, n, di), Status::Ok);
        }
        f.vfs->cleanup(dst, false);
        f.vfs->close(dst);
        f.vfs->cleanup(src, false);
        f.vfs->close(src);
        CHECK(f.idle());
    };
    auto uploads = [&] { return f.be->uploadCalls.load(); };
    auto copies = [&] { return f.be->copyCalls.load(); };

    // An exact copy, written out of order: copied by the cloud, nothing uploaded.
    int u0 = uploads(), c0 = copies();
    copy("/src.bin", "/copy1.bin", Copy{.reverse = true});
    CHECK(f.remote("/copy1.bin") == data);
    CHECK(copies() == c0 + 1 && uploads() == u0);
    CHECK(f.sawEvent("copied") && f.sawEvent("uploadDone"));
    CHECK(f.readAll("/copy1.bin") == data);

    // One byte differs: a normal upload of what was written.
    std::string changed = data;
    changed[size - 5] ^= 1;
    u0 = uploads(), c0 = copies();
    copy("/src.bin", "/copy2.bin", Copy{.mutate = [&](uint64_t o, std::string& b) {
                                            if (size - 5 >= o && size - 5 < o + b.size()) b[size - 5 - o] ^= 1;
                                        }});
    CHECK(f.remote("/copy2.bin") == changed);
    CHECK(copies() == c0 && uploads() == u0 + 1);

    // Another process wrote it (it merely had the same bytes at hand): uploaded.
    u0 = uploads(), c0 = copies();
    copy("/src.bin", "/copy3.bin", Copy{.readerPid = 7, .writerPid = 8});
    CHECK(f.remote("/copy3.bin") == data);
    CHECK(copies() == c0 && uploads() == u0 + 1);

    // Only part written, the rest left as zeros by the size set up front: uploaded.
    u0 = uploads(), c0 = copies();
    copy("/src.bin", "/copy4.bin", Copy{.stopAt = 2 * MB});
    std::string partial = data.substr(0, 2 * MB + 256 * 1024) + std::string(size - 2 * MB - 256 * 1024, '\0');
    CHECK(f.remote("/copy4.bin") == partial);
    CHECK(copies() == c0 && uploads() == u0 + 1);

    // The source changed in the cloud since it was read: the copy is refused
    // and the bytes that were written are uploaded instead.
    u0 = uploads(), c0 = copies();
    copy("/src.bin", "/copy5.bin", Copy{.mutate = [&](uint64_t o, std::string& b) {
                                            if (o + b.size() == size) f.be->put("/src.bin", pattern(size, 10));
                                        }});
    CHECK(f.remote("/copy5.bin") == data);
    CHECK(copies() == c0 + 1 && uploads() == u0 + 1);

    // A file opened for writing is never a source (it may be changing).
    u0 = uploads(), c0 = copies();
    {
        OpenFile *src = nullptr, *dst = nullptr;
        FileInfo fi, di;
        size_t n = 0;
        std::string other = pattern(size, 9);
        CHECK_ST(f.vfs->open("/other.bin", src, fi, Opener{42, true, true}), Status::Ok);
        CHECK_ST(f.vfs->read(src, 0, size, other.data(), n), Status::Ok);
        CHECK_ST(f.vfs->create("/copy6.bin", false, dst, di, 0, 0, Opener{42, true, true}), Status::Ok);
        CHECK_ST(f.vfs->write(dst, 0, size, other.data(), false, false, n, di), Status::Ok);
        f.vfs->cleanup(dst, false);
        f.vfs->close(dst);
        f.vfs->cleanup(src, false);
        f.vfs->close(src);
        CHECK(f.idle());
        CHECK(f.remote("/copy6.bin") == pattern(size, 9));
    }
    CHECK(copies() == c0 && uploads() == u0 + 1);

    // The cloud copied it but the answer was lost: retried as a copy later
    // (finding it done), never uploaded into a conflict.
    u0 = uploads(), c0 = copies();
    f.be->copyDropReplies = 1;
    copy("/other.bin", "/copy7.bin", Copy{});  // (/src.bin changed in the cloud above)
    CHECK(f.remote("/copy7.bin") == pattern(size, 9));
    CHECK(copies() == c0 + 2 && uploads() == u0 && f.be->copyDropReplies == 0);

    // The copier reads the next part of the source while writing the last one
    // (CopyFileEx does), so the source is busy downloading when that write
    // comes: the range is compared before the upload instead, and a difference
    // there still means an upload.
    for (bool alter : {false, true}) {
        const std::string from = alter ? "/busy2.bin" : "/busy1.bin";
        std::string expect = pattern(size, alter ? 12 : 11);
        if (alter) expect[10] ^= 1;
        u0 = uploads(), c0 = copies();
        OpenFile *src = nullptr, *dst = nullptr;
        FileInfo fi, di;
        size_t n = 0;
        CHECK_ST(f.vfs->open(from, src, fi, Opener{42, true, false}), Status::Ok);
        CHECK_ST(f.vfs->create(from + ".copy", false, dst, di, 0, 0, Opener{42, true, true}), Status::Ok);
        std::string first(MB, '\0'), rest(size - MB, '\0');
        CHECK_ST(f.vfs->read(src, 0, MB, first.data(), n), Status::Ok);
        if (alter) first[10] ^= 1;
        f.be->readDelayMs = 300;
        std::thread reader([&] {
            size_t m = 0;
            CHECK_ST(f.vfs->read(src, MB, rest.size(), rest.data(), m), Status::Ok);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(60));  // the download holds the source
        CHECK_ST(f.vfs->write(dst, 0, MB, first.data(), false, false, n, di), Status::Ok);
        reader.join();
        f.be->readDelayMs = 0;
        CHECK_ST(f.vfs->write(dst, MB, rest.size(), rest.data(), false, false, n, di), Status::Ok);
        f.vfs->cleanup(dst, false);
        f.vfs->close(dst);
        f.vfs->cleanup(src, false);
        f.vfs->close(src);
        CHECK(f.idle());
        CHECK(f.remote(from + ".copy") == expect);
        if (alter) CHECK(copies() == c0 && uploads() == u0 + 1);
        else CHECK(copies() == c0 + 1 && uploads() == u0);
    }
    for (auto& p : f.be->paths()) CHECK(p.find("冲突副本") == std::string::npos);
    CHECK(f.journalLeft() == 0);
}

// Issue #83: a large directory shows its first page at once; the other pages
// are fetched in the background and reported as changes, so that Explorer
// adds them to the open window. Names not loaded yet are never "not found".
static void testProgressiveListing() {
    Fixture f;
    const int N = 420;  // 9 pages of 50
    f.be->listPageSize = 50;
    auto name = [](int i) {
        char b[32];
        std::snprintf(b, sizeof b, "f%03d.txt", i);
        return std::string(b);
    };
    auto makeBig = [&](const std::string& dir) {
        f.be->putDir(dir);
        for (int i = 0; i < N; i++) f.be->put(dir + "/" + name(i), "x");
    };
    std::mutex cm;
    std::vector<DirChange> changes;
    f.vfs->setChangeListener([&](const std::vector<DirChange>& v) {
        std::lock_guard<std::mutex> g(cm);
        changes.insert(changes.end(), v.begin(), v.end());
    });
    auto changed = [&](DirChange::Kind kind, const std::string& prefix) {
        std::lock_guard<std::mutex> g(cm);
        return std::count_if(changes.begin(), changes.end(), [&](const DirChange& c) {
            return c.kind == kind && c.path.rfind(prefix, 0) == 0;
        });
    };
    auto list = [&](const std::string& dir) {
        OpenFile* d = nullptr;
        FileInfo fi;
        std::vector<DirEntry> ents;
        if (f.vfs->open(dir, d, fi) != Status::Ok) return ents;
        CHECK_ST(f.vfs->readDir(d, ents), Status::Ok);
        f.vfs->close(d);
        return ents;
    };
    FileInfo fi;
    OpenFile* h = nullptr;

    // First page now, then the rest; every later entry is reported once.
    makeBig("/big");
    f.be->listDelayMs = 150;
    CHECK(list("/big").size() == 50);
    CHECK_ST(f.vfs->getInfo("/big/" + name(N - 1), fi), Status::Ok);  // waits for its page
    CHECK_ST(f.vfs->getInfo("/big/nothing.txt", fi), Status::NotFound);  // after all pages
    CHECK(list("/big").size() == static_cast<size_t>(N));
    CHECK(changed(DirChange::Added, "/big/") == N - 50);
    CHECK(changed(DirChange::Removed, "/big/") == 0);

    // Creating a name that is on a page still coming: it exists.
    makeBig("/big2");
    f.vfs->invalidateAll();
    CHECK(list("/big2").size() == 50);
    CHECK_ST(f.vfs->create("/big2/" + name(N - 2), false, h, fi), Status::Exists);
    CHECK_ST(f.writeNew("/big2/new.txt", "mine"), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/big2/new.txt") == "mine");
    CHECK(list("/big2").size() == static_cast<size_t>(N + 1));

    // A refresh shows the old listing plus page 1 at once; what changed in the
    // cloud is reported as the pages come. A page answered before a local
    // delete must not bring the file back, and as the delete shifts the
    // pages, removals wait for a listing without changes in between.
    f.be->listDelayMs = 0;
    f.be->listReplyDelayMs = 200;
    f.be->put("/big/zzz-new.txt", "y");
    f.be->erase("/big/" + name(5));
    f.be->put("/big/" + name(7), "changed");
    {
        std::lock_guard<std::mutex> g(cm);
        changes.clear();
    }
    auto settle = [&](auto done) {
        for (int i = 0; i < 300 && !done(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));  // every page is in
    };
    f.vfs->invalidateAll();
    CHECK(list("/big").size() == static_cast<size_t>(N));  // old listing, page 1 merged
    CHECK_ST(f.del("/big/" + name(80)), Status::Ok);      // page 2 is on its way
    settle([&] { return changed(DirChange::Added, "/big/") > 0; });
    CHECK_ST(f.vfs->getInfo("/big/" + name(80), fi), Status::NotFound);
    CHECK(!f.be->exists("/big/" + name(80)));
    CHECK(changed(DirChange::Added, "/big/") == 1);
    CHECK(changed(DirChange::Modified, "/big/") == 1);
    CHECK(changed(DirChange::Removed, "/big/") == 0);       // not yet: the pages shifted
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(list("/big").size() >= static_cast<size_t>(N - 1));  // listed again
    settle([&] { return changed(DirChange::Removed, "/big/") > 0; });
    CHECK(changed(DirChange::Removed, "/big/") == 1);       // name(5), once
    CHECK(changed(DirChange::Added, "/big/") == 1 && changed(DirChange::Modified, "/big/") == 1);
    CHECK(list("/big").size() == static_cast<size_t>(N - 1));
    CHECK_ST(f.vfs->getInfo("/big/" + name(5), fi), Status::NotFound);
    f.be->listReplyDelayMs = 0;

    // A page that fails: what is loaded stays, a name that may be on the
    // missing pages is an error (not "not found"), and the next listing recovers.
    makeBig("/big3");
    f.vfs->invalidateAll();
    f.be->listDelayMs = 200;
    CHECK(list("/big3").size() == 50);
    f.be->failNext("list", Status::Network, -1);
    CHECK_ST(f.vfs->getInfo("/big3/" + name(N - 1), fi), Status::Network);
    CHECK_ST(f.vfs->create("/big3/" + name(N - 1), false, h, fi), Status::Network);
    f.be->clearFailures();
    f.be->listDelayMs = 0;
    f.vfs->invalidateAll();
    CHECK_ST(f.vfs->getInfo("/big3/" + name(N - 1), fi), Status::Ok);
    CHECK(list("/big3").size() == static_cast<size_t>(N));

    // Many openers at once share one listing.
    makeBig("/big5");
    f.vfs->invalidateAll();
    CHECK(list("/").size() == 4);  // root listed again first
    f.be->listDelayMs = 100;
    int calls0 = f.be->listCallsFor("/big5");
    {
        std::vector<std::thread> ts;
        std::atomic<int> short_{0};
        for (int i = 0; i < 8; i++)
            ts.emplace_back([&] {
                if (list("/big5").size() < 50) short_++;
            });
        for (auto& t : ts) t.join();
        CHECK(short_ == 0);
    }
    CHECK_ST(f.vfs->getInfo("/big5/" + name(N - 1), fi), Status::Ok);
    CHECK(f.be->listCallsFor("/big5") - calls0 == (N + 49) / 50);  // each page once
    f.be->listDelayMs = 0;

    // Unmounting while pages are on their way.
    makeBig("/big4");
    f.vfs->invalidateAll();
    f.be->listDelayMs = 300;
    CHECK(list("/big4").size() == 50);
    f.vfs->stop();
    f.vfs->setChangeListener(nullptr);
}

// Issue #84: a file copied into the drive goes up while it is written. The
// writer is held to upload speed, and closing it returns once the cloud has
// the file; cancelling (deleting the half-written target) drops the upload.
static void testStreamingUpload() {
    auto be = std::make_shared<MemBackend>();
    be->streamPartBytes = MB;
    Fixture f(30, "", be);
    const Opener copier{77, false, true};
    // Like a copier: create, set the final size, write in chunks, close.
    struct Out {
        uint64_t presize = 0;
        size_t chunk = 256 * 1024;
        size_t stopAt = SIZE_MAX;
        std::function<void(OpenFile*, size_t)> after = nullptr;  // after each chunk
        bool cancel = false;
    };
    auto writeOut = [&](const std::string& path, const std::string& data, const Out& o) {
        OpenFile* h = nullptr;
        FileInfo fi;
        CHECK_ST(f.vfs->create(path, false, h, fi, 0, 0, copier), Status::Ok);
        if (o.presize) CHECK_ST(f.vfs->setSize(h, o.presize, fi), Status::Ok);
        size_t n = 0;
        for (size_t off = 0; off < data.size() && off < o.stopAt; off += o.chunk) {
            size_t len = std::min(o.chunk, data.size() - off);
            CHECK_ST(f.vfs->write(h, off, len, data.data() + off, false, false, n, fi), Status::Ok);
            if (o.after) o.after(h, off + len);
        }
        if (o.cancel) CHECK_ST(f.vfs->canDelete(h), Status::Ok);
        f.vfs->cleanup(h, o.cancel);
        f.vfs->close(h);
    };
    auto drained = [&] {
        for (int i = 0; i < 300 && be->openStreams() > 0; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return be->openStreams() == 0;
    };

    // Streams while written, held back to the upload, done when closed.
    const std::string data = pattern(10 * MB + 123, 21);
    be->streamPartDelayMs = 40;
    int partsBeforeClose = 0;
    writeOut("/copy.bin", data, Out{.presize = data.size(), .after = [&](OpenFile*, size_t done) {
                                        if (done + 256 * 1024 >= data.size()) partsBeforeClose = be->streamParts;
                                    }});
    CHECK(partsBeforeClose >= 4);  // went up during the copy
    CHECK(be->maxStreamPartsActive.load() <= 5);  // at most 4 queued plus the one just added
    CHECK(f.remote("/copy.bin") == data);  // right after close, without waiting
    CHECK(f.vfs->pendingUploads() == 0);
    CHECK(be->streamOpens == 1 && be->streamFinishes == 1 && be->streamAborts == 0);
    CHECK(f.sawEvent("streamed") && f.sawEvent("uploadDone"));
    CHECK(f.readAll("/copy.bin") == data);
    be->streamPartDelayMs = 0;

    // Cancelled half way: the target is deleted, the upload dropped.
    writeOut("/cancel.bin", pattern(8 * MB, 22), Out{.presize = 8 * MB, .stopAt = 5 * MB, .cancel = true});
    CHECK(drained());
    CHECK(be->streamAborts == 1 && be->streamFinishes == 1);
    CHECK(f.remote("/cancel.bin") == "<missing>");
    CHECK(f.idle());
    CHECK(f.remote("/cancel.bin") == "<missing>");

    // Written again over what went up: uploaded whole after close.
    std::string again = pattern(4 * MB, 23);
    writeOut("/again.bin", again, Out{.after = [&](OpenFile* h, size_t done) {
                                          if (done != 3 * MB) return;
                                          size_t n = 0;
                                          FileInfo fi;
                                          again.replace(10, 5, "AGAIN");
                                          f.vfs->write(h, 10, 5, "AGAIN", false, false, n, fi);
                                      }});
    CHECK(f.idle());
    CHECK(f.remote("/again.bin") == again);
    CHECK(be->streamFinishes == 1 && drained());

    // Small, or a safe save's temporary file: not streamed. Holes (a part
    // never written): uploaded whole.
    int opens = be->streamOpens;
    writeOut("/small.bin", pattern(MB / 2, 24), Out{});
    writeOut("/~WRL0001.tmp", pattern(3 * MB, 30), Out{});
    writeOut("/report.docx.TMP", pattern(3 * MB, 31), Out{});
    CHECK(be->streamOpens == opens);
    std::string holes = pattern(6 * MB, 25);
    {
        OpenFile* h = nullptr;
        FileInfo fi;
        size_t n = 0;
        CHECK_ST(f.vfs->create("/holes.bin", false, h, fi, 0, 0, copier), Status::Ok);
        CHECK_ST(f.vfs->setSize(h, 6 * MB, fi), Status::Ok);
        CHECK_ST(f.vfs->write(h, 0, 2 * MB, holes.data(), false, false, n, fi), Status::Ok);
        CHECK_ST(f.vfs->write(h, 4 * MB, 2 * MB, holes.data() + 4 * MB, false, false, n, fi), Status::Ok);
        f.vfs->cleanup(h, false);
        f.vfs->close(h);
        std::fill(holes.begin() + 2 * MB, holes.begin() + 4 * MB, '\0');
    }
    CHECK(f.idle());
    CHECK(f.remote("/small.bin") == pattern(MB / 2, 24));
    CHECK(f.remote("/holes.bin") == holes);
    CHECK(be->streamFinishes == 1 && drained());

    // Renamed before it was closed (save to a temporary name, then rename):
    // nothing under the temporary name, the file under the final one.
    {
        std::string d = pattern(3 * MB, 26);
        OpenFile* h = nullptr;
        FileInfo fi;
        size_t n = 0;
        CHECK_ST(f.vfs->create("/save.tmp", false, h, fi, 0, 0, copier), Status::Ok);
        CHECK_ST(f.vfs->write(h, 0, d.size(), d.data(), false, false, n, fi), Status::Ok);
        CHECK_ST(f.vfs->rename(h, "/saved.bin", false), Status::Ok);
        f.vfs->cleanup(h, false);
        f.vfs->close(h);
        CHECK(f.idle());
        CHECK(f.remote("/saved.bin") == d && f.remote("/save.tmp") == "<missing>");
        CHECK(be->streamFinishes == 1 && drained());
    }

    // The host cannot stream, or a part fails: uploaded whole after close.
    be->failNext("streamOpen", Status::Unknown);
    writeOut("/noopen.bin", pattern(3 * MB, 27), Out{});
    be->failNext("streamPart", Status::Network);
    writeOut("/nopart.bin", pattern(3 * MB, 28), Out{});
    CHECK(f.idle());
    CHECK(f.remote("/noopen.bin") == pattern(3 * MB, 27));
    CHECK(f.remote("/nopart.bin") == pattern(3 * MB, 28));
    CHECK(be->streamFinishes == 1 && drained());

    // Someone else created the name meanwhile: theirs stays, ours is kept as a conflict copy.
    writeOut("/taken.bin", pattern(3 * MB, 29), Out{.after = [&](OpenFile*, size_t done) {
                                                     if (done == 2 * MB) be->put("/taken.bin", "theirs");
                                                 }});
    CHECK(f.idle());
    CHECK(f.remote("/taken.bin") == "theirs");
    CHECK(f.sawEvent("conflict"));
    CHECK(drained());
    CHECK(f.journalLeft() == 0);
}

// Issue #86: transfers leave nothing behind. An uploaded file's local copy
// goes right away (or when it is closed), read data once it was unused for
// cacheIdleMs, and everything clean when the drive is unmounted.
static void testCacheCleanup() {
    Fixture f;
    f.vfs.reset();
    f.host.reset();
    f.keepUploaded = false;
    f.cacheIdleMs = 300;
    f.openIdleMs = 100;  // a file left open uploads after 100 ms without writes
    f.make(10);
    const uint64_t A = 3 * MB + 1, B = 2 * MB + 2, C = 1 * MB + 3;
    CHECK_ST(f.writeNew("/a.bin", pattern(A, 1)), Status::Ok);
    CHECK(f.idle());
    CHECK(cacheFilesOf(f.dir, A) == 0);  // uploaded and closed: dropped at once
    CHECK(f.remote("/a.bin") == pattern(A, 1));

    // Still open when its upload finishes (open-idle upload): dropped on close.
    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->create("/b.bin", false, h, fi), Status::Ok);
    std::string b = pattern(B, 2);
    CHECK_ST(f.vfs->write(h, 0, b.size(), b.data(), false, false, n, fi), Status::Ok);
    CHECK(f.idle());  // uploaded while still open
    CHECK(f.remote("/b.bin") == b);
    CHECK(cacheFilesOf(f.dir, B) == 1);
    f.vfs->cleanup(h, false);
    f.vfs->close(h);
    CHECK(cacheFilesOf(f.dir, B) == 0);

    // Read data: kept while in use, dropped once idle.
    f.be->put("/c.bin", pattern(C, 3));
    f.vfs->invalidateAll();
    CHECK(f.readAll("/c.bin") == pattern(C, 3));
    CHECK(cacheFilesOf(f.dir, C) == 1);
    for (int i = 0; i < 100 && cacheFilesOf(f.dir, C) == 1; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(cacheFilesOf(f.dir, C) == 0);
    CHECK(f.readAll("/c.bin") == pattern(C, 3));  // fetched again when needed

    // Unmounting leaves no clean cache behind.
    CHECK(cacheFilesOf(f.dir, C) == 1);
    f.vfs->stop();
    CHECK(cacheFilesOf(f.dir, C) == 0);
}

static void testRemoteChangeAndErrors() {
    Fixture f;
    f.be->put("/live.txt", "one");
    CHECK(f.readAll("/live.txt") == "one");
    f.be->put("/live.txt", "two-longer");
    f.vfs->invalidateAll();
    CHECK(f.readAll("/live.txt") == "two-longer");  // stale cache is discarded

    // Changed remotely while cached listing still says "one": the read must
    // fail rather than return a mix of versions.
    std::string big = pattern(2 * MB, 9);
    f.be->put("/mix.bin", big);
    f.vfs->invalidateAll();
    OpenFile* h = nullptr;
    FileInfo fi;
    char buf[64];
    size_t n = 0;
    CHECK_ST(f.vfs->open("/mix.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->read(h, 0, 64, buf, n), Status::Ok);
    f.be->put("/mix.bin", pattern(2 * MB, 10));
    CHECK_ST(f.vfs->read(h, MB + 1, 64, buf, n), Status::Conflict);
    f.vfs->close(h);

    f.be->erase("/live.txt");
    f.vfs->invalidateAll();
    CHECK_ST(f.vfs->getInfo("/live.txt", fi), Status::NotFound);

    // A failed re-listing keeps the cached one (offline / logged out) ...
    f.be->putDir("/later");
    f.be->put("/later/x.txt", "x");
    f.vfs->invalidateAll();
    f.be->failNext("list", Status::AuthRequired);
    CHECK_ST(f.vfs->getInfo("/mix.bin", fi), Status::Ok);
    CHECK_ST(f.vfs->getInfo("/later", fi), Status::NotFound);  // not known yet
    CHECK(f.be->listCalls.load() > 0);
    int calls = f.be->listCalls.load();
    CHECK_ST(f.vfs->getInfo("/mix.bin", fi), Status::Ok);
    CHECK(f.be->listCalls.load() == calls);  // and does not ask again right away
    // ... new files can still be created and are uploaded once it is back ...
    CHECK_ST(f.writeNew("/offline.txt", "made offline"), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/offline.txt") == "made offline");
    // ... but a folder never listed cannot be made up, and a forced listing
    // (it guards deletes) does not fall back.
    f.vfs->invalidateAll();
    CHECK_ST(f.vfs->getInfo("/later", fi), Status::Ok);
    f.be->failNext("list", Status::Network);
    CHECK_ST(f.vfs->getInfo("/later/x.txt", fi), Status::Network);
    CHECK_ST(f.vfs->getInfo("/later/x.txt", fi), Status::Ok);
    f.be->failNext("list", Status::Network);
    CHECK_ST(f.vfs->open("/later", h, fi), Status::Ok);
    CHECK_ST(f.vfs->canDelete(h), Status::Network);
    f.vfs->close(h);

    f.be->failNext("read", Status::Timeout);
    f.vfs->invalidateAll();
    CHECK(f.readAll("/mix.bin") == "<read failed: Timeout>");
    CHECK(f.readAll("/mix.bin") == pattern(2 * MB, 10));  // and it recovers

    f.be->failNext("mkdir", Status::AccessDenied);
    CHECK_ST(f.vfs->create("/newdir", true, h, fi), Status::AccessDenied);
    CHECK_ST(f.vfs->getInfo("/newdir", fi), Status::NotFound);
    CHECK_ST(f.vfs->create("/newdir", true, h, fi), Status::Ok);
    CHECK(fi.isDir);
    f.vfs->close(h);
    CHECK(f.be->exists("/newdir"));
    CHECK_ST(f.writeNew("/newdir/child.txt", "c"), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/newdir/child.txt") == "c");

    uint64_t total = 0, free = 0;
    CHECK_ST(f.vfs->volumeInfo(total, free), Status::Ok);
    CHECK(total == (100ull << 30) && free < total);
}

static void testWriteDuringUpload() {
    Fixture f(10);
    f.be->uploadChunkDelayMs = 30;
    std::string v1 = pattern(MB, 11), v2 = pattern(MB, 12);
    CHECK_ST(f.writeNew("/busy.bin", v1), Status::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));  // upload in flight
    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->open("/busy.bin", h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 0, v2.size(), v2.data(), false, false, n, fi), Status::Ok);
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.remote("/busy.bin") == v2);  // never a mix of v1 and v2

    // Rename while uploading: the object must end up only at the new path.
    CHECK_ST(f.writeNew("/moving.bin", v1), Status::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK_ST(f.ren("/moving.bin", "/moved.bin", false), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/moved.bin") == v1);
    CHECK(!f.be->exists("/moving.bin"));

    // Delete while uploading: nothing may be left behind.
    CHECK_ST(f.writeNew("/doomed.bin", v1), Status::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK_ST(f.del("/doomed.bin"), Status::Ok);
    CHECK(f.idle());
    CHECK(!f.be->exists("/doomed.bin"));
}

static void testJournalRecovery() {
    std::string dir;
    auto be = std::make_shared<MemBackend>();
    std::string data = pattern(MB + 5, 13);
    be->put("/edit.bin", data);
    {
        Fixture f(100000, "", be);  // uploads never start in this session
        dir = f.dir;
        CHECK_ST(f.writeNew("/unsent.txt", "unsent"), Status::Ok);
        OpenFile* h = nullptr;
        FileInfo fi;
        size_t n = 0;
        CHECK_ST(f.vfs->open("/edit.bin", h, fi), Status::Ok);
        CHECK_ST(f.vfs->write(h, 3, 3, "XYZ", false, false, n, fi), Status::Ok);
        f.vfs->close(h);
        CHECK(f.vfs->pendingUploads() == 2);
        f.vfs->stop();
        f.vfs.reset();
        f.dir = dir + "-unused";  // keep the cache dir for the next session
    }
    CHECK(!be->exists("/unsent.txt"));
    {
        Fixture f(10, dir, be);
        for (int i = 0; i < 200 && !(be->exists("/unsent.txt") && f.vfs->pendingUploads() == 0); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::string expect = data;
        expect.replace(3, 3, "XYZ");
        if (f.remote("/unsent.txt") != "unsent") {
            std::lock_guard<std::mutex> g(f.evMu);
            std::cerr << "  [debug] pending=" << f.vfs->pendingUploads() << " journal=" << f.journalLeft() << "\n";
            std::error_code ec;
            for (auto& e : std::filesystem::directory_iterator(f.dir + "/journal", ec))
                std::cerr << "  [debug] file " << e.path().filename().string() << "\n";
            for (auto& e : f.events) std::cerr << "  [debug] " << e.type << " " << e.path << " " << e.detail << "\n";
        }
        CHECK(f.remote("/unsent.txt") == "unsent");
        CHECK(f.remote("/edit.bin") == expect);
        CHECK(f.sawEvent("recovered"));
    }
}

static void testUploadEvents() {
    Fixture f(150);
    CHECK_ST(f.writeNew("/ev.txt", "one"), Status::Ok);
    // Re-opening and closing a dirty file (Explorer, antivirus, editors) must
    // not announce it again.
    for (int i = 0; i < 5; i++) CHECK(f.readAll("/ev.txt") == "one");
    CHECK(f.idle());
    CHECK(f.remote("/ev.txt") == "one");
    std::lock_guard<std::mutex> g(f.evMu);
    int queued = 0, done = 0;
    size_t lastPending = 99;
    for (auto& e : f.events) {
        if (e.type == "uploadQueued") {
            queued++;
            CHECK(e.pending == 1);
        }
        if (e.type == "uploadDone") {
            done++;
            lastPending = e.pending;
        }
    }
    CHECK(queued == 1 && done == 1 && lastPending == 0);
}

static void testSessionAttributes() {
    Fixture f;
    f.be->put("/r.txt", "remote");
    FileInfo fi;
    CHECK_ST(f.vfs->getInfo("/r.txt", fi), Status::Ok);
    CHECK(!fi.hasAttrs);  // never set: host shows its default

    OpenFile* h = nullptr;
    CHECK_ST(f.vfs->create("/n.txt", false, h, fi, 0x21, 65536), Status::Ok);
    CHECK(fi.hasAttrs && fi.attrs == 0x21 && fi.alloc == 65536 && fi.size == 0);
    size_t n = 0;
    CHECK_ST(f.vfs->write(h, 0, 3, "abc", false, false, n, fi), Status::Ok);
    CHECK(fi.alloc == 65536);
    CHECK_ST(f.vfs->setAllocation(h, 2, fi), Status::Ok);  // below size: truncates
    CHECK(fi.size == 2);
    CHECK_ST(f.vfs->setAttributes(h, 0x2, fi), Status::Ok);
    f.vfs->close(h);
    CHECK_ST(f.vfs->getInfo("/n.txt", fi), Status::Ok);
    CHECK(fi.attrs == 0x2);
    CHECK_ST(f.vfs->open("/n.txt", h, fi), Status::Ok);
    CHECK_ST(f.vfs->overwrite(h, fi, 0x20, false, 0), Status::Ok);
    CHECK(fi.attrs == 0x22 && fi.size == 0);
    CHECK_ST(f.vfs->overwrite(h, fi, 0x20, true, 0), Status::Ok);
    CHECK(fi.attrs == 0x20);
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.remote("/n.txt") == "");

    // Replacing a file whose last handle is gone but whose file object lives
    // on (memory mapping) must work.
    f.be->put("/m1.txt", "one");
    f.be->put("/m2.txt", "two");
    f.vfs->invalidateAll();
    OpenFile* mapped = nullptr;
    CHECK_ST(f.vfs->open("/m2.txt", mapped, fi), Status::Ok);
    f.vfs->cleanup(mapped, false);  // handle closed, Close not yet received
    CHECK_ST(f.ren("/m1.txt", "/m2.txt", true), Status::Ok);
    f.vfs->close(mapped);
    CHECK(f.readAll("/m2.txt") == "one");
    CHECK(f.remote("/m2.txt") == "one");
}

// Every record must disappear once its file is uploaded or deleted; a leftover
// would resurrect the file on the next start.
static void testJournalHygiene() {
    Fixture f(20);
    const int N = 150;
    for (int i = 0; i < N; i++) {
        std::string p = "/gone-" + std::to_string(i) + ".txt";
        CHECK_ST(f.writeNew(p, "content " + std::to_string(i)), Status::Ok);
        CHECK_ST(f.del(p), Status::Ok);  // deleted right after the journal was written
    }
    for (int i = 0; i < N; i++)
        CHECK_ST(f.writeNew("/kept-" + std::to_string(i) + ".txt", "x" + std::to_string(i)), Status::Ok);
    CHECK(f.idle());
    if (f.journalLeft() != 0) {
        std::lock_guard<std::mutex> g(f.evMu);
        for (auto& e : f.events)
            if (e.type == "log") std::cerr << "  [debug] " << e.type << " " << e.path << " " << e.detail << "\n";
    }
    CHECK(f.journalLeft() == 0);
    for (int i = 0; i < N; i++) CHECK(f.be->exists("/kept-" + std::to_string(i) + ".txt"));
    CHECK(!f.be->exists("/gone-0.txt") && !f.be->exists("/gone-149.txt"));
}

static void testLocalOnlyFiles() {
    Fixture f(20);
    f.be->putDir("/docs");
    CHECK_ST(f.writeNew("/docs/~$report.docx", "owner"), Status::Ok);
    CHECK_ST(f.writeNew("/docs/.~lock.report.odt#", "lo"), Status::Ok);
    CHECK(f.idle());
    CHECK(f.vfs->pendingUploads() == 0);
    CHECK(!f.be->exists("/docs/~$report.docx") && !f.be->exists("/docs/.~lock.report.odt#"));
    CHECK(f.readAll("/docs/~$report.docx") == "owner");  // still visible locally
    CHECK(f.journalLeft() == 0);
    CHECK_ST(f.del("/docs/~$report.docx"), Status::Ok);
    CHECK(f.be->removeCalls.load() == 0);
    // Renamed to a real name: now it is uploaded.
    CHECK_ST(f.ren("/docs/.~lock.report.odt#", "/docs/real.txt", false), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/docs/real.txt") == "lo");
    CHECK(f.be->uploadCalls.load() == 1);
}

static void testOpenFilesUpload() {
    // A handle that stays open (editors, Win11 Notepad) must not block uploads forever.
    Fixture f(20, "", nullptr, 300);
    OpenFile* h = nullptr;
    FileInfo fi;
    size_t n = 0;
    CHECK_ST(f.vfs->create("/held.txt", false, h, fi), Status::Ok);
    CHECK_ST(f.vfs->write(h, 0, 4, "v1v1", false, false, n, fi), Status::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(!f.be->exists("/held.txt"));  // still being written: wait
    CHECK(f.idle());                    // idle for openIdleMs: uploaded while open
    CHECK(f.remote("/held.txt") == "v1v1");
    CHECK_ST(f.vfs->write(h, 0, 2, "V2", false, false, n, fi), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/held.txt") == "V2v1");
    f.vfs->close(h);
    CHECK(f.idle());
    CHECK(f.journalLeft() == 0);

    // After the volume is gone, open files upload immediately.
    Fixture g(20, "", nullptr, 3600 * 1000);
    CHECK_ST(g.vfs->create("/at-unmount.txt", false, h, fi), Status::Ok);
    CHECK_ST(g.vfs->write(h, 0, 3, "end", false, false, n, fi), Status::Ok);
    OpenFile* empty = nullptr;
    CHECK_ST(g.vfs->create("/empty-open.txt", false, empty, fi), Status::Ok);  // never written
    CHECK(!g.vfs->waitIdle(200));
    g.vfs->releaseHandles();
    CHECK(g.idle());
    CHECK(g.remote("/at-unmount.txt") == "end");
    CHECK(g.remote("/empty-open.txt") == "");
    g.vfs->close(h);
    g.vfs->close(empty);
}

// Close notifications (often delayed by the cache manager) racing with deletes
// must not leave journal records behind.
static void testJournalRaces() {
    Fixture f(5000);  // uploads stay pending: every close rewrites/keeps the record
    const int N = 60;
    std::vector<OpenFile*> late(N, nullptr);
    for (int i = 0; i < N; i++) {
        std::string p = "/r" + std::to_string(i);
        CHECK_ST(f.writeNew(p, "data"), Status::Ok);
        FileInfo fi;
        CHECK_ST(f.vfs->open(p, late[i], fi), Status::Ok);
        size_t n = 0;
        CHECK_ST(f.vfs->write(late[i], 0, 1, "D", false, false, n, fi), Status::Ok);
    }
    std::thread closer([&] {
        for (int i = 0; i < N; i++) f.vfs->close(late[i]);  // persists dirty nodes
    });
    std::thread deleter([&] {
        for (int i = 0; i < N; i++) f.del("/r" + std::to_string(i));
    });
    closer.join();
    deleter.join();
    CHECK(f.idle());
    CHECK(f.journalLeft() == 0);
    CHECK(f.vfs->pendingUploads() == 0);
}

static void testReadAheadAndParallelUploads() {
    Fixture f;
    std::string data = pattern(20 * MB + 7, 21);
    f.be->put("/stream.bin", data);
    OpenFile* h = nullptr;
    FileInfo fi;
    CHECK_ST(f.vfs->open("/stream.bin", h, fi), Status::Ok);
    std::string got(data.size(), '\0');
    for (uint64_t off = 0; off < data.size(); off += MB) {
        size_t n = 0;
        size_t len = static_cast<size_t>(std::min<uint64_t>(MB, data.size() - off));
        CHECK_ST(f.vfs->read(h, off, len, got.data() + off, n), Status::Ok);
    }
    f.vfs->close(h);
    CHECK(got == data);
    // 21 blocks in windows of 1, 3, 5 (2+4 after hits), 9, 3: far fewer than 21 requests.
    CHECK(f.be->readCalls.load() <= 6);
    CHECK(f.be->readBytes.load() == data.size());  // nothing fetched twice

    // Several files upload at the same time.
    Fixture g(10);
    g.be->uploadChunkDelayMs = 40;
    for (int i = 0; i < 6; i++) CHECK_ST(g.writeNew("/p" + std::to_string(i), pattern(MB, i)), Status::Ok);
    CHECK(g.idle());
    for (int i = 0; i < 6; i++) CHECK(g.remote("/p" + std::to_string(i)) == pattern(MB, i));
    CHECK(g.be->maxActiveUploads.load() >= 2);
}

// ---- host-backed (J-AIDE) specifics; only meaningful with g_viaHost ----

static void testHostFileHandoff() {
    if (!g_viaHost) return;
    Fixture f;
    std::string data = pattern(3 * MB + 5, 31);
    f.be->put("/h.bin", data);
    CHECK(f.readAll("/h.bin") == data);
    CHECK(f.host->fileReads.load() >= 1);  // the host wrote the cache file
    CHECK_ST(f.writeNew("/up.bin", pattern(MB, 32)), Status::Ok);
    CHECK(f.idle());
    CHECK(f.remote("/up.bin") == pattern(MB, 32));
    CHECK(f.host->fileUploads.load() >= 1);  // the host read the cache file
}

// The host read everything, then the file changed before it asked to commit:
// the commit is refused and the newer content is uploaded instead. A mix of
// both versions must never become visible.
static void testHostCommitCheck() {
    if (!g_viaHost) return;
    Fixture f(20);
    std::string v1 = pattern(2 * MB, 41), v2 = pattern(2 * MB, 42);
    CHECK_ST(f.writeNew("/c.bin", v1), Status::Ok);
    std::atomic<bool> once{false};
    std::thread writer;
    f.host->beforeCommit = [&] {
        if (once.exchange(true)) return;
        writer = std::thread([&] {  // modify the file while the host holds the old data
            OpenFile* h = nullptr;
            FileInfo fi;
            size_t n = 0;
            if (f.vfs->open("/c.bin", h, fi) != Status::Ok) return;
            f.vfs->write(h, 0, v2.size(), v2.data(), false, false, n, fi);
            f.vfs->close(h);
        });
        writer.join();
    };
    CHECK(f.idle());
    CHECK(f.host->commitRefusals.load() >= 1);
    CHECK(f.remote("/c.bin") == v2);
}

static void testHostCancelAndDisconnect() {
    if (!g_viaHost) return;
    Fixture f(10);
    f.be->uploadChunkDelayMs = 40;  // the host "uploads" slowly
    CHECK_ST(f.writeNew("/slow.bin", pattern(2 * MB, 51)), Status::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_ST(f.del("/slow.bin"), Status::Ok);  // deletes cancel the running upload
    CHECK(f.idle());
    CHECK(f.host->cancels.load() >= 1);
    CHECK(!f.be->exists("/slow.bin"));

    f.be->uploadChunkDelayMs = 0;
    f.be->putDir("/d");
    f.be->put("/d/x.txt", "x");
    f.vfs->invalidateAll();
    FileInfo fi;
    CHECK_ST(f.vfs->getInfo("/d", fi), Status::Ok);
    f.host->disconnect();
    auto t0 = std::chrono::steady_clock::now();
    CHECK_ST(f.vfs->getInfo("/d/x.txt", fi), Status::Network);  // fails fast, no hang
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    CHECK_ST(f.vfs->getInfo("/d", fi), Status::Ok);  // the cached root listing still serves
}

static void testDirectoryListing() {
    Fixture f;
    f.be->put("/b.txt", "b");
    f.be->put("/A.txt", "a");
    f.be->putDir("/sub");
    CHECK_ST(f.writeNew("/local-only.txt", "l"), Status::Ok);
    OpenFile* h = nullptr;
    FileInfo fi;
    CHECK_ST(f.vfs->open("/", h, fi), Status::Ok);
    CHECK(fi.isDir);
    std::vector<DirEntry> ents;
    CHECK_ST(f.vfs->readDir(h, ents), Status::Ok);
    CHECK(ents.size() == 4);
    CHECK(ents[0].name == "A.txt" && ents[1].name == "b.txt" && ents[2].name == "local-only.txt" &&
          ents[3].name == "sub" && ents[3].info.isDir);
    char buf[4];
    size_t n = 0;
    CHECK_ST(f.vfs->read(h, 0, 4, buf, n), Status::IsDirectory);
    f.vfs->close(h);
    CHECK_ST(f.vfs->getInfo("/a.TXT", fi), Status::Ok);  // case-insensitive
    CHECK_ST(f.vfs->open("/b.txt/x", h, fi), Status::PathNotFound);

    // A refresh must not drop an entry that only exists locally so far.
    Fixture g(100000);
    CHECK_ST(g.writeNew("/pending.txt", "p"), Status::Ok);
    g.vfs->invalidateAll();
    CHECK_ST(g.vfs->getInfo("/pending.txt", fi), Status::Ok);
    int lists = g.be->listCalls.load();
    for (int i = 0; i < 20; i++) g.vfs->getInfo("/nope" + std::to_string(i), fi);
    CHECK(g.be->listCalls.load() == lists);  // negative lookups come from the listing cache
}

int main() {
    std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"partialRead", testPartialRead},
        {"createWriteUpload", testCreateWriteUpload},
        {"partialModify", testPartialModify},
        {"overwriteAndResize", testOverwriteAndResize},
        {"delete", testDelete},
        {"rename", testRename},
        {"safeSave", testSafeSave},
        {"conflict", testConflict},
        {"uploadRetry", testUploadRetry},
        {"retryNow", testRetryNow},
        {"cacheLimit", testCacheLimit},
        {"cacheCleanup", testCacheCleanup},
        {"partialEditReuse", testPartialEditReuse},
        {"partialEditConflict", testPartialEditConflict},
        {"copyRecognition", testCopyRecognition},
        {"progressiveListing", testProgressiveListing},
        {"streamingUpload", testStreamingUpload},
        {"remoteChangeAndErrors", testRemoteChangeAndErrors},
        {"writeDuringUpload", testWriteDuringUpload},
        {"journalRecovery", testJournalRecovery},
        {"uploadEvents", testUploadEvents},
        {"sessionAttributes", testSessionAttributes},
        {"journalHygiene", testJournalHygiene},
        {"localOnlyFiles", testLocalOnlyFiles},
        {"openFilesUpload", testOpenFilesUpload},
        {"journalRaces", testJournalRaces},
        {"readAheadAndParallelUploads", testReadAheadAndParallelUploads},
        {"directoryListing", testDirectoryListing},
        {"hostFileHandoff", testHostFileHandoff},
        {"hostCommitCheck", testHostCommitCheck},
        {"hostCancelAndDisconnect", testHostCancelAndDisconnect},
    };
    const char* only = std::getenv("PANFS_TEST");      // run a single test by name
    const char* mode = std::getenv("PANFS_TEST_VIA");  // "mem" | "host" (default: both)
    for (bool viaHost : {false, true}) {
        if (mode && *mode && std::string(mode) != (viaHost ? "host" : "mem")) continue;
        g_viaHost = viaHost;
        for (auto& [name, fn] : tests) {
            if (only && *only && std::string(only) != name) continue;
            g_current = std::string(viaHost ? "host/" : "mem/") + name;
            int before = g_failed;
            fn();
            std::cout << (g_failed == before ? "ok   " : "FAIL ") << g_current << "\n";
        }
    }
    std::cout << (g_failed ? "FAILED: " : "all passed, failures: ") << g_failed << "\n";
    return g_failed ? 1 : 0;
}
