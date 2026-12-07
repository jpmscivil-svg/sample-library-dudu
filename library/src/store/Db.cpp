#include "Db.h"
#include "sqlite3.h"
#include <algorithm>
#include <cctype>
#include <atomic>
#include <mutex>
#include <map>
#include <cstring>
#include <new>
#include <unordered_map>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <system_error>
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <cerrno>
 #include <fcntl.h>
 #include <sys/file.h>
 #include <sys/stat.h>
 #include <unistd.h>
#endif

namespace sld::store
{
namespace fsys = std::filesystem;
namespace
{
fsys::path fromUtf8 (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
std::string toUtf8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
} // namespace

DbResult validatedDbPath (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string& outPath, bool readOnly)
{
    const auto root = reg.find (rootId);
    if (! root) return { false, 0, "unknown_root" };
    // N20 R11-01: a READ-ONLY use (snapshot, fingerprint) may also read stores in a folder registered read-only (the
    // diagnostic of a data folder the app will no longer open); anything that opens a store for writing needs Data
    if (root->kind != fs::RootKind::Data && ! (readOnly && root->kind == fs::RootKind::Source)) return { false, 0, "db_outside_data_root" };
    std::vector<std::string> comps;
    if (auto s = fs::splitRelativePath (relPath, comps); ! s.ok) return { false, 0, s.error + ": " + s.detail };
    if (auto s = reg.revalidate(); ! s.ok) return { false, 0, s.error + ": " + s.detail };
    fsys::path p = fromUtf8 (root->path);
    for (size_t i = 0; i < comps.size(); ++i)
    {
        p /= fromUtf8 (comps[i]);
        std::error_code ec;
        const auto st = fsys::symlink_status (p, ec);
        if (! ec && fsys::is_symlink (st)) return { false, 0, "reparse_point: " + comps[i] };
        if (i + 1 < comps.size())
        {
            if (ec || ! fsys::exists (st)) return { false, 0, "missing_directory: " + comps[i] };
            if (! fsys::is_directory (st)) return { false, 0, "not_directory" };
        }
    }
    for (const char* suffix : { "", "-wal", "-shm", "-journal", "-intent" })
    {
        fsys::path f = p; f += suffix;
        std::error_code ec;
        const auto st = fsys::symlink_status (f, ec);
        if (ec || ! fsys::exists (st)) continue;
        if (fsys::is_symlink (st)) return { false, 0, std::string ("reparse_point: db file") + suffix };
        if (! fsys::is_regular_file (st)) return { false, 0, "not_regular" };
        if (fsys::hard_link_count (f, ec) > 1) return { false, 0, std::string ("hard_link: db file") + suffix };
    }
    outPath = toUtf8 (p);
    return {};
}

Db::~Db() { close(); }

namespace { void releaseSnapName (const std::string& name); }

// L0c C1: called while holding own_; false = the Db is closing (the caller skips its unlocked step)
bool Db::enterUnlocked()
{
    std::lock_guard<std::mutex> g (gateMu_);
    if (closing_) return false;
    ++unlocked_;
    return true;
}
// called after the unlocked step and BEFORE own_ is taken again
void Db::leaveUnlocked()
{
    { std::lock_guard<std::mutex> g (gateMu_); --unlocked_; }
    gateCv_.notify_all();
}

void Db::close()
{
    // L0c C1 (D2 4.1, B1-03): no section that released the connection to sync or write the record may still be running
    // when the connection, its files or the record close. closing_ stops new ones; the wait happens WITHOUT own_ (a
    // caller must not hold the connection - Db::open no longer does); each section leaves before it re-takes own_.
    { std::lock_guard<std::mutex> g (gateMu_); closing_ = true; }
    { std::unique_lock<std::mutex> g (gateMu_); gateCv_.wait (g, [this] { return unlocked_ == 0; }); }
    std::lock_guard<std::recursive_mutex> own (own_);
    flushDeferred();
    { std::lock_guard<std::mutex> g (liveMu_); live_ = nullptr; }
    if (db_) sqlite3_close_v2 (db_);
    db_ = nullptr;
    closeIntent();                                             // a late holder of the old Intent can no longer write it
    ++session_;
    { std::lock_guard<std::mutex> g (gateMu_); closing_ = false; }
    lock_.reset();
    if (snap_) { releaseSnapName (snapName_); snap_.reset(); snapName_.clear(); }
}

void Db::interrupt()
{
    std::lock_guard<std::mutex> g (liveMu_);
    if (! live_) return;
    sticky_.store (true);
    sqlite3_interrupt (live_);
}

bool Db::refused (const std::string& sql) const
{
    if (! sticky_.load()) return false;
    size_t i = 0; while (i < sql.size() && (sql[i] == ' ' || sql[i] == '\n' || sql[i] == '\t')) ++i;
    return ! (sql.size() - i >= 8 && sqlite3_strnicmp (sql.c_str() + i, "ROLLBACK", 8) == 0);
}

void Db::setNoCheckpointOnClose()
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (db_) sqlite3_db_config (db_, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
}

std::uint64_t Db::walShmBytes() const
{
    std::error_code ec; std::uint64_t n = 0;
    for (const char* x : { "-wal", "-shm" })
    {
        const auto sz = std::filesystem::file_size (std::filesystem::u8path (path_ + x), ec);
        if (! ec) n += (std::uint64_t) sz;
    }
    return n;
}

namespace
{
// creates an empty sidecar exclusively (never through a link); an existing one is left to the checks
bool precreate (const std::string& path)
{
#ifdef _WIN32
    const int n = MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, w.data(), n);
    HANDLE h = CreateFileW (w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_EXISTS;
    CloseHandle (h); return true;
#else
    const int fd = ::open (path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return errno == EEXIST;
    ::close (fd); return true;
#endif
}
} // namespace

// N09 SLD-G1a-003: the DB directory is locked (Windows) / pinned (POSIX) for the connection's lifetime; the -wal and
// -shm sidecars are created by us exclusively before SQLite opens anything and kept (SQLITE_FCNTL_PERSIST_WAL), so no
// later-created alias is ever adopted; verifyFiles() re-checks every file and the directory after each write phase and
// callers fail closed when it fails.
DbResult Db::open (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath)
{
    close();                                                   // L0c C1: before own_ is taken (close waits without it)
    std::lock_guard<std::recursive_mutex> own (own_);
    if (const auto root = reg.find (rootId); ! root || root->kind != fs::RootKind::Data) return { false, 0, root ? "db_outside_data_root" : "unknown_root" };
    const fs::SafeWriter w (reg);
    const auto slash = relPath.find_last_of ('/');
    lock_ = w.lockDirectory (rootId, slash == std::string::npos ? std::string() : relPath.substr (0, slash));
    if (! lock_->status.ok) { const auto e = lock_->status; lock_.reset(); return { false, 0, "db_directory: " + e.error + " " + e.detail }; }
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p); ! r.ok) { lock_.reset(); return r; }
    if (testWriteLog) testWriteLog ("store_write");                   // WO-L-D15: the first write of this open follows
    for (const char* sfx : { "-wal", "-shm" })
    {
        const std::string sp = p + sfx;
        std::error_code se;                                   // WO-L-D15 fallback: an existing sidecar only, nothing created
        const bool ok = createNothing_ ? std::filesystem::is_regular_file (std::filesystem::path (std::u8string (sp.begin(), sp.end())), se) && ! se
                                       : precreate (sp);
        if (! ok) { lock_.reset(); return { false, 0, std::string ("sidecar_create_failed") + sfx }; }
    }
    if (auto r = validatedDbPath (reg, rootId, relPath, p); ! r.ok) { lock_.reset(); return r; }   // nothing swapped meanwhile
    const int rc = sqlite3_open_v2 (p.c_str(), &db_, SQLITE_OPEN_READWRITE | (createNothing_ ? 0 : SQLITE_OPEN_CREATE) | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc == SQLITE_OK) { std::lock_guard<std::mutex> g (liveMu_); live_ = db_; sticky_.store (false); }
    if (rc != SQLITE_OK)
    {
        DbResult r { false, rc, db_ ? sqlite3_errmsg (db_) : "open failed" };
        close(); return r;
    }
    path_ = p;
    reg_ = &reg; rootId_ = rootId; rel_ = relPath;
    sqlite3_extended_result_codes (db_, 1);
    sqlite3_busy_timeout (db_, kBusyTimeoutMs);
    int persist = 1; sqlite3_file_control (db_, "main", SQLITE_FCNTL_PERSIST_WAL, &persist);
    // temp files in memory only; WAL for crash safety; full sync; foreign keys on; no extensions
    // journal_size_limit=0 (N15 SLD-G1a-022): when SQLite restarts the WAL it truncates it, so a healthy WAL never
    // carries an old-generation tail that the bootstrap would have to classify
    // N20 R19-02: cache_spill=OFF - an UNCOMMITTED transaction is never written into the WAL (SQLite otherwise spills its
    // pages there once they exceed the cache), so a crash or kill mid-transaction leaves a WAL that still ends with its
    // last verified commit, which the bootstrap accepts (N15 SLD-G1a-022 keeps refusing anything it cannot prove). The
    // transactions are bounded (index events: chunks of 2000; scan batches), so their pages stay within the budgets.
    auto r = exec ("PRAGMA temp_store=MEMORY; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA journal_size_limit=0; PRAGMA cache_spill=OFF; PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF;");
    if (! r.ok) { close(); return r; }
    if (auto v = verifyFiles(); ! v.ok) { close(); return v; }
    if (testWriteLog) testWriteLog ("store_opened");                  // WO-L-D15 tests: SQLite's file is initialised
    return {};
}

std::function<void()> Db::testBetweenSnapshotReads;
std::function<void (const char*)> Db::testWriteLog;
std::function<bool (std::uint64_t)> Db::testAllocationGate;
bool Db::testForceStreamedSnapshot = false;
std::uint64_t Db::testDiagnoseBudget = 0;
std::function<void (const char*)> Db::testUnlockedHook;

bool Db::Fingerprint::operator== (const Fingerprint& o) const
{
    return mainPresent == o.mainPresent && walPresent == o.walPresent && mainVol == o.mainVol && mainIdx == o.mainIdx && mainSize == o.mainSize
        && mainMtime == o.mainMtime && walVol == o.walVol && walIdx == o.walIdx && walSize == o.walSize && walMtime == o.walMtime
        && intentPresent == o.intentPresent && intentVol == o.intentVol && intentIdx == o.intentIdx && intentSize == o.intentSize && intentMtime == o.intentMtime;
}
std::string Db::Fingerprint::text() const
{
    return "main " + (mainPresent ? std::to_string (mainSize) + "B@" + std::to_string (mainMtime) : std::string ("absent"))
         + ", wal " + (walPresent ? std::to_string (walSize) + "B@" + std::to_string (walMtime) : std::string ("absent"))
         + ", intent " + (intentPresent ? std::to_string (intentSize) + "B@" + std::to_string (intentMtime) : std::string ("absent"));
}

namespace
{
// A file held open for reading only. Windows: deny-write share mode (a live writer -> InUse; nobody can change it
// while held). POSIX: O_NOFOLLOW; changes are detected by the before/after fingerprint.
enum class OpenRc { Ok, Missing, InUse, Error };
struct HeldFile
{
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    ~HeldFile() { if (h != INVALID_HANDLE_VALUE) CloseHandle (h); }
#else
    int fd = -1;
    ~HeldFile() { if (fd >= 0) ::close (fd); }
#endif
    OpenRc open (const std::string& path)
    {
#ifdef _WIN32
        const int n = MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, w.data(), n);
        h = CreateFileW (w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) return OpenRc::Ok;
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? OpenRc::Missing : e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? OpenRc::InUse : OpenRc::Error;
#else
        fd = ::open (path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) { struct stat st {}; return ::fstat (fd, &st) == 0 && S_ISREG (st.st_mode) ? OpenRc::Ok : OpenRc::Error; }
        return errno == ENOENT ? OpenRc::Missing : OpenRc::Error;
#endif
    }
    bool stat (std::uint64_t& vol, std::uint64_t& idx, std::uint64_t& size, std::int64_t& mtime) const
    {
#ifdef _WIN32
        BY_HANDLE_FILE_INFORMATION bi {};
        if (! GetFileInformationByHandle (h, &bi)) return false;
        vol = bi.dwVolumeSerialNumber; idx = (std::uint64_t) bi.nFileIndexHigh << 32 | bi.nFileIndexLow;
        size = (std::uint64_t) bi.nFileSizeHigh << 32 | bi.nFileSizeLow;
        mtime = (std::int64_t) ((std::uint64_t) bi.ftLastWriteTime.dwHighDateTime << 32 | bi.ftLastWriteTime.dwLowDateTime);
        return (bi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
#else
        struct stat st {};
        if (::fstat (fd, &st) != 0 || ! S_ISREG (st.st_mode)) return false;
        vol = (std::uint64_t) st.st_dev; idx = (std::uint64_t) st.st_ino; size = (std::uint64_t) st.st_size;
        mtime = (std::int64_t) st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
        return true;
#endif
    }
    // exactly n bytes at offset, or false (short read = the file changed or is damaged)
    bool readAt (std::uint64_t off, std::uint8_t* dst, size_t n) const
    {
        size_t done = 0;
        while (done < n)
        {
#ifdef _WIN32
            OVERLAPPED ov {}; const std::uint64_t at = off + done; ov.Offset = (DWORD) at; ov.OffsetHigh = (DWORD) (at >> 32);
            DWORD got = 0; const DWORD want = (DWORD) std::min<size_t> (n - done, 1u << 24);
            if (! ::ReadFile (h, dst + done, want, &got, &ov) || got == 0) return false;
#else
            const ssize_t got = ::pread (fd, dst + done, n - done, (off_t) (off + done));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
#endif
            done += (size_t) got;
        }
        return true;
    }
};

std::uint32_t be32 (const std::uint8_t* p) { return (std::uint32_t) p[0] << 24 | (std::uint32_t) p[1] << 16 | (std::uint32_t) p[2] << 8 | p[3]; }

// SQLite WAL checksum (fileformat2 §4.1): over 32-bit words, in big- or little-endian order chosen by the magic
void walChecksum (bool bigEndian, const std::uint8_t* data, size_t n, std::uint32_t& s0, std::uint32_t& s1)
{
    for (size_t i = 0; i + 8 <= n; i += 8)
    {
        const std::uint32_t x0 = bigEndian ? be32 (data + i) : (std::uint32_t) data[i] | (std::uint32_t) data[i + 1] << 8 | (std::uint32_t) data[i + 2] << 16 | (std::uint32_t) data[i + 3] << 24;
        const std::uint32_t x1 = bigEndian ? be32 (data + i + 4) : (std::uint32_t) data[i + 4] | (std::uint32_t) data[i + 5] << 8 | (std::uint32_t) data[i + 6] << 16 | (std::uint32_t) data[i + 7] << 24;
        s0 += x0 + s1; s1 += x1 + s0;
    }
}

bool fingerprintOf (const HeldFile& f, bool present, std::uint64_t& vol, std::uint64_t& idx, std::uint64_t& size, std::int64_t& mtime)
{
    if (! present) { vol = idx = size = 0; mtime = 0; return true; }
    return f.stat (vol, idx, size, mtime);
}

void* budgetedAlloc (std::uint64_t n)
{
    if (Db::testAllocationGate && ! Db::testAllocationGate (n)) return nullptr;
    return sqlite3_malloc64 (n);
}

// ---- N20 R25-05: the STREAMED bootstrap snapshot. A store whose image does not fit the bootstrap budget is read page by
// page through the held handles (main file + the committed WAL frames, exactly the pages the in-memory image would hold)
// by a read-only VFS - memory no longer grows with the store. Same verification, same pages, same refusals otherwise.
struct SnapSource
{
    HeldFile main, wal, intent;
    std::uint64_t mainSize = 0, dbBytes = 0;
    std::uint32_t pageSize = 0;
    std::unordered_map<std::uint32_t, std::uint64_t> committed;     // page -> offset of its committed copy in the WAL
    // N20 R26-05: the verified identity of both files - every read is followed by a check that they are unchanged
    bool walPresent = false;
    std::uint64_t mVol = 0, mIdx = 0, mSize = 0, wVol = 0, wIdx = 0, wSize = 0; std::int64_t mMtime = 0, wMtime = 0;
    bool unchanged() const
    {
        std::uint64_t v = 0, i = 0, z = 0; std::int64_t t = 0;
        if (! main.stat (v, i, z, t) || v != mVol || i != mIdx || z != mSize || t != mMtime) return false;
        if (walPresent && (! wal.stat (v, i, z, t) || v != wVol || i != wIdx || z != wSize || t != wMtime)) return false;
        return true;
    }
};
std::mutex snapMu;
std::map<std::string, SnapSource*> snapRegistry;                    // name -> source (kept alive by its Db)
std::atomic<std::uint64_t> snapSeq { 0 };
sqlite3_vfs* snapBase = nullptr;
sqlite3_vfs snapVfs {};
sqlite3_io_methods snapMethods {};
const char* const kSnapPrefix = "sld-snapshot-";
struct SnapFile { sqlite3_file base; SnapSource* src; };

int snapRead (sqlite3_file* f, void* out, int n, sqlite3_int64 off)
{
    auto* src = ((SnapFile*) f)->src;
    auto* dst = (std::uint8_t*) out;
    std::uint64_t at = (std::uint64_t) off, left = (std::uint64_t) n;
    bool shortRead = false;
    while (left > 0)
    {
        const std::uint64_t inPage = at % src->pageSize, chunk = std::min<std::uint64_t> (left, src->pageSize - inPage);
        const auto pgno = (std::uint32_t) (at / src->pageSize + 1);
        if (at >= src->dbBytes) { std::memset (dst, 0, (size_t) left); shortRead = true; break; }
        if (auto it = src->committed.find (pgno); it != src->committed.end())
        { if (! src->wal.readAt (it->second + inPage, dst, (size_t) chunk)) return SQLITE_IOERR_READ; }
        else if (at + chunk <= src->mainSize)
        { if (! src->main.readAt (at, dst, (size_t) chunk)) return SQLITE_IOERR_READ; }
        else
        {   // beyond the main file: zero (as in the image), after whatever part of the page the main file has
            const std::uint64_t have = at < src->mainSize ? src->mainSize - at : 0;
            if (have && ! src->main.readAt (at, dst, (size_t) have)) return SQLITE_IOERR_READ;
            std::memset (dst + have, 0, (size_t) (chunk - have));
        }
        dst += chunk; at += chunk; left -= chunk;
    }
    // N20 R26-05: bytes written after the snapshot was verified are never served (POSIX has no share-mode protection)
    if (! src->unchanged()) return SQLITE_IOERR_READ;
    // the snapshot is read in rollback-journal format (as the in-memory image): header bytes 18/19 = 1
    for (std::uint64_t b : { 18ull, 19ull })
        if ((std::uint64_t) off <= b && b < (std::uint64_t) off + (std::uint64_t) n) ((std::uint8_t*) out)[b - (std::uint64_t) off] = 1;
    return shortRead ? SQLITE_IOERR_SHORT_READ : SQLITE_OK;
}
int snapClose (sqlite3_file*) { return SQLITE_OK; }
int snapWrite (sqlite3_file*, const void*, int, sqlite3_int64) { return SQLITE_READONLY; }
int snapTruncate (sqlite3_file*, sqlite3_int64) { return SQLITE_READONLY; }
int snapSync (sqlite3_file*, int) { return SQLITE_OK; }
int snapFileSize (sqlite3_file* f, sqlite3_int64* sz) { *sz = (sqlite3_int64) ((SnapFile*) f)->src->dbBytes; return SQLITE_OK; }
int snapLock (sqlite3_file*, int) { return SQLITE_OK; }
int snapCheckReserved (sqlite3_file*, int* out) { *out = 0; return SQLITE_OK; }
int snapFileControl (sqlite3_file*, int, void*) { return SQLITE_NOTFOUND; }
int snapSectorSize (sqlite3_file*) { return 4096; }
int snapDevice (sqlite3_file*) { return SQLITE_IOCAP_IMMUTABLE; }
int snapOpen (sqlite3_vfs*, sqlite3_filename name, sqlite3_file* f, int flags, int* outFlags)
{
    if (name && (flags & SQLITE_OPEN_MAIN_DB) && std::strncmp (name, kSnapPrefix, std::strlen (kSnapPrefix)) == 0)
    {
        std::lock_guard<std::mutex> g (snapMu);
        auto it = snapRegistry.find (name);
        if (it == snapRegistry.end()) return SQLITE_CANTOPEN;
        auto* sf = (SnapFile*) f; sf->src = it->second; sf->base.pMethods = &snapMethods;
        if (outFlags) *outFlags = SQLITE_OPEN_READONLY;
        return SQLITE_OK;
    }
    return SQLITE_CANTOPEN;                                           // no journal, WAL or temp file is ever needed
}
int snapDelete (sqlite3_vfs*, const char*, int) { return SQLITE_READONLY; }
int snapAccess (sqlite3_vfs*, const char*, int, int* out) { *out = 0; return SQLITE_OK; }
int snapFullPath (sqlite3_vfs*, const char* name, int n, char* out) { std::snprintf (out, (size_t) n, "%s", name); return SQLITE_OK; }
int snapRandomness (sqlite3_vfs*, int n, char* out) { return snapBase->xRandomness (snapBase, n, out); }
int snapSleep (sqlite3_vfs*, int us) { return snapBase->xSleep (snapBase, us); }
int snapCurrentTime (sqlite3_vfs*, double* t) { return snapBase->xCurrentTime (snapBase, t); }
int snapLastError (sqlite3_vfs*, int, char*) { return 0; }
void releaseSnapName (const std::string& name) { std::lock_guard<std::mutex> g (snapMu); snapRegistry.erase (name); }
bool snapVfsReady()
{
    static std::once_flag once; static bool ok = false;
    std::call_once (once, []
    {
        snapBase = sqlite3_vfs_find (nullptr);
        if (! snapBase) return;
        snapMethods.iVersion = 1;
        snapMethods.xClose = snapClose; snapMethods.xRead = snapRead; snapMethods.xWrite = snapWrite; snapMethods.xTruncate = snapTruncate;
        snapMethods.xSync = snapSync; snapMethods.xFileSize = snapFileSize; snapMethods.xLock = snapLock; snapMethods.xUnlock = snapLock;
        snapMethods.xCheckReservedLock = snapCheckReserved; snapMethods.xFileControl = snapFileControl; snapMethods.xSectorSize = snapSectorSize;
        snapMethods.xDeviceCharacteristics = snapDevice;
        snapVfs.iVersion = 1; snapVfs.szOsFile = (int) sizeof (SnapFile); snapVfs.mxPathname = 256; snapVfs.zName = "sld-snapshot";
        snapVfs.xOpen = snapOpen; snapVfs.xDelete = snapDelete; snapVfs.xAccess = snapAccess; snapVfs.xFullPathname = snapFullPath;
        snapVfs.xRandomness = snapRandomness; snapVfs.xSleep = snapSleep; snapVfs.xCurrentTime = snapCurrentTime; snapVfs.xGetLastError = snapLastError;
        ok = sqlite3_vfs_register (&snapVfs, 0) == SQLITE_OK;          // never the default VFS
    });
    return ok;
}
} // namespace

DbResult Db::fingerprint (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, Fingerprint& out)
{
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p, true); ! r.ok) return r;
    HeldFile m, w, it;
    const auto mr = m.open (p), wr = w.open (p + "-wal"), ir = it.open (p + "-intent");
    if (mr == OpenRc::InUse || wr == OpenRc::InUse || ir == OpenRc::InUse) return { false, SQLITE_BUSY, "store_in_use" };
    if (mr == OpenRc::Error || wr == OpenRc::Error || ir == OpenRc::Error) return { false, SQLITE_IOERR, "store_unreadable" };
    out.mainPresent = mr == OpenRc::Ok; out.walPresent = wr == OpenRc::Ok; out.intentPresent = ir == OpenRc::Ok;
    if (! fingerprintOf (m, out.mainPresent, out.mainVol, out.mainIdx, out.mainSize, out.mainMtime)
        || ! fingerprintOf (w, out.walPresent, out.walVol, out.walIdx, out.walSize, out.walMtime)
        || ! fingerprintOf (it, out.intentPresent, out.intentVol, out.intentIdx, out.intentSize, out.intentMtime)) return { false, SQLITE_IOERR, "store_unreadable" };
    return {};
}

DbResult Db::openSnapshot (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string* walInfo,
                           std::uint64_t budget, Fingerprint* fpOut, bool uncommittedTailIgnored)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    close();
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p, true); ! r.ok) return r;
    auto refuse = [] (int code, const std::string& m) { return DbResult { false, code, m }; };
    // 1. both files held for the whole snapshot
    auto snapSrc = std::make_shared<SnapSource>();                  // N20 R25-05: kept by a streamed snapshot
    HeldFile& main = snapSrc->main; HeldFile& wal = snapSrc->wal; HeldFile& intentF = snapSrc->intent;
    const auto mr = main.open (p), wr = wal.open (p + "-wal"), ir = intentF.open (p + "-intent");
    if (mr == OpenRc::InUse || wr == OpenRc::InUse || ir == OpenRc::InUse) return refuse (SQLITE_BUSY, "store_in_use");
    if (mr == OpenRc::Error || wr == OpenRc::Error || ir == OpenRc::Error) return refuse (SQLITE_IOERR, "store_unreadable");
    Fingerprint before; before.mainPresent = mr == OpenRc::Ok; before.walPresent = wr == OpenRc::Ok; before.intentPresent = ir == OpenRc::Ok;
    if (! fingerprintOf (main, before.mainPresent, before.mainVol, before.mainIdx, before.mainSize, before.mainMtime)
        || ! fingerprintOf (wal, before.walPresent, before.walVol, before.walIdx, before.walSize, before.walMtime)
        || ! fingerprintOf (intentF, before.intentPresent, before.intentVol, before.intentIdx, before.intentSize, before.intentMtime)) return refuse (SQLITE_IOERR, "store_unreadable");
    // N20 bounded saves (design v2 4.1): the commit-intent record, read through the held handle
    IntentRecord intent;
    if (before.intentPresent && before.intentSize >= 64)
    {
        std::uint8_t ib[64];
        if (! intentF.readAt (0, ib, 64)) return refuse (SQLITE_IOERR, "short_read");
        parseIntent (ib, 64, intent);
    }
    if (! before.mainPresent) return refuse (SQLITE_NOTFOUND, before.walPresent && before.walSize > 0 ? "wal_without_database" : "store_empty");
    // 2. main header and sizes, checked against the budget before anything is allocated
    if (before.mainSize < 100) return refuse (SQLITE_NOTADB, "store_not_a_database");
    std::uint8_t hdr[100];
    if (! main.readAt (0, hdr, sizeof hdr)) return refuse (SQLITE_IOERR, "short_read");
    if (std::memcmp (hdr, "SQLite format 3", 16) != 0) return refuse (SQLITE_NOTADB, "store_not_a_database");
    std::uint32_t pageSize = (std::uint32_t) hdr[16] << 8 | hdr[17]; if (pageSize == 1) pageSize = 65536;
    if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)) || before.mainSize % pageSize) return refuse (SQLITE_CORRUPT, "store_inconsistent");
    // N17 (ADV-4): our stores are always in WAL mode. A store in rollback-journal mode (header bytes 18/19 != 2, set by
    // an external tool) or with a non-empty "-journal" beside it may hold a hot rollback journal whose recovery would
    // change the committed state; this snapshot does not interpret journals, so the store is refused.
    if (hdr[18] != 2 || hdr[19] != 2) return refuse (SQLITE_CANTOPEN, "store_not_in_wal_mode (a rollback journal cannot be interpreted)");
    { const std::string jn = p + "-journal"; const fsys::path jp (std::u8string (jn.begin(), jn.end()));
      std::error_code jec; const auto js = fsys::file_size (jp, jec);
      if (! jec && js > 0) return refuse (SQLITE_CANTOPEN, "rollback_journal_present (a hot journal cannot be interpreted)");
      std::error_code xec; if (jec && fsys::exists (jp, xec)) return refuse (SQLITE_IOERR, "rollback_journal_unreadable"); }
    // N20 R25-05 / N22 SLD-G1b-001: neither the main file nor the WAL is limited by the in-memory budget here - an image
    // above it is streamed (step 4); what the budget bounds is the memory the walk keeps (the frame index, below)
    if (testBetweenSnapshotReads) testBetweenSnapshotReads();
    // 3. stream the WAL: frame headers + one page buffer; record only (page -> offset) of committed frames
    std::uint64_t dbPages = before.mainSize / pageSize;
    // N22 SLD-G1b-001: logical page numbers and commit sizes are no longer bounded by the in-memory budget (the snapshot
    // is streamed). They are bounded by what the files can hold: SQLite's own page-number range, and a commit may not
    // declare more pages than the main file plus the distinct committed WAL pages beyond it (+ SQLite's lock-byte page,
    // which is never written) - every page a valid commit adds to the database is in the WAL (N13 SLD-G1a-020).
    constexpr std::uint64_t kMaxSqlitePages = 0xFFFFFFFEull;
    const std::uint64_t mainPages = before.mainSize / pageSize;
    const std::uint64_t lockBytePage = 0x40000000ull / pageSize + 1;
    std::uint64_t committedBeyondMain = 0;                     // distinct committed WAL pages numbered above mainPages
    std::unordered_map<std::uint32_t, std::uint64_t> committed, pending;
    std::string info = "wal: none";
    size_t frames = 0, commits = 0;
    try
    {
        if (before.walPresent && before.walSize > 0)
        {
            // N20 v2: a commit that started on an EMPTY WAL (walEnd 0) and was interrupted before its 32-byte header was
            // complete: nothing in this WAL was ever committed
            if (before.walSize < 32 && intent.valid && intent.walEnd == 0 && ! intent.headerPresent) { info = "wal: an interrupted first commit (no header) is ignored (commit-intent record)"; }
            else if (before.walSize < 32) return refuse (SQLITE_CORRUPT, "wal_unverifiable: shorter than its header");
            else if (intent.valid && intent.walEnd == 0 && ! intent.headerPresent && before.walSize <= 32 + 24 + (std::uint64_t) pageSize && [&] {
                         // N22 R29-02: the same first commit with its header never durable (NTFS: a new end of file can be
                         // durable while its data reads back as zeros) - only the opener's shape (one frame into a durably
                         // empty WAL; every other first commit syncs its header before any frame). Ignored only when SQLite
                         // ignores it too (R30-02: bad magic, a page size SQLite cannot use, or a checksum mismatch); the
                         // record proves the WAL was empty when this write started (it moves on only after a WAL sync)
                         std::uint8_t h[32];
                         if (! wal.readAt (0, h, sizeof h)) return false;
                         std::uint32_t x0 = 0, x1 = 0; walChecksum ((be32 (h) & 1) != 0, h, 24, x0, x1);
                         const std::uint32_t ps = be32 (h + 8);
                         const bool psValid = ps >= 512 && ps <= 65536 && (ps & (ps - 1)) == 0;
                         return (be32 (h) & 0xFFFFFFFEu) != 0x377f0682u || ! psValid || x0 != be32 (h + 24) || x1 != be32 (h + 28);
                     }())
            { info = "wal: an interrupted first commit (its header never became durable) is ignored (commit-intent record)"; }
            else {
            std::uint8_t wh[32];
            if (! wal.readAt (0, wh, sizeof wh)) return refuse (SQLITE_IOERR, "short_read");
            const std::uint32_t magic = be32 (wh);
            std::uint32_t s0 = 0, s1 = 0;
            const bool big = (magic & 1) != 0;
            walChecksum (big, wh, 24, s0, s1);
            if ((magic & 0xFFFFFFFEu) != 0x377f0682u || be32 (wh + 4) != 3007000u || be32 (wh + 8) != pageSize
                || s0 != be32 (wh + 24) || s1 != be32 (wh + 28))
                return refuse (SQLITE_CORRUPT, "wal_unverifiable: header damaged or inconsistent (committed data could be missing)");
            const std::uint32_t salt1 = be32 (wh + 16), salt2 = be32 (wh + 20);
            const std::uint64_t frameSize = 24 + (std::uint64_t) pageSize;
            auto* page = (std::uint8_t*) budgetedAlloc (frameSize);
            if (! page) return refuse (SQLITE_NOMEM, "bootstrap_out_of_memory");
            struct Free { void* p; ~Free() { sqlite3_free (p); } } freePage { page };
            std::uint64_t off = 32, lastCommitEnd = 32;
            for (; off + frameSize <= before.walSize; off += frameSize)
            {
                if (! wal.readAt (off, page, (size_t) frameSize)) return refuse (SQLITE_IOERR, "short_read");
                if (be32 (page + 8) != salt1 || be32 (page + 12) != salt2) break;          // end of this WAL generation
                std::uint32_t c0 = s0, c1 = s1;
                walChecksum (big, page, 8, c0, c1);
                walChecksum (big, page + 24, pageSize, c0, c1);
                const std::uint32_t pgno = be32 (page);
                if (c0 != be32 (page + 16) || c1 != be32 (page + 20) || pgno == 0) break;   // damaged: examined below
                if (pgno > kMaxSqlitePages) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: page " + std::to_string (pgno) + " (beyond SQLite's page range)");
                s0 = c0; s1 = c1; ++frames;
                pending[pgno] = off + 24;
                if (const std::uint32_t truncate = be32 (page + 4); truncate != 0)
                {
                    for (auto& [k, v] : pending) { if (committed.insert_or_assign (k, v).second && k > mainPages) ++committedBeyondMain; }
                    if (truncate > kMaxSqlitePages) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: commit declares " + std::to_string (truncate) + " pages");
                    pending.clear(); dbPages = truncate; ++commits; lastCommitEnd = off + frameSize;
                }
                if ((committed.size() + pending.size()) * 64 > budget / 4) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: frame index");
            }
            // N22 (R28-01): the size the snapshot will USE - the last commit's - cannot exceed what the files hold (an
            // earlier, superseded commit of a store that was shrunk afterwards may legitimately be larger than the main
            // file now). A checksummed commit declaring pages the files do not hold is refused before anything is
            // allocated for them (N13 SLD-G1a-020); the token "wal_exceeds_bootstrap_budget" is kept for that refusal.
            if (commits > 0)
            {
                const std::uint64_t backed = mainPages + committedBeyondMain + (lockBytePage > mainPages && lockBytePage <= dbPages ? 1 : 0);
                if (dbPages > backed)
                    return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: commit declares " + std::to_string (dbPages) + " pages; the files hold at most "
                                                      + std::to_string (backed) + " (an impossible declaration, not a budget limit)");
            }
            // N15 SLD-G1a-022: the WAL must end EXACTLY with a verified commit frame. Anything after it - a frame
            // whose salt, commit field or checksum does not verify, an old-generation frame, a partial frame, or
            // verified frames without their commit - cannot be proven to hold no acknowledged root (its own fields are
            // what would have to be trusted), so the snapshot is refused. Our stores truncate the WAL when SQLite
            // restarts it (journal_size_limit=0), so a healthy WAL never carries an old-generation tail.
            // N20 bounded saves (design v2 4.1; reviewed with experiments, evidence/design-review-1): ONE exception - the
            // bytes after the last verified commit are a commit that was interrupted, because the commit-intent record
            // (written and synced by our connection before that commit wrote any frame, cleared and synced after every
            // commit) names exactly where it started:
            //   (a) same WAL generation: the record's salts are the header's and it names the end of the last commit;
            //   (b) that commit restarted the WAL: no commit verifies in this generation, and the header's salt1 is the
            //       record's + 1 (SQLite restarts only after a complete checkpoint) - or the WAL was empty (walEnd 0);
            //   (c) a restart commit completed but its truncation of the old generation was not yet durable: salt1 + 1,
            //       and every byte after the last commit lies below the old end the record names.
            // Anything else is refused as before (a damaged commit carries no matching record).
            bool interrupted = false;
            if (lastCommitEnd != before.walSize && intent.valid)
            {
                if (intent.headerPresent && intent.salt1 == salt1 && intent.salt2 == salt2 && intent.walEnd == lastCommitEnd) interrupted = true;          // (a)
                else if (lastCommitEnd == 32 && (intent.headerPresent ? salt1 == intent.salt1 + 1u : intent.walEnd == 0)) interrupted = true;            // (b)
                else if (intent.headerPresent && salt1 == intent.salt1 + 1u && lastCommitEnd > 32 && before.walSize <= intent.walEnd) interrupted = true; // (c)
            }
            if (lastCommitEnd != before.walSize && ! interrupted)
            {   // N20 R21-04: does any frame of THIS generation after the verified prefix claim to end a commit? Then a
                // committed transaction may be lost (damage); otherwise the tail holds uncommitted frames only (an
                // interrupted write). Reported in the message for diagnose; the refusal is the same.
                // N20 R22-02 / R23-01: "uncommitted frames only" = after the verified prefix, every complete frame has one
                // of the shapes SQLite itself leaves behind an UNFINISHED write, and none claims a commit:
                //   - this generation's salts, commit field 0, checksum stale (a page re-spilled in place) - but never the
                //     LAST complete frame (a damaged last commit frame with its commit field zeroed looks the same);
                //   - all-zero salts and checksums (frames appended after an in-place rewrite, before COMMIT fixes them);
                //   - the previous generation (salt1 - 1: frames a restarting write has not yet overwritten or truncated);
                // a partial frame may end the file (the write the kill cut short). Anything else may be a damaged commit.
                // N20 R24-01/02: tightened - a zero-salt frame needs a page number and a frame of this generation after the
                // last commit before it; previous-generation frames only behind at most one commit of this generation; a
                // full frame of this generation that claims a commit but does not verify only when previous-generation
                // frames (and nothing else) follow it (SQLite's commit frame header written, its page not yet: the kill
                // cut a restarting commit).
                bool claimsCommit = false;
                {
                    std::uint8_t fh[24];
                    const std::uint64_t lastComplete = before.walSize >= frameSize ? off + ((before.walSize - off) / frameSize - 1) * frameSize : 0;
                    bool currentSeen = off > lastCommitEnd;                    // verified non-commit frames after the last commit
                    for (std::uint64_t at = off; at + frameSize <= before.walSize; at += frameSize)
                    {
                        if (! wal.readAt (at, fh, 24)) { claimsCommit = true; break; }
                        const std::uint32_t fs1 = be32 (fh + 8), fs2 = be32 (fh + 12), commitField = be32 (fh + 4), pg = be32 (fh);
                        bool zero = true; for (int i = 8; i < 24; ++i) zero &= fh[i] == 0;
                        const bool thisGen = fs1 == salt1 && fs2 == salt2;
                        bool ok = false;
                        if (zero) ok = pg != 0 && commitField == 0 && currentSeen;   // R25-04: SQLite never zero-salts a commit frame
                        else if (thisGen && commitField == 0) ok = at != lastComplete;
                        else if (thisGen && commitField != 0)
                        {   // only if one or more previous-generation frames, and nothing else, follow it
                            bool prevOnly = at != lastComplete;
                            for (std::uint64_t n = at + frameSize; prevOnly && n + frameSize <= before.walSize; n += frameSize)
                            { std::uint8_t nh[24]; if (! wal.readAt (n, nh, 24) || be32 (nh + 8) != salt1 - 1u) prevOnly = false; }
                            ok = prevOnly;
                        }
                        else if (fs1 == salt1 - 1u) ok = commits <= 1;
                        if (! ok) { claimsCommit = true; break; }
                        if (thisGen) currentSeen = true;
                    }
                }
                if (! claimsCommit && uncommittedTailIgnored)
                {   // diagnose of the index: read the committed part as SQLite's recovery would (the tail is dropped)
                    interrupted = true;
                    info = "wal: " + std::to_string (frames) + " verified frames, " + std::to_string (commits) + " commits applied, then "
                         + std::to_string (before.walSize - lastCommitEnd) + " bytes of an unfinished write (uncommitted frames only) that are ignored";
                }
                else
                return refuse (SQLITE_CORRUPT, "wal_unverifiable: " + std::to_string (before.walSize - lastCommitEnd)
                                               + " bytes after the last verified commit cannot be proven obsolete (saved roots may be incomplete)"
                                               + (relPath.find ("userdata") != std::string::npos ? std::string()
                                                  : claimsCommit ? std::string (" [tail: a complete frame does not verify - committed data may be lost]") : std::string (" [tail: uncommitted frames only]")));
            }
            if (! (uncommittedTailIgnored && interrupted && lastCommitEnd != before.walSize && info.find ("unfinished write") != std::string::npos))
            info = "wal: " + std::to_string (frames) + " verified frames, " + std::to_string (commits) + " commits applied, "
                 + (interrupted ? "then an interrupted commit (" + std::to_string (before.walSize - lastCommitEnd) + " bytes) that is ignored (commit-intent record)"
                                : std::string ("ends with a verified commit"));
            }
        }
    }
    catch (const std::bad_alloc&) { return refuse (SQLITE_NOMEM, "bootstrap_out_of_memory"); }
    // 4. one budgeted image: main file + committed pages, deserialized in place (no second copy) - or, when the image
    // does not fit the budget (N20 R25-05: an intact library above it must still open), the same pages streamed
    const std::uint64_t imageSize = dbPages * pageSize;
    if (imageSize == 0) return refuse (SQLITE_TOOBIG, "store_exceeds_bootstrap_budget");
    auto checkUnchanged = [&]() -> DbResult
    {   // 5. the files must be exactly as they were when the read started
        Fingerprint after; after.mainPresent = true; after.walPresent = before.walPresent; after.intentPresent = before.intentPresent;
        if (! fingerprintOf (main, true, after.mainVol, after.mainIdx, after.mainSize, after.mainMtime)
            || ! fingerprintOf (wal, after.walPresent, after.walVol, after.walIdx, after.walSize, after.walMtime)
            || ! fingerprintOf (intentF, after.intentPresent, after.intentVol, after.intentIdx, after.intentSize, after.intentMtime) || ! (after == before))
            return refuse (SQLITE_BUSY, "store_changed_during_snapshot");
        Fingerprint byPath;
        if (auto r = fingerprint (reg, rootId, relPath, byPath); ! r.ok || ! (byPath == before)) return refuse (SQLITE_BUSY, "store_changed_during_snapshot");
        return {};
    };
    const std::uint64_t checkBitmap = dbPages / 8 + 2 * (std::uint64_t) pageSize;   // N22 R28-02: quick_check's page bitmap
    const bool fits = ! testForceStreamedSnapshot && imageSize <= budget && imageSize + committed.size() * 64 + pageSize + checkBitmap <= budget;
    if (fits)
    {
    auto* img = (std::uint8_t*) budgetedAlloc (imageSize);
    if (! img) return refuse (SQLITE_NOMEM, "bootstrap_out_of_memory");
    bool owned = true;
    struct Guard { std::uint8_t*& p; bool& own; ~Guard() { if (own) sqlite3_free (p); } } guard { img, owned };
    const std::uint64_t fromMain = std::min (imageSize, before.mainSize);
    if (! main.readAt (0, img, (size_t) fromMain)) return refuse (SQLITE_IOERR, "short_read");
    if (imageSize > fromMain) std::memset (img + fromMain, 0, (size_t) (imageSize - fromMain));
    for (auto& [pgno, at] : committed)
        if (pgno <= dbPages && ! wal.readAt (at, img + (std::uint64_t) (pgno - 1) * pageSize, pageSize)) return refuse (SQLITE_IOERR, "short_read");
    if (auto c = checkUnchanged(); ! c.ok) return c;
    img[18] = 1; img[19] = 1;                                  // private copy: rollback-journal format for the in-memory image
    if (sqlite3_open_v2 (":memory:", &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) { close(); return refuse (SQLITE_CANTOPEN, "snapshot_open_failed"); }
    owned = false;                                             // SQLite owns the buffer from here (freed on close)
    if (const int rc = sqlite3_deserialize (db_, "main", img, (sqlite3_int64) imageSize, (sqlite3_int64) imageSize, SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY); rc != SQLITE_OK)
    { close(); return refuse (rc, "snapshot_deserialize_failed"); }
    }
    else
    {   // streamed: the frame index + a bounded page cache (4 MiB) + one page must fit the budget
        // memory: the frame index + one page + SQLite's page cache - 4 MiB, or a quarter of a smaller budget (N22)
        const std::uint64_t streamCache = std::min<std::uint64_t> (4ull << 20, budget / 4);
        if (committed.size() * 64 + pageSize + streamCache + checkBitmap > budget || streamCache < 64 * pageSize) return refuse (SQLITE_TOOBIG, "store_exceeds_bootstrap_budget");
        if (void* probe = budgetedAlloc (pageSize)) sqlite3_free (probe); else return refuse (SQLITE_NOMEM, "bootstrap_out_of_memory");
        if (! snapVfsReady()) return refuse (SQLITE_CANTOPEN, "snapshot_vfs_unavailable");
        snapSrc->mainSize = before.mainSize; snapSrc->dbBytes = imageSize; snapSrc->pageSize = (std::uint32_t) pageSize;
        snapSrc->walPresent = before.walPresent;
        snapSrc->mVol = before.mainVol; snapSrc->mIdx = before.mainIdx; snapSrc->mSize = before.mainSize; snapSrc->mMtime = before.mainMtime;
        snapSrc->wVol = before.walVol; snapSrc->wIdx = before.walIdx; snapSrc->wSize = before.walSize; snapSrc->wMtime = before.walMtime;
        for (auto it = committed.begin(); it != committed.end();) { if (it->first > dbPages) it = committed.erase (it); else ++it; }
        snapSrc->committed = std::move (committed);            // (R28 nit: no second copy of the frame index)
        const std::string name = kSnapPrefix + std::to_string (++snapSeq);
        { std::lock_guard<std::mutex> g (snapMu); snapRegistry[name] = snapSrc.get(); }
        snap_ = snapSrc; snapName_ = name;                     // released in close(), after the connection
        if (sqlite3_open_v2 (name.c_str(), &db_, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, "sld-snapshot") != SQLITE_OK) { close(); return refuse (SQLITE_CANTOPEN, "snapshot_open_failed"); }
        exec ("PRAGMA temp_store=MEMORY; PRAGMA cache_size=-" + std::to_string (streamCache / 1024) + "; PRAGMA query_only=ON; PRAGMA trusted_schema=OFF;");
        // every page is read once now (the check below), and THEN the files must be unchanged - as for the image
        std::vector<Row> ok; query ("PRAGMA quick_check", {}, ok);
        if (ok.empty() || ! std::holds_alternative<std::string> (ok[0][0]) || std::get<std::string> (ok[0][0]) != "ok")
        {   // N20 R27-01: a check that failed because the files changed meanwhile is "changed", not damage
            if (auto c = checkUnchanged(); ! c.ok || ! snapSrc->unchanged()) { close(); return refuse (SQLITE_BUSY, "store_changed_during_snapshot"); }
            close(); return refuse (SQLITE_CORRUPT, "snapshot_corrupt");
        }
        if (auto c = checkUnchanged(); ! c.ok) { close(); return c; }
        info += " (streamed: " + std::to_string (imageSize >> 20) + " MiB above the " + std::to_string (budget >> 20) + " MiB in-memory budget)";
    }
    path_ = p;
    exec ("PRAGMA query_only=ON; PRAGMA trusted_schema=OFF;");
    if (fits)                                                  // (the streamed path checked every page above)
    {
        std::vector<Row> ok; query ("PRAGMA quick_check", {}, ok);
        if (ok.empty() || ! std::holds_alternative<std::string> (ok[0][0]) || std::get<std::string> (ok[0][0]) != "ok") { close(); return refuse (SQLITE_CORRUPT, "snapshot_corrupt"); }
    }
    if (walInfo) *walInfo = info;
    if (fpOut) *fpOut = before;
    return {};
}

DbResult Db::openMemory()
{
    std::lock_guard<std::recursive_mutex> own (own_);
    close();
    if (sqlite3_open_v2 (":memory:", &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) { close(); return { false, SQLITE_CANTOPEN, "memory_open_failed" }; }
    sqlite3_extended_result_codes (db_, 1);
    path_.clear();
    return exec ("PRAGMA temp_store=MEMORY; PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF;");
}

// ---- StoreLock
std::unique_ptr<StoreLock> StoreLock::acquire (const std::string& dbPath, std::string& error)
{
    std::unique_ptr<StoreLock> l (new StoreLock());
#ifdef _WIN32
    const int n = MultiByteToWideChar (CP_UTF8, 0, dbPath.c_str(), -1, nullptr, 0);
    std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, dbPath.c_str(), -1, w.data(), n);
    HANDLE h = CreateFileW (w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    // WO-L-D15: "store_in_use" only when another holder has the lock; any other failure says what failed
    if (h == INVALID_HANDLE_VALUE) { const DWORD e = GetLastError(); error = e == ERROR_SHARING_VIOLATION ? "store_lock_failed (sharing violation)" : "store_unreadable (open error " + std::to_string (e) + ")"; return nullptr; }
    OVERLAPPED ov {}; ov.Offset = 0; ov.OffsetHigh = 0x7FFF0000;   // far beyond SQLite's lock bytes and any file size
    if (! LockFileEx (h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov))
    {
        const DWORD e = GetLastError(); CloseHandle (h);
        error = e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING ? std::string ("store_in_use") : "store_lock_failed (lock error " + std::to_string (e) + ")";
        return nullptr;
    }
    l->native_ = (std::intptr_t) h;
#else
    const int fd = ::open (dbPath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { error = std::string ("store_unreadable (") + std::strerror (errno) + ")"; return nullptr; }
    if (::flock (fd, LOCK_EX | LOCK_NB) != 0)
    {   // WO-L-D15: "store_in_use" only when another holder has the lock (EWOULDBLOCK); ENOLCK etc. say what failed
        const int e = errno; ::close (fd);
        error = e == EWOULDBLOCK ? std::string ("store_in_use") : std::string ("store_lock_failed (") + std::strerror (e) + ")";
        return nullptr;
    }
    l->native_ = fd;
#endif
    return l;
}

StoreLock::~StoreLock()
{
#ifdef _WIN32
    if (native_ != -1) CloseHandle ((HANDLE) native_);   // closing the handle releases the lock
#else
    if (native_ >= 0) ::close ((int) native_);
#endif
}

// ---- DataFolderLock (WO-L-D15)
bool DataFolderLock::testForceCreateFailure = false;

DataFolderLock::Result DataFolderLock::acquire (const std::string& dataDir, const std::function<void (const char*)>& op, bool create,
                                                const fs::FileIdentity* dirId)
{
    auto log = [&] (const char* what) { if (op) op (what); };
    Result res;
    std::unique_ptr<DataFolderLock> l (new DataFolderLock());
#ifdef _WIN32
    std::string path = dataDir;
    if (! path.empty() && path.back() != '\\' && path.back() != '/') path += '\\';
    path += kName;
    const int n = MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, w.data(), n);
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 3 && h == INVALID_HANDLE_VALUE; ++attempt)
    {
        // an existing artefact (never through a link: the reparse point itself is opened and then refused)
        // (read-write, for the first-start mark; a read-only file is still locked through a read handle)
        h = CreateFileW (w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED)
            h = CreateFileW (w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            BY_HANDLE_FILE_INFORMATION bi {};
            if (! GetFileInformationByHandle (h, &bi) || (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
            { CloseHandle (h); res.outcome = Outcome::CannotOpen; res.detail = "the lock file is not a plain file"; return res; }
            log ("artefact_open");
            break;
        }
        const DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND) { res.outcome = Outcome::CannotOpen; res.detail = "open error " + std::to_string (e); return res; }
        if (! create) { log ("artefact_absent"); res.outcome = Outcome::Absent; return res; }
        if (testForceCreateFailure) { log ("artefact_create_failed"); res.outcome = Outcome::CannotCreate; res.detail = "create error (test)"; return res; }
        h = CreateFileW (w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) { log ("artefact_create"); break; }
        const DWORD c = GetLastError();
        if (c == ERROR_FILE_EXISTS || c == ERROR_ALREADY_EXISTS) continue;      // created meanwhile by another starter: open it
        log ("artefact_create_failed");
        const bool clear = c == ERROR_ACCESS_DENIED || c == ERROR_WRITE_PROTECT || c == ERROR_DISK_FULL || c == ERROR_HANDLE_DISK_FULL;
        res.outcome = clear ? Outcome::CannotCreate : Outcome::Indeterminate; res.detail = "create error " + std::to_string (c);
        return res;
    }
    if (h == INVALID_HANDLE_VALUE) { res.outcome = Outcome::Indeterminate; res.detail = "the lock file kept changing"; return res; }
    log ("data_lock_attempt");
    OVERLAPPED ov {};
    if (! LockFileEx (h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov))
    {
        const DWORD e = GetLastError();
        CloseHandle (h);
        log ("data_lock_refused");
        res.outcome = e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING ? Outcome::InUse : Outcome::Indeterminate;
        res.detail = e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING ? "data_folder_in_use" : "lock error " + std::to_string (e);
        return res;
    }
    l->native_ = (std::intptr_t) h;
    l->path_ = path; l->dir_ = dataDir;
    (void) dirId;
#else
    const std::string path = dataDir + (! dataDir.empty() && dataDir.back() == '/' ? "" : "/") + kName;
    struct DirFd { int fd = -1; ~DirFd() { if (fd >= 0) ::close (fd); } } dir;
    dir.fd = ::open (dataDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir.fd < 0) { res.outcome = Outcome::Indeterminate; res.detail = std::string ("the data folder cannot be opened: ") + std::strerror (errno); return res; }
    if (dirId)
    {
        struct stat ds {};
        if (::fstat (dir.fd, &ds) != 0 || (std::uint64_t) ds.st_dev != dirId->volume || (std::uint64_t) ds.st_ino != dirId->idLow)
        { res.outcome = Outcome::Indeterminate; res.detail = "the data folder changed while it was being opened"; return res; }
    }
    for (int relock = 0; ; ++relock)
    {
    int fd = -1;
    for (int attempt = 0; attempt < 3 && fd < 0; ++attempt)
    {
        // an existing artefact: never through a link, never blocking on a FIFO, a plain file only
        // (read-write, for the first-start mark; a read-only file is still locked through a read descriptor)
        fd = ::openat (dir.fd, kName, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0 && (errno == EACCES || errno == EROFS)) fd = ::openat (dir.fd, kName, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0)
        {
            struct stat st {};
            if (::fstat (fd, &st) != 0 || ! S_ISREG (st.st_mode))
            { ::close (fd); res.outcome = Outcome::CannotOpen; res.detail = "the lock file is not a plain file"; return res; }
            log ("artefact_open");
            break;
        }
        if (errno != ENOENT) { res.outcome = Outcome::CannotOpen; res.detail = std::strerror (errno); return res; }
        if (! create) { log ("artefact_absent"); res.outcome = Outcome::Absent; return res; }
        if (testForceCreateFailure) { log ("artefact_create_failed"); res.outcome = Outcome::CannotCreate; res.detail = "Permission denied (test)"; return res; }
        fd = ::openat (dir.fd, kName, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) { log ("artefact_create"); break; }
        const int c = errno;
        if (c == EEXIST) continue;                                            // created meanwhile by another starter: open it
        log ("artefact_create_failed");
        const bool clear = c == EACCES || c == EPERM || c == EROFS || c == ENOSPC || c == EDQUOT;
        res.outcome = clear ? Outcome::CannotCreate : Outcome::Indeterminate; res.detail = std::strerror (c);
        return res;
    }
    if (fd < 0) { res.outcome = Outcome::Indeterminate; res.detail = "the lock file kept changing"; return res; }
    log ("data_lock_attempt");
    if (::flock (fd, LOCK_EX | LOCK_NB) != 0)
    {
        const int e = errno;
        ::close (fd);
        log ("data_lock_refused");
        res.outcome = e == EWOULDBLOCK ? Outcome::InUse : Outcome::Indeterminate;
        res.detail = e == EWOULDBLOCK ? "data_folder_in_use" : std::strerror (e);
        return res;
    }
    // the path must still name the file now locked: one that was unlinked or replaced meanwhile is let go (retried)
    struct stat held {}, named {};
    if (::fstat (fd, &held) == 0 && ::fstatat (dir.fd, kName, &named, AT_SYMLINK_NOFOLLOW) == 0 && held.st_dev == named.st_dev && held.st_ino == named.st_ino)
    {   // and the data folder itself (the same verified descriptor): a holder of an artefact unlinked or replaced later
        // still holds the folder, so a second starter that locks a replacement artefact is refused here
        if (::flock (dir.fd, LOCK_EX | LOCK_NB) != 0)
        {
            const int e = errno;
            ::close (fd);
            log ("data_lock_refused");
            res.outcome = e == EWOULDBLOCK ? Outcome::InUse : Outcome::Indeterminate;
            res.detail = e == EWOULDBLOCK ? "data_folder_in_use" : std::strerror (e);
            return res;
        }
        l->native_ = fd; l->path_ = path; l->dir_ = dataDir; l->dirFd_ = dir.fd; dir.fd = -1; break;
    }
    ::close (fd);
    log ("artefact_replaced");
    if (relock >= 3) { res.outcome = Outcome::Indeterminate; res.detail = "the lock file kept changing"; return res; }
    }
#endif
    log ("data_lock_held");
    res.outcome = Outcome::Held;
    res.lock = std::move (l);
    return res;
}

bool DataFolderLock::setFirstStartPending (bool pending, std::string& error) const
{
#ifdef _WIN32
    const HANDLE h = (HANDLE) native_;
    LARGE_INTEGER zero {};
    DWORD n = 0;
    const bool ok = h != INVALID_HANDLE_VALUE && SetFilePointerEx (h, zero, nullptr, FILE_BEGIN)
                    && (pending ? (WriteFile (h, "1", 1, &n, nullptr) && n == 1) : (bool) SetEndOfFile (h)) && FlushFileBuffers (h);
    if (! ok) error = "lock file cannot be written (error " + std::to_string (GetLastError()) + ")";
    return ok;
#else
    const int fd = (int) native_;
    const bool ok = fd >= 0 && (pending ? ::pwrite (fd, "1", 1, 0) == 1 : ::ftruncate (fd, 0) == 0) && ::fsync (fd) == 0;
    if (! ok) error = std::string ("lock file cannot be written (") + std::strerror (errno) + ")";
    return ok;
#endif
}

bool DataFolderLock::firstStartPending() const
{
#ifdef _WIN32
    LARGE_INTEGER sz {};
    return native_ != -1 && GetFileSizeEx ((HANDLE) native_, &sz) && sz.QuadPart > 0;
#else
    struct stat st {};
    return native_ >= 0 && ::fstat ((int) native_, &st) == 0 && st.st_size > 0;
#endif
}

bool DataFolderLock::isArtefactFile (const std::string& p) const
{
#ifdef _WIN32
    if (native_ == -1) return false;
    const int n = MultiByteToWideChar (CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
    std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, p.c_str(), -1, w.data(), n);
    HANDLE h = CreateFileW (w.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION a {}, b {};
    const bool same = GetFileInformationByHandle (h, &a) && GetFileInformationByHandle ((HANDLE) native_, &b) && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber
                      && a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
    CloseHandle (h);
    return same;
#else
    struct stat a {}, b {};
    return native_ >= 0 && ::lstat (p.c_str(), &a) == 0 && ::fstat ((int) native_, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
}

bool DataFolderLock::createEmpty (const std::string& name, std::string& error) const
{
#ifdef _WIN32
    std::string p = dir_;
    if (! p.empty() && p.back() != '\\' && p.back() != '/') p += '\\';
    p += name;
    const int n = MultiByteToWideChar (CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
    std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, p.c_str(), -1, w.data(), n);
    HANDLE h = CreateFileW (w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = GetLastError() == ERROR_FILE_EXISTS ? "store_appeared_during_first_start" : "store_create_failed"; return false; }
    CloseHandle (h);
#else
    if (dirFd_ < 0) { error = "store_create_failed"; return false; }
    const int fd = ::openat (dirFd_, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);   // in the verified folder
    if (fd < 0) { error = errno == EEXIST ? "store_appeared_during_first_start" : "store_create_failed"; return false; }
    ::close (fd);
#endif
    return true;
}

DataFolderLock::~DataFolderLock()
{
#ifdef _WIN32
    if (native_ != -1) CloseHandle ((HANDLE) native_);   // closing the handle releases the lock
#else
    if (native_ >= 0) ::close ((int) native_);
    if (dirFd_ >= 0) ::close (dirFd_);
#endif
}

std::int64_t Db::walBytes() const
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (path_.empty()) return 0;
    std::error_code ec;
    const auto u8 = path_ + "-wal";
    const auto n = std::filesystem::file_size (std::filesystem::path (std::u8string (u8.begin(), u8.end())), ec);
    return ec ? 0 : (std::int64_t) n;
}

// N20 R2-07 / R3-12: waits at most waitMs for active readers; then the attempt is BUSY and simply skipped
Db::Checkpoint Db::checkpointBounded (int waitMs)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (sticky_.load()) { Checkpoint f; f.rc = SQLITE_INTERRUPT; return f; }
    if (! syncUnsyncedCheckpoint()) { Checkpoint f; f.rc = SQLITE_IOERR; return f; }   // N20 R26-01
    // A TRUNCATE checkpoint can reset the WAL only in a moment with no reader on an old snapshot. With no wait at all
    // (R2-07 first attempt) a steady stream of Discover queries meant that moment was never caught and the WAL grew to
    // 228 MB at 100k files; an unbounded wait would stall the scan behind readers. A short bounded wait catches a gap.
    Checkpoint c;
    if (! db_) { c.rc = SQLITE_MISUSE; return c; }
    sqlite3_busy_timeout (db_, waitMs < 0 ? 0 : waitMs);
    const int mode = ckptMode();   // N22 R31-01: PASSIVE while a failed TRUNCATE may have restarted the WAL in memory
    c.rc = sqlite3_wal_checkpoint_v2 (db_, "main", mode, &c.logFrames, &c.checkpointed);
    sqlite3_busy_timeout (db_, kBusyTimeoutMs);
    const int raw = c.rc;
    if (c.rc == SQLITE_BUSY) { c.busy = 1; c.rc = SQLITE_OK; }
    afterCheckpoint (mode == SQLITE_CHECKPOINT_TRUNCATE ? raw : SQLITE_OK);
    return c;
}

Db::Checkpoint Db::checkpoint()
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (sticky_.load()) { Checkpoint f; f.rc = SQLITE_INTERRUPT; return f; }
    if (! syncUnsyncedCheckpoint()) { Checkpoint f; f.rc = SQLITE_IOERR; return f; }   // N20 R26-01
    Checkpoint c;
    if (! db_) { c.rc = SQLITE_MISUSE; return c; }
    const int mode = ckptMode();   // N22 R31-01: PASSIVE while a failed TRUNCATE may have restarted the WAL in memory
    c.rc = sqlite3_wal_checkpoint_v2 (db_, "main", mode, &c.logFrames, &c.checkpointed);
    const int raw = c.rc;
    if (c.rc == SQLITE_BUSY) { c.busy = 1; c.rc = SQLITE_OK; }
    afterCheckpoint (mode == SQLITE_CHECKPOINT_TRUNCATE ? raw : SQLITE_OK);
    return c;
}

DbResult Db::verifyFiles() const
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (! db_) return { false, 0, "not open" };
    if (! reg_) return {};                                          // read-only bootstrap connection
    if (! lock_ || ! lock_->stillValid()) return { false, 0, "db_directory_moved" };
    std::string p;
    if (auto r = validatedDbPath (*reg_, rootId_, rel_, p); ! r.ok) return { false, 0, "db_files_invalid: " + r.message };
    if (p != path_) return { false, 0, "db_path_changed" };
    return {};
}

DbResult Db::exec (const std::string& sql)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (! db_) return { false, SQLITE_MISUSE, "not open" };
    if (refused (sql)) return { false, SQLITE_INTERRUPT, "interrupted (quit)" };
    if (! intent_)
    {
        char* err = nullptr;
        const int rc = sqlite3_exec (db_, sql.c_str(), nullptr, nullptr, &err);
        DbResult r { rc == SQLITE_OK, rc, err ? err : "" };
        if (err) sqlite3_free (err);
        return r;
    }
    // with a commit-intent record: statement by statement, so each one that may write is armed first (armIfWriting)
    DbResult r;
    const bool openedHere = sqlite3_get_autocommit (db_) != 0;
    const char* at = sql.c_str();
    while (at && *at)
    {
        sqlite3_stmt* st = nullptr; const char* tail = nullptr;
        int rc = sqlite3_prepare_v2 (db_, at, -1, &st, &tail);
        if (rc != SQLITE_OK) { r = { false, rc, sqlite3_errmsg (db_) }; break; }
        at = tail;
        if (! st) continue;                                                   // whitespace or a comment
        if (! armIfWriting (st))
        {   // refused: a transaction this call began is rolled back (never left open behind the caller) - R22-03
            sqlite3_finalize (st); r = { false, SQLITE_IOERR, intentRefusal() };
            if (openedHere && sqlite3_get_autocommit (db_) == 0) sqlite3_exec (db_, "ROLLBACK", nullptr, nullptr, nullptr);
            break;
        }
        while ((rc = sqlite3_step (st)) == SQLITE_ROW) {}
        if (rc != SQLITE_DONE) { r = { false, rc, sqlite3_errmsg (db_) }; sqlite3_finalize (st); afterCall (false); break; }
        sqlite3_finalize (st);
        afterCall (true);
    }
    if (! r.ok) afterCall (false);
    return r;
}

namespace
{
int bindAll (sqlite3_stmt* st, const Row& params)
{
    for (size_t i = 0; i < params.size(); ++i)
    {
        const int idx = (int) i + 1; int rc = SQLITE_OK;
        const auto& v = params[i];
        if (std::holds_alternative<std::monostate> (v)) rc = sqlite3_bind_null (st, idx);
        else if (auto* n = std::get_if<std::int64_t> (&v)) rc = sqlite3_bind_int64 (st, idx, *n);
        else if (auto* d = std::get_if<double> (&v)) rc = sqlite3_bind_double (st, idx, *d);
        else { const auto& s = std::get<std::string> (v); rc = sqlite3_bind_text (st, idx, s.data(), (int) s.size(), SQLITE_TRANSIENT); }
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}
} // namespace

DbResult Db::queryInterruptible (const std::string& sql, const Row& params, std::vector<Row>& out, const std::function<bool()>& stop)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (! db_) { out.clear(); return { false, SQLITE_MISUSE, "not open" }; }
    struct Guard
    {
        sqlite3* d;
        ~Guard() { sqlite3_progress_handler (d, 0, nullptr, nullptr); }
    } guard { db_ };
    if (stop) sqlite3_progress_handler (db_, 1000, [] (void* p) { return (*static_cast<const std::function<bool()>*> (p))() ? 1 : 0; },
                                        const_cast<void*> (static_cast<const void*> (&stop)));
    return query (sql, params, out);
}

DbResult Db::query (const std::string& sql, const Row& params, std::vector<Row>& out, std::vector<std::string>* columns)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    out.clear();
    if (! db_) return { false, SQLITE_MISUSE, "not open" };
    if (refused (sql)) return { false, SQLITE_INTERRUPT, "interrupted (quit)" };
    sqlite3_stmt* st = nullptr;
    int rc = sqlite3_prepare_v2 (db_, sql.c_str(), -1, &st, nullptr);
    if (rc != SQLITE_OK) return { false, rc, sqlite3_errmsg (db_) };
    if (! armIfWriting (st)) { sqlite3_finalize (st); return { false, SQLITE_IOERR, intentRefusal() }; }
    rc = bindAll (st, params);
    if (rc != SQLITE_OK) { DbResult b { false, rc, sqlite3_errmsg (db_) }; sqlite3_finalize (st); afterCall (false); return b; }
    const int nc = sqlite3_column_count (st);
    if (columns) { columns->clear(); for (int c = 0; c < nc; ++c) columns->push_back (sqlite3_column_name (st, c)); }
    while ((rc = sqlite3_step (st)) == SQLITE_ROW)
    {
        Row row; row.reserve ((size_t) nc);
        for (int c = 0; c < nc; ++c)
        {
            switch (sqlite3_column_type (st, c))
            {
                case SQLITE_INTEGER: row.emplace_back ((std::int64_t) sqlite3_column_int64 (st, c)); break;
                case SQLITE_FLOAT: row.emplace_back (sqlite3_column_double (st, c)); break;
                case SQLITE_NULL: row.emplace_back (std::monostate {}); break;
                default:
                {
                    const auto* t = reinterpret_cast<const char*> (sqlite3_column_text (st, c));
                    row.emplace_back (std::string (t ? t : "", (size_t) sqlite3_column_bytes (st, c)));
                }
            }
        }
        out.push_back (std::move (row));
    }
    DbResult r { rc == SQLITE_DONE, rc, rc == SQLITE_DONE ? "" : sqlite3_errmsg (db_) };
    sqlite3_finalize (st);
    afterCall (r.ok);
    return r;
}

DbResult Db::run (const std::string& sql, const Row& params)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    std::vector<Row> ignore; return query (sql, params, ignore);
}

std::int64_t Db::totalChanges() const { std::lock_guard<std::recursive_mutex> own (own_); return db_ ? (std::int64_t) sqlite3_total_changes64 (db_) : 0; }
std::int64_t Db::lastInsertId() const { std::lock_guard<std::recursive_mutex> own (own_); return db_ ? (std::int64_t) sqlite3_last_insert_rowid (db_) : 0; }

std::optional<std::int64_t> Db::scalarInt (const std::string& sql, const Row& params)
{
    std::lock_guard<std::recursive_mutex> own (own_);
    std::vector<Row> rows;
    if (! query (sql, params, rows).ok || rows.empty() || rows[0].empty()) return std::nullopt;
    if (auto* n = std::get_if<std::int64_t> (&rows[0][0])) return *n;
    return std::nullopt;
}

bool Db::inTransaction() const { std::lock_guard<std::recursive_mutex> own (own_); return db_ != nullptr && sqlite3_get_autocommit (db_) == 0; }

Db::Tx::Tx (Db& d) : db_ (d), hold_ (d.own_)
{
    if (! db_.isOpen()) { begin_ = { false, SQLITE_MISUSE, "not open" }; return; }
    if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; }
    begin_ = db_.exec ("BEGIN IMMEDIATE");
    active_ = begin_.ok && db_.inTransaction();
    if (begin_.ok && ! active_) begin_ = { false, SQLITE_ERROR, "begin_not_effective" };
}

Db::Tx::~Tx() { if (active_) rollback(); restoreSync(); }


Db::ReadTx::ReadTx (Db& d) : db_ (d), hold_ (d.own_)
{
    if (! db_.isOpen()) { begin_ = { false, SQLITE_MISUSE, "not open" }; return; }
    if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; }
    begin_ = db_.exec ("BEGIN");
    active_ = begin_.ok;
}
Db::ReadTx::~ReadTx() { if (active_ && db_.inTransaction()) db_.exec ("COMMIT"); }

DbResult Db::Tx::commit()
{
    if (! active_) return { false, begin_.code ? begin_.code : SQLITE_MISUSE, "no_owned_transaction: " + begin_.message };
    auto r = db_.exec ("COMMIT");
    if (r.ok) { active_ = false; restoreSync(); if (hold_.owns_lock()) hold_.unlock(); return r; }
    // a failed COMMIT (e.g. SQLITE_BUSY / SQLITE_FULL) may leave the transaction open: roll it back so nothing half-done stays
    if (db_.inTransaction()) db_.exec ("ROLLBACK");
    active_ = false;
    restoreSync();                                             // R26-02 (the lock is released only by ~Tx, after this)
    return r;
}

DbResult Db::Tx::rollback()
{
    if (! active_) return { false, SQLITE_MISUSE, "no_owned_transaction" };
    active_ = false;
    struct Release { Tx& t; ~Release() { t.restoreSync(); if (t.hold_.owns_lock()) t.hold_.unlock(); } } release { *this };   // R26-02: full sync before release
    if (! db_.inTransaction()) return { false, SQLITE_ERROR, "transaction_already_ended" };   // e.g. SQLite rolled back on error
    return db_.exec ("ROLLBACK");
}
} // namespace sld::store

// ---------------------------------------------------------------------------------------------------------------------
// N20 bounded saves (design v2 4.1, reviewed with experiments: evidence/design-review-1): the commit-intent record
namespace sld::store
{
namespace
{
std::uint32_t crc32Of (const std::uint8_t* p, size_t n)
{
    std::uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) { c ^= p[i]; for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); }
    return ~c;
}
void put32 (std::uint8_t* p, std::uint32_t v) { p[0] = (std::uint8_t) (v >> 24); p[1] = (std::uint8_t) (v >> 16); p[2] = (std::uint8_t) (v >> 8); p[3] = (std::uint8_t) v; }
void put64 (std::uint8_t* p, std::uint64_t v) { put32 (p, (std::uint32_t) (v >> 32)); put32 (p + 4, (std::uint32_t) v); }
std::uint64_t be64 (const std::uint8_t* p) { return (std::uint64_t) be32 (p) << 32 | be32 (p + 4); }
const std::uint8_t kIntentMagic[8] = { 'S', 'L', 'D', 'I', 'N', 'T', 1, 0 };
} // namespace

bool Db::parseIntent (const std::uint8_t* b, size_t n, IntentRecord& r)
{
    r = {};
    if (n < 64 || std::memcmp (b, kIntentMagic, 8) != 0 || be32 (b + 8) != 1u || crc32Of (b, 56) != be32 (b + 56)) return false;
    r.valid = true; r.headerPresent = (be32 (b + 12) & 1u) != 0; r.walEnd = be64 (b + 16); r.salt1 = be32 (b + 24); r.salt2 = be32 (b + 28); r.seq = be64 (b + 32);
    return true;
}
void Db::encodeIntent (const IntentRecord& r, std::uint8_t out[64])
{
    std::memset (out, 0, 64);
    if (! r.valid) return;                                                     // a cleared record: all zero
    std::memcpy (out, kIntentMagic, 8); put32 (out + 8, 1u); put32 (out + 12, r.headerPresent ? 1u : 0u);
    put64 (out + 16, r.walEnd); put32 (out + 24, r.salt1); put32 (out + 28, r.salt2); put64 (out + 32, r.seq);
    put32 (out + 56, crc32Of (out, 56));
}

struct Db::Intent
{
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Intent() { if (h != INVALID_HANDLE_VALUE) CloseHandle (h); }
    void closeFile() { std::lock_guard<std::mutex> g (recordMu); if (h != INVALID_HANDLE_VALUE) CloseHandle (h); h = INVALID_HANDLE_VALUE; }
#else
    int fd = -1;
    ~Intent() { if (fd >= 0) ::close (fd); }
    void closeFile() { std::lock_guard<std::mutex> g (recordMu); if (fd >= 0) ::close (fd); fd = -1; }
#endif
    std::string walPath;
    std::uint64_t frameSize = 0, walEnd = 0, lastFileSize = 0;
    std::atomic<std::uint64_t> seq { 0 };                                     // N20 R25-01: read by prearm under recordMu
    std::string mainPath;
    std::mutex recordMu;                                                      // every write of the record file
    bool ckptDue = false, ckptUnsynced = false;                               // N20 R25-01: deferred checkpoint
    // N22 (R25 replacement, GPT N21 s.4): the next commit may be the first of a WAL generation (empty WAL, or a complete
    // checkpoint since the last commit). SQLite syncs the new WAL header INSIDE that commit (sqlite3WalFrames, ticket
    // ff5be73dee) - under the shared connection - so a deferred batch is never that commit (Db::Tx: openGeneration).
    // Conservative: set by every checkpoint this connection makes, cleared by every commit.
    bool genOpen = true;
    bool restarted = false;   // N22 R31-01: a TRUNCATE failed with the WAL not empty - SQLite may have restarted it in
                              // memory (salt1 + 1); until the next commit no TRUNCATE may run again (it would restart again)
    std::uint64_t commits = 0;                                                // N22 R29-01: commits seen by the wal hook
    bool syncFailed = false;   // N20 R27-02: a sync failed - for the rest of the session the WAL is never truncated or
                               // checkpointed away, and close keeps it (a retried fsync after a failure is not trusted)
    bool prearmed = false; std::uint64_t prearmWalEnd = 0, prearmSeq = 0;
    std::uint32_t salt1 = 0, salt2 = 0;
    bool headerPresent = false;
    int autockpt = 1000;
    bool inFlight = false, walHookSeen = false, needTruncate = false;
    int lastCkptRc = SQLITE_OK;
    bool deferNext = false, syncPending = false;                              // N20 R25-01: a deferred-sync commit
    std::uint64_t pendingSeq = 0;
    std::string disabled;                                                     // non-empty: writes refused (why)
    void disable (const std::string& why) { if (disabled.empty()) disabled = why; }   // the first reason stands (R22-05)

    bool writeRecord (const IntentRecord& r, bool sync = true, std::uint64_t onlyIfSeq = 0)
    {
        std::uint8_t b[64]; Db::encodeIntent (r, b);
        std::lock_guard<std::mutex> g (recordMu);
        if (onlyIfSeq && seq.load() != onlyIfSeq) return false;           // a newer record was armed meanwhile
#ifdef _WIN32
        OVERLAPPED ov {}; DWORD put = 0;
        if (h == INVALID_HANDLE_VALUE) return false;                       // L0c C1: closed with its Db (closeFile)
        return ::WriteFile (h, b, 64, &put, &ov) && put == 64 && (! sync || ::FlushFileBuffers (h));
#else
        if (fd < 0 || ::pwrite (fd, b, 64, 0) != 64) return false;          // L0c C1: closed with its Db (closeFile)
        return ! sync || ::fdatasync (fd) == 0;
#endif
    }
    // the -wal file's size and (if it has one) its header salts; false if it cannot be read
    bool readWal (std::uint64_t& size, bool& header, std::uint32_t& s1, std::uint32_t& s2) const
    {
        HeldFile w; const auto rc = w.open (walPath);
        size = 0; header = false;
        if (rc == OpenRc::Missing) return true;
#ifdef _WIN32
        if (rc == OpenRc::InUse)
        {   // our own connection writes it: read it without denying writes
            const int n = MultiByteToWideChar (CP_UTF8, 0, walPath.c_str(), -1, nullptr, 0);
            std::wstring ww ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, walPath.c_str(), -1, ww.data(), n);
            w.h = CreateFileW (ww.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (w.h == INVALID_HANDLE_VALUE) return false;
        }
        else
#endif
        if (rc != OpenRc::Ok) return false;
        std::uint64_t vol = 0, idx = 0; std::int64_t mt = 0;
        if (! w.stat (vol, idx, size, mt)) return false;
        if (size >= 32)
        {
            std::uint8_t wh[32];
            if (! w.readAt (0, wh, 32)) return false;
            header = true; s1 = be32 (wh + 16); s2 = be32 (wh + 20);
        }
        return true;
    }
    static bool syncPath (const std::string& path)
    {
#ifdef _WIN32
        const int n = MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring ww ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, ww.data(), n);
        HANDLE x = CreateFileW (ww.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (x == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
        const bool ok = ::FlushFileBuffers (x) != 0; CloseHandle (x); return ok;
#else
        const int f = ::open (path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (f < 0) return errno == ENOENT;
        const bool ok = ::fsync (f) == 0; ::close (f); return ok;
#endif
    }
    bool syncWal() const
    {
#ifdef _WIN32
        const int n = MultiByteToWideChar (CP_UTF8, 0, walPath.c_str(), -1, nullptr, 0);
        std::wstring ww ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, walPath.c_str(), -1, ww.data(), n);
        HANDLE x = CreateFileW (ww.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (x == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
        const bool ok = ::FlushFileBuffers (x) != 0; CloseHandle (x); return ok;
#else
        const int f = ::open (walPath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (f < 0) return errno == ENOENT;
        const bool ok = ::fsync (f) == 0; ::close (f); return ok;
#endif
    }
    // wal_checkpoint(TRUNCATE): every committed frame into the database, the WAL to zero bytes - then synced
    bool truncateNow (sqlite3* db)
    {
        if (syncFailed) return false;                                        // N20 R27-02
        int logFrames = -1, done = -1;
        if ((lastCkptRc = sqlite3_wal_checkpoint_v2 (db, "main", SQLITE_CHECKPOINT_TRUNCATE, &logFrames, &done)) != SQLITE_OK) return false;
        std::uint64_t size = 0; bool header = false; std::uint32_t a = 0, b = 0;
        if (! readWal (size, header, a, b) || size != 0) return false;
        if (! syncWal()) return false;
        walEnd = 0; headerPresent = false; salt1 = salt2 = 0; lastFileSize = 0; genOpen = true; restarted = false;
        return true;
    }
    // after an explicit checkpoint: a WAL SQLite truncated is synced and tracked as empty
    void resync (int rc = SQLITE_OK)
    {
        std::uint64_t size = 0; bool header = false; std::uint32_t a = 0, b = 0;
        if (! readWal (size, header, a, b)) { disable ("wal_unreadable_after_checkpoint"); return; }
        if (size != 0 && rc != SQLITE_OK && rc != SQLITE_BUSY && rc != SQLITE_LOCKED) restarted = true;
        if (size == 0) restarted = false;
        if (! restarted) genOpen = true;
        if (size < lastFileSize && ! syncWal()) { disable ("wal_sync_failed_after_truncation"); return; }
        lastFileSize = size;
        if (size == 0) { walEnd = 0; headerPresent = false; salt1 = salt2 = 0; }
        else if (size != walEnd) needTruncate = true;
    }
    IntentRecord current() { IntentRecord r; r.valid = true; r.headerPresent = headerPresent; r.walEnd = walEnd; r.salt1 = salt1; r.salt2 = salt2; r.seq = ++seq; return r; }
};

struct IntentHooks
{
    // after the commit is in the WAL (never returns an error: that would report a committed transaction as failed)
    static int onWal (void* p, sqlite3* db, const char* name, int nFrame)
    {
        auto* d = (Db*) p; auto& I = *d->intent_;
        I.walHookSeen = true; I.inFlight = false; I.genOpen = false; I.restarted = false; ++I.commits;
        I.walEnd = nFrame > 0 ? 32 + (std::uint64_t) nFrame * I.frameSize : 0;
        std::uint64_t size = 0; bool header = false; std::uint32_t a = 0, b = 0;
        if (! I.readWal (size, header, a, b)) I.disable ("wal_unreadable_after_commit");
        else
        {
            I.headerPresent = header; I.salt1 = a; I.salt2 = b;
            // a truncation SQLite made after this commit (journal_size_limit after a restart) is synced now (review v2 #3)
            // N22: not for a deferred commit - its record stays armed until the WAL (and so this truncation) is synced
            // without the connection (syncDeferred / the next write / close); rule (c) of the snapshot covers the gap
            if (size < I.lastFileSize && ! I.deferNext && ! I.syncWal()) I.disable ("wal_sync_failed_after_truncation");
            I.lastFileSize = size;
            if (size != I.walEnd) I.needTruncate = true;                         // a tail SQLite left (v2 re-check #2)
        }
        if (I.deferNext)
        {   // N20 R25-01: written but not yet synced - the record stays armed (it names where this commit started) until
            // syncDeferred() or the next write has synced the WAL; no checkpoint here (it would sync under the connection)
            I.syncPending = true; I.pendingSeq = I.seq.load();
            if (nFrame >= I.autockpt) I.ckptDue = true;
            return SQLITE_OK;
        }
        Db::IntentRecord cleared;
        if (! I.writeRecord (cleared)) I.disable ("commit_intent_clear_failed (disk full or I/O error)");
        if (nFrame >= I.autockpt) { int l = 0, c = 0; if (sqlite3_wal_checkpoint_v2 (db, name, SQLITE_CHECKPOINT_PASSIVE, &l, &c) != SQLITE_OK || c >= l) I.genOpen = true; }
        return SQLITE_OK;
    }
};

bool Db::commitIntentEnabled() const { std::lock_guard<std::recursive_mutex> own (own_); return intent_ != nullptr; }

DbResult Db::enableCommitIntent()
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (! db_) return { false, SQLITE_MISUSE, "not open" };
    if (intent_) return {};
    if (inTransaction()) return { false, SQLITE_MISUSE, "commit_intent_inside_transaction" };
    auto I = std::make_shared<Intent>();
    I->walPath = path_ + "-wal"; I->mainPath = path_;
    // read BEFORE the hook is installed (installing a wal hook makes the pragma read 0)
    { const auto a = scalarInt ("PRAGMA wal_autocheckpoint").value_or (1000); I->autockpt = a > 0 ? (int) a : 1000; }
    const auto pageSize = scalarInt ("PRAGMA page_size").value_or (0);
    if (pageSize < 512) return { false, SQLITE_CORRUPT, "page_size_unreadable" };
    I->frameSize = 24 + (std::uint64_t) pageSize;
    if (auto r = exec ("PRAGMA cache_spill=OFF"); ! r.ok) return r;          // frames only at COMMIT (R19-02)
    // (i) no tail when a commit starts: whatever a previous session left after its last commit is dropped by SQLite's own
    // recovery here, the committed frames are checkpointed, and the WAL is truncated and synced - before any write
    if (! I->truncateNow (db_))
    {
        if (I->lastCkptRc == SQLITE_BUSY || I->lastCkptRc == SQLITE_LOCKED) return { false, SQLITE_BUSY, "store_in_use" };
        // N20 R21-05: disk full or an I/O error - the library still opens (everything committed is readable, SQLite's
        // own recovery serves it), but nothing is written in this session: no write is ever armed, so no tail can arise
        I->disable ("the user data could not be prepared for writing (disk full or I/O error) - read only for this session");
    }
    // the record file: created if absent (an existing record is never zeroed here), opened once, kept for the session
    const std::string ip = path_ + "-intent";
#ifdef _WIN32
    {
        const int n = MultiByteToWideChar (CP_UTF8, 0, ip.c_str(), -1, nullptr, 0);
        std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, ip.c_str(), -1, w.data(), n);
        I->h = CreateFileW (w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (I->h == INVALID_HANDLE_VALUE)   // held by another instance's session (one writer): "in use", as SQLite says it
            return GetLastError() == ERROR_SHARING_VIOLATION ? DbResult { false, SQLITE_BUSY, "database is locked (its commit-intent file is in use by another process - another instance of the app?)" }
                                                             : DbResult { false, SQLITE_CANTOPEN, "commit_intent_open_failed" };
        BY_HANDLE_FILE_INFORMATION bi {};
        if (! GetFileInformationByHandle (I->h, &bi) || (bi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || bi.nNumberOfLinks != 1)
            return { false, SQLITE_CANTOPEN, "commit_intent_not_a_plain_file" };
        const std::uint64_t size = (std::uint64_t) bi.nFileSizeHigh << 32 | bi.nFileSizeLow;
        if (size < 64 && I->disabled.empty() && ! I->writeRecord (IntentRecord {})) I->disable ("commit_intent_create_failed (disk full or I/O error) - read only for this session");
    }
#else
    I->fd = ::open (ip.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (I->fd < 0) return { false, SQLITE_CANTOPEN, "commit_intent_open_failed" };
    {
        struct stat st {};
        if (::fstat (I->fd, &st) != 0 || ! S_ISREG (st.st_mode) || st.st_nlink != 1) return { false, SQLITE_CANTOPEN, "commit_intent_not_a_plain_file" };
        if (st.st_size < 64)
        {
            if (I->disabled.empty() && ! I->writeRecord (IntentRecord {})) I->disable ("commit_intent_create_failed (disk full or I/O error) - read only for this session");
            const auto slash = ip.find_last_of ('/');
            const int dfd = ::open (slash == std::string::npos ? "." : ip.substr (0, slash).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dfd >= 0) { ::fsync (dfd); ::close (dfd); }
        }
    }
#endif
    intent_ = std::move (I);
    sqlite3_wal_hook (db_, &IntentHooks::onWal, this);
    if (auto v = verifyFiles(); ! v.ok) { sqlite3_wal_hook (db_, nullptr, nullptr); intent_.reset(); return v; }
    return {};
}

// N20 v2 (post-review): the record is ARMED before the first statement that may write a frame - any statement that is
// not read-only, and every statement while a write transaction is open (it may be the COMMIT). SQLite writes frames only
// while executing such a statement (a COMMIT, an autocommit write, or a cache spill inside a write transaction), so the
// record is durable before any frame of the transaction. (Arming here, not in a commit hook: a commit hook can be
// replaced by any other user of the connection - sqlite3_commit_hook has one slot - and the record must not depend on it.)
bool Db::armIfWriting (sqlite3_stmt* st)
{
    if (! intent_ || ! db_ || ! st) return true;
    auto& I = *intent_;
    if (I.inFlight) return true;
    if (sqlite3_stmt_readonly (st) && sqlite3_txn_state (db_, "main") != SQLITE_TXN_WRITE) return true;
    if (! I.disabled.empty())
    {   // writes stopped (reported). Statements that cannot put a frame in the WAL by themselves still run: transaction
        // control (a COMMIT has nothing to write when every write inside was refused) and connection-setting pragmas
        if (sqlite3_stmt_readonly (st)) return true;                          // a read (e.g. a backup inside BEGIN IMMEDIATE) - R22-04
        // N20 R23-02: otherwise only the WHOLE statement may be transaction control or a connection-setting pragma - no
        // leading comment, nothing else (a keyword inside a comment must never admit the statement behind it)
        const char* t = sqlite3_sql (st);
        while (t && std::isspace ((unsigned char) *t)) ++t;                // (a later statement of a string starts after "; ")
        if (! t || ! std::isalpha ((unsigned char) *t)) return false;
        std::vector<std::string> words; std::string w;
        for (const char* c = t; *c; ++c)
        {
            const unsigned char u = (unsigned char) *c;
            if (std::isspace (u) || u == ';') { if (! w.empty()) { words.push_back (w); w.clear(); } if (u == ';') { for (const char* d = c + 1; *d; ++d) if (! std::isspace ((unsigned char) *d)) return false; break; } continue; }
            if (! (std::isalnum (u) || u == '_' || u == '=')) return false;
            w += (char) std::toupper (u);
        }
        if (! w.empty()) words.push_back (w);
        if (words.empty()) return false;
        const auto& k = words[0];
        auto opt = [&] (size_t i, const char* x) { return words.size() == i || (words.size() == i + 1 && words[i] == x); };
        if (k == "BEGIN") return opt (1, "TRANSACTION") || (words.size() >= 2 && (words[1] == "DEFERRED" || words[1] == "IMMEDIATE" || words[1] == "EXCLUSIVE") && opt (2, "TRANSACTION"));
        if (k == "COMMIT" || k == "END" || k == "ROLLBACK") return opt (1, "TRANSACTION");
        if (k == "PRAGMA" && words.size() == 2)
            for (const char* x : { "LOCKING_MODE=", "CACHE_SPILL=", "FOREIGN_KEYS=", "DEFER_FOREIGN_KEYS=", "QUERY_ONLY=", "TEMP_STORE=" })
                if (words[1].rfind (x, 0) == 0 && words[1].size() > std::strlen (x)) return true;
        return false;
    }
    if (I.ckptUnsynced)
    {   // pages a deferred checkpoint copied are made durable before a write could restart the WAL over their frames
        sqlite3_file* mf = nullptr;
        if (sqlite3_file_control (db_, "main", SQLITE_FCNTL_FILE_POINTER, &mf) != SQLITE_OK || ! mf || ! mf->pMethods || mf->pMethods->xSync (mf, SQLITE_SYNC_NORMAL) != SQLITE_OK)
        { I.syncFailed = true; I.disable ("database_sync_failed (disk full or I/O error)"); return false; }
        I.ckptUnsynced = false;
    }
    if (I.needTruncate)
    {   // a tail after the tracked end (a failed commit): dropped before anything else is written
        if (sqlite3_get_autocommit (db_) == 0 || ! I.truncateNow (db_)) { I.disable ("wal_truncate_failed (disk full or I/O error)"); return false; }
        I.needTruncate = false;
    }
    if (I.syncPending)
    {   // N20 R25-01: a deferred commit is made durable before anything else is written (the record moves on after this)
        sqlite3_file* wf = nullptr;
        if (sqlite3_file_control (db_, "main", SQLITE_FCNTL_JOURNAL_POINTER, &wf) != SQLITE_OK || ! wf || ! wf->pMethods || wf->pMethods->xSync (wf, SQLITE_SYNC_NORMAL) != SQLITE_OK)
        { I.syncFailed = true; I.disable ("wal_sync_failed (disk full or I/O error)"); return false; }
        I.syncPending = false;
    }

    if (I.prearmed && I.prearmWalEnd == I.walEnd && I.prearmSeq == I.seq.load())
    {   // armed ahead by the background thread (Db::prearm), for exactly this end of the WAL
        I.prearmed = false; I.inFlight = true; I.walHookSeen = false;
        return true;
    }
    I.prearmed = false;
    if (! I.writeRecord (I.current())) { I.disable ("commit_intent_write_failed (disk full or I/O error)"); return false; }
    I.inFlight = true; I.walHookSeen = false;
    return true;
}

std::string Db::writesDisabled() const { std::lock_guard<std::recursive_mutex> own (own_); return intent_ ? intent_->disabled : std::string(); }

std::string Db::intentRefusal() const
{
    return "user data not written: " + (intent_ && ! intent_->disabled.empty() ? intent_->disabled : std::string ("commit_intent_unavailable"))
         + " - nothing was changed; restart the app (every completed save is intact)";
}

int Db::ckptMode() const { return intent_ && intent_->restarted ? SQLITE_CHECKPOINT_PASSIVE : SQLITE_CHECKPOINT_TRUNCATE; }

void Db::afterCheckpoint (int rc)
{
    if (intent_ && db_) intent_->resync (rc);
}

void Db::afterCall (bool ok)
{
    if (! intent_ || ! db_) return;
    auto& I = *intent_;
    if (I.inFlight && ! I.walHookSeen && sqlite3_get_autocommit (db_) != 0)
    {   // the record was written but no commit reached the WAL and no transaction is open: a commit that wrote no frame
        // (empty), a spilled transaction that was rolled back, or a commit that FAILED. Only a WAL that still ends where
        // the record says is left as it is; anything after that end is dropped before the next write.
        (void) ok;
        I.inFlight = false;
        std::uint64_t size = 0; bool header = false; std::uint32_t a = 0, b = 0;
        if (I.readWal (size, header, a, b) && size == I.walEnd && (! header || ! I.headerPresent || (a == I.salt1 && b == I.salt2)))
        { if (! I.writeRecord (IntentRecord {})) I.disable ("commit_intent_clear_failed (disk full or I/O error)"); }
        else I.needTruncate = true;
    }
    if (I.needTruncate && I.disabled.empty() && sqlite3_get_autocommit (db_) != 0 && syncUnsyncedCheckpoint())
    {   // (ii) a failed commit (or a tail SQLite left): drop it now, before anything else is written
        if (I.truncateNow (db_)) { I.needTruncate = false; if (! I.writeRecord (IntentRecord {})) I.disable ("commit_intent_clear_failed (disk full or I/O error)"); }
        else I.disable ("wal_truncate_failed (disk full or I/O error)");
    }
    // the wal hook must still be ours (v2 re-check #4: another wal hook, or PRAGMA wal_autocheckpoint, would replace it)
    if (sqlite3_wal_hook (db_, &IntentHooks::onWal, this) != this) I.disable ("commit_intent_hook_replaced");
}
Db::Tx::Tx (Db& d, Sync mode) : db_ (d), hold_ (d.own_)
{
    if (! db_.isOpen()) { begin_ = { false, SQLITE_MISUSE, "not open" }; return; }
    if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; }
    if (mode == Sync::Deferred && db_.intent_)
    {   // N20 R26-03: the record for this batch is armed WITHOUT the connection - if a UI write used or outdated the one
        // armed ahead, the connection is given back while it is armed again (no transaction is open yet), a few times
        for (int again = 0; again < 5 && db_.intent_ && ! db_.prearmValid(); ++again)
        { hold_.unlock(); db_.prearm(); hold_.lock(); if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; } }
        if (! db_.intent_) { begin_ = { false, SQLITE_MISUSE, "not open" }; return; }
        // N22 (R25 replacement, GPT N21 s.4): this batch must not be the first commit of a WAL generation (its header sync
        // would run under the connection) - a content-neutral opener commit takes that place, without syncs, and the WAL
        // is synced WITHOUT the connection before the batch writes anything (at most twice; a third is not expected)
        for (int g = 0; g < 2 && db_.intent_ && db_.intent_->genOpen; ++g)
        {
            if (auto r = db_.openGeneration (hold_); ! r.ok) { begin_ = r; return; }
            if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; }
            for (int again = 0; again < 5 && db_.intent_ && ! db_.prearmValid(); ++again)
            { hold_.unlock(); db_.prearm(); hold_.lock(); if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; } }
        }
        if (! db_.intent_) { begin_ = { false, SQLITE_MISUSE, "not open" }; return; }
        // the safety level can only change outside a transaction: set here, restored before the connection is released
        // raw: a pragma writes no frame and must not arm the record
        if (sqlite3_exec (db_.db_, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr) != SQLITE_OK) { begin_ = { false, sqlite3_errcode (db_.db_), sqlite3_errmsg (db_.db_) }; return; }
        deferred_ = true; db_.intent_->deferNext = true;
    }
    begin_ = db_.exec ("BEGIN IMMEDIATE");
    active_ = begin_.ok && db_.inTransaction();
    if (begin_.ok && ! active_) begin_ = { false, SQLITE_ERROR, "begin_not_effective" };
    if (! active_) restoreSync();
}

void Db::Tx::restoreSync()
{
    if (! deferred_) return;
    deferred_ = false;
    if (db_.intent_) db_.intent_->deferNext = false;
    if (sqlite3_exec (db_.db_, "PRAGMA synchronous=FULL", nullptr, nullptr, nullptr) != SQLITE_OK && db_.intent_) db_.intent_->disable ("synchronous_not_restored");
}


DbResult Db::syncDeferred()
{
    // the WAL's sync WITHOUT the connection: a storage stall here delays only this (background) thread. It goes through
    // SQLite's own file object (its VFS), exactly as the commit's sync would have.
    sqlite3_file* wf = nullptr; std::uint64_t seq = 0;
    std::unique_lock<std::recursive_mutex> own (own_);
    if (! intent_ || ! db_ || ! intent_->syncPending) return {};
    seq = intent_->pendingSeq;
    if (sqlite3_file_control (db_, "main", SQLITE_FCNTL_JOURNAL_POINTER, &wf) != SQLITE_OK || ! wf || ! wf->pMethods)
    { intent_->disable ("wal_file_unavailable"); return { false, SQLITE_IOERR, intentRefusal() }; }
    if (! enterUnlocked()) return { false, SQLITE_MISUSE, "closing" };
    own.unlock();
    const bool ok = wf->pMethods->xSync (wf, SQLITE_SYNC_NORMAL) == SQLITE_OK;
    if (testUnlockedHook) testUnlockedHook ("syncDeferred.wal");
    leaveUnlocked();
    own.lock();
    if (! intent_) return {};
    auto& I = *intent_;
    if (! ok) { I.syncFailed = true; I.disable ("wal_sync_failed (disk full or I/O error)"); return { false, SQLITE_IOERR, intentRefusal() }; }
    if (I.syncPending && I.pendingSeq == seq && ! I.inFlight)
    {   // durable: the record no longer needs to name this commit's start (cleared; its own sync is not needed - a lost
        // clear leaves a record naming a commit that is complete and durable, which only matters with media damage)
        I.syncPending = false;
        I.writeRecord (IntentRecord {}, false, seq);                     // only if no newer record was armed meanwhile
    }
    if (I.ckptDue && ! I.syncPending && ! inTransaction())
    {   // the checkpoint the deferred commits skipped: pages copied WITHOUT syncs while the connection is held, then the
        // database file synced without it; until then any write syncs it first (armIfWriting: ckptUnsynced)
        I.ckptDue = false;
        if (sqlite3_exec (db_, "PRAGMA synchronous=OFF", nullptr, nullptr, nullptr) == SQLITE_OK)
        {
            int l = 0, c = 0; const int rc = sqlite3_wal_checkpoint_v2 (db_, "main", SQLITE_CHECKPOINT_PASSIVE, &l, &c);
            if (rc == SQLITE_OK) I.ckptUnsynced = true;
            if (rc != SQLITE_OK || c >= l) I.genOpen = true;                    // N22: the next commit may restart the WAL
            if (sqlite3_exec (db_, "PRAGMA synchronous=FULL", nullptr, nullptr, nullptr) != SQLITE_OK) I.disable ("synchronous_not_restored");
        }
    }
    if (! I.ckptUnsynced) return {};
    sqlite3_file* mf = nullptr;
    if (sqlite3_file_control (db_, "main", SQLITE_FCNTL_FILE_POINTER, &mf) != SQLITE_OK || ! mf || ! mf->pMethods)
    { I.disable ("database_file_unavailable"); return { false, SQLITE_IOERR, intentRefusal() }; }
    if (! enterUnlocked()) return { false, SQLITE_MISUSE, "closing" };
    own.unlock();
    const bool dbOk = mf->pMethods->xSync (mf, SQLITE_SYNC_NORMAL) == SQLITE_OK;
    if (testUnlockedHook) testUnlockedHook ("syncDeferred.main");
    leaveUnlocked();
    own.lock();
    if (! intent_) return {};
    if (! dbOk) { intent_->syncFailed = true; intent_->disable ("database_sync_failed (disk full or I/O error)"); return { false, SQLITE_IOERR, intentRefusal() }; }
    intent_->ckptUnsynced = false;
    return {};
}

bool Db::prearmValid() const
{
    std::lock_guard<std::recursive_mutex> own (own_);
    if (! intent_) return true;
    const auto& I = *intent_;
    return I.inFlight || (I.prearmed && I.prearmWalEnd == I.walEnd && I.prearmSeq == I.seq.load());
}

void Db::prearm()
{
    // N22 (R25 replacement, GPT N21 s.4): if the next batch would be the first commit of a WAL generation, that generation
    // is opened here first (openGeneration) - every sync of it without the connection - then the batch is armed
    {
        std::unique_lock<std::recursive_mutex> own (own_);
        for (int g = 0; g < 2 && intent_ && intent_->genOpen; ++g)
            if (! openGeneration (own).ok) return;                           // reported again by the Tx (fallback) or the first write
    }
    prearmRecord();
}

DbResult Db::openGeneration (std::unique_lock<std::recursive_mutex>& own)
{
    // N22 / R29-01. SQLite syncs a new generation's header inside its first commit, because otherwise a power loss could
    // keep a later write or truncation of the WAL without the header and so revive OLD bytes of it (ticket ff5be73dee).
    // That sync must not run under the shared connection for background work, so the generation is started on a WAL
    // that is DURABLY EMPTY - then no old bytes exist to revive, and any loss leaves an empty or partial new generation:
    //   1. the generation's remaining frames copied (PASSIVE, no syncs) - under the connection
    //   2. the main file synced                                          - WITHOUT the connection
    //   3. TRUNCATE checkpoint (nothing left to copy): the WAL is 0 bytes - under the connection, no sync
    //   4. the WAL synced (its zero length durable)                      - WITHOUT the connection
    //   5. the opener's record armed and synced                          - WITHOUT the connection (prearmRecord)
    //   6. the opener commit (openGenerationCommit) into that empty WAL   - under the connection, no sync
    //   7. its header and frame synced, its record cleared               - WITHOUT the connection (syncDeferred)
    // Any commit by another thread in between (it opens the generation itself, with SQLite's own header sync) ends this.
    // `own` is held on entry and on return; the caller does not hold the connection otherwise (it is released at each step).
    auto idle = [&] { return intent_ && db_ && intent_->genOpen && ! intent_->restarted && intent_->disabled.empty() && ! intent_->syncFailed && ! inTransaction()
                             && ! intent_->inFlight && ! intent_->syncPending && ! intent_->needTruncate; };
    if (! idle()) return {};
    const auto keep = intent_;
    const std::uint64_t mark = keep->commits;
    auto level = [&] (const char* sql) { return sqlite3_exec (db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
    bool closingSeen = false;
    auto syncUnlocked = [&] (int op, const char* why) -> bool
    {
        sqlite3_file* f = nullptr;
        if (sqlite3_file_control (db_, "main", op, &f) != SQLITE_OK || ! f || ! f->pMethods) { keep->disable (why); return false; }
        if (intent_ != keep || ! enterUnlocked()) { closingSeen = true; return false; }
        own.unlock();
        const bool ok = f->pMethods->xSync (f, SQLITE_SYNC_NORMAL) == SQLITE_OK;
        if (testUnlockedHook) testUnlockedHook ("openGeneration.sync");
        leaveUnlocked();
        own.lock();
        if (! ok) { keep->syncFailed = true; keep->disable (why); }
        return ok;
    };
    auto same = [&] { return idle() && intent_ == keep && keep->commits == mark; };
    // 1.
    if (! level ("PRAGMA synchronous=OFF")) return { false, sqlite3_errcode (db_), sqlite3_errmsg (db_) };
    int l = -1, c = -1;
    int rc = sqlite3_wal_checkpoint_v2 (db_, "main", SQLITE_CHECKPOINT_PASSIVE, &l, &c);
    if (rc == SQLITE_OK) keep->ckptUnsynced = true;
    if (! level ("PRAGMA synchronous=FULL")) keep->disable ("synchronous_not_restored");
    if (rc != SQLITE_OK) return {};
    // 2. (also when not everything could be copied: what was copied is made durable here, not by a later write)
    if (! syncUnlocked (SQLITE_FCNTL_FILE_POINTER, "database_sync_failed (disk full or I/O error)")) return closingSeen ? DbResult { false, SQLITE_MISUSE, "closing" } : DbResult { false, SQLITE_IOERR, intentRefusal() };
    if (intent_ != keep) return {};
    keep->ckptUnsynced = false;
    if (c < l) return {};                                                     // not all in the main file: no restart can follow
    // 3.
    if (! same()) return {};
    if (! level ("PRAGMA synchronous=OFF")) return { false, sqlite3_errcode (db_), sqlite3_errmsg (db_) };
    rc = sqlite3_wal_checkpoint_v2 (db_, "main", SQLITE_CHECKPOINT_TRUNCATE, &l, &c);
    if (! level ("PRAGMA synchronous=FULL")) keep->disable ("synchronous_not_restored");
    std::uint64_t size = 0; bool header = false; std::uint32_t s1 = 0, s2 = 0;
    if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) return {};                 // (not expected: EXCLUSIVE) nothing changed
    if (rc != SQLITE_OK || ! keep->readWal (size, header, s1, s2) || size != 0)
    {   // N22 R30-01: SQLite restarted the WAL in memory (salt1 + 1) BEFORE its truncation failed; a retry would restart it
        // again (+2, +3 ...), which no record can describe. No retry: the next write restarts over the old bytes as before
        // N22 (778910a) - its header synced inside its commit by SQLite (salt1 + 1: rules b/c), on this error path only
        keep->genOpen = false; keep->restarted = true;
        return {};
    }
    keep->walEnd = 0; keep->headerPresent = false; keep->salt1 = keep->salt2 = 0; keep->lastFileSize = 0;
    // 4.
    if (! syncUnlocked (SQLITE_FCNTL_JOURNAL_POINTER, "wal_sync_failed (disk full or I/O error)")) return closingSeen ? DbResult { false, SQLITE_MISUSE, "closing" } : DbResult { false, SQLITE_IOERR, intentRefusal() };
    // 5.
    if (! same()) return {};
    own.unlock(); prearmRecord(); own.lock();
    if (! same() || keep->walEnd != 0 || ! prearmValid()) return {};
    // 6.
    if (auto r = openGenerationCommit(); ! r.ok) return r;
    // 7.
    own.unlock(); const auto s = syncDeferred(); own.lock();
    return s;
}

DbResult Db::openGenerationCommit()
{
    // N22: the first commit of a WAL generation, into a WAL that is durably empty (openGeneration 1-4), with no sync inside
    // it: page 1 rewritten with the same user_version (no change of logical content; SQLite's change counter and
    // version-valid-for bytes of page 1 do change - nothing reads them). Armed like every write (its record names the
    // empty WAL and was written ahead, without the connection); its header and frame are synced by syncDeferred, without
    // the connection, before the next batch is armed - so no batch frame ever precedes a durable header, and a power loss
    // inside the opener leaves an empty or partial new generation (no old bytes exist): SQLite ignores it, the snapshot
    // too (rule b / R29-02). The caller holds the connection, outside any transaction.
    if (! intent_ || ! db_) return { false, SQLITE_MISUSE, "not open" };
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2 (db_, "PRAGMA user_version", -1, &st, nullptr) != SQLITE_OK || sqlite3_step (st) != SQLITE_ROW)
    { sqlite3_finalize (st); return { false, sqlite3_errcode (db_), "generation_opener_unreadable" }; }
    const std::int64_t uv = sqlite3_column_int64 (st, 0); sqlite3_finalize (st);
    if (sqlite3_exec (db_, "PRAGMA synchronous=OFF", nullptr, nullptr, nullptr) != SQLITE_OK) return { false, sqlite3_errcode (db_), sqlite3_errmsg (db_) };
    intent_->deferNext = true;
    const auto r = exec ("PRAGMA user_version = " + std::to_string (uv));
    if (intent_) intent_->deferNext = false;
    if (sqlite3_exec (db_, "PRAGMA synchronous=FULL", nullptr, nullptr, nullptr) != SQLITE_OK && intent_) intent_->disable ("synchronous_not_restored");
    if (! r.ok) return r;
    if (! intent_) return { false, SQLITE_MISUSE, "not open" };
    return {};
}

void Db::prearmRecord()
{   // N20 R25-01: the record for the NEXT commit, written and synced without holding the connection (a storage stall
    // here delays the background thread only); used only if nothing was armed or committed meanwhile (armIfWriting)
    std::shared_ptr<Intent> keep; IntentRecord rec; std::uint64_t we = 0, sq = 0, sess = 0;
    {
        std::lock_guard<std::recursive_mutex> own (own_);
        if (! intent_ || ! db_) return;
        auto& I = *intent_;
        if (I.inFlight || I.syncPending || I.ckptUnsynced || I.needTruncate || ! I.disabled.empty() || inTransaction()) return;
        rec = I.current(); we = I.walEnd; sq = rec.seq; keep = intent_; sess = session_;
        if (! enterUnlocked()) return;                                  // L0c C1: closing
    }
    const bool ok = keep->writeRecord (rec, true, sq);
    if (testUnlockedHook) testUnlockedHook ("prearmRecord");
    keep.reset();                                                       // L0c C1: no reference outlives a close
    leaveUnlocked();
    std::lock_guard<std::recursive_mutex> own (own_);
    if (! intent_ || session_ != sess) return;                          // closed (and maybe reopened) meanwhile
    if (ok && intent_->walEnd == we && intent_->seq.load() == sq && ! intent_->inFlight) { intent_->prearmed = true; intent_->prearmWalEnd = we; intent_->prearmSeq = sq; }
}

void Db::closeIntent()
{
    if (intent_) intent_->closeFile();
    intent_.reset();
}

void Db::flushDeferred()
{
    if (! intent_ || ! db_) return;
    if (intent_->syncPending && ! intent_->syncFailed)
    {
        if (intent_->syncWal()) { intent_->syncPending = false; intent_->writeRecord (IntentRecord {}); }
        else intent_->syncFailed = true;
    }
    syncUnsyncedCheckpoint();                                  // N20 R26-01: before SQLite's closing checkpoint truncates
    // N20 R27-02: after a failed sync (or with pages still unsynced) the closing checkpoint is skipped - the WAL keeps the
    // only durable copy; the next open checkpoints it again with full syncs
    if (intent_->syncFailed || intent_->ckptUnsynced || intent_->syncPending)
        sqlite3_db_config (db_, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
}

bool Db::syncUnsyncedCheckpoint()
{   // N20 R26-01: database pages a deferred checkpoint copied without syncs are made durable before ANY truncation or
    // restart of the WAL (explicit checkpoints, truncateNow, close) - the WAL holds their only durable copy until then
    if (intent_ && intent_->syncFailed) return false;                // R27-02: never after a failed sync
    if (! intent_ || ! db_ || ! intent_->ckptUnsynced) return true;
    sqlite3_file* mf = nullptr;
    if (sqlite3_file_control (db_, "main", SQLITE_FCNTL_FILE_POINTER, &mf) != SQLITE_OK || ! mf || ! mf->pMethods || mf->pMethods->xSync (mf, SQLITE_SYNC_NORMAL) != SQLITE_OK)
    { intent_->syncFailed = true; intent_->disable ("database_sync_failed (disk full or I/O error)"); return false; }
    intent_->ckptUnsynced = false;
    return true;
}
} // namespace sld::store
