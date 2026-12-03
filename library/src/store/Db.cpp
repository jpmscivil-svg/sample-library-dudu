#include "Db.h"
#include "sqlite3.h"
#include <algorithm>
#include <cctype>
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
    for (const char* suffix : { "", "-wal", "-shm", "-journal" })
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

void Db::close()
{
    if (db_) sqlite3_close_v2 (db_);
    db_ = nullptr;
    lock_.reset();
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
    close();
    if (const auto root = reg.find (rootId); ! root || root->kind != fs::RootKind::Data) return { false, 0, root ? "db_outside_data_root" : "unknown_root" };
    const fs::SafeWriter w (reg);
    const auto slash = relPath.find_last_of ('/');
    lock_ = w.lockDirectory (rootId, slash == std::string::npos ? std::string() : relPath.substr (0, slash));
    if (! lock_->status.ok) { const auto e = lock_->status; lock_.reset(); return { false, 0, "db_directory: " + e.error + " " + e.detail }; }
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p); ! r.ok) { lock_.reset(); return r; }
    for (const char* sfx : { "-wal", "-shm" })
        if (! precreate (p + sfx)) { lock_.reset(); return { false, 0, std::string ("sidecar_create_failed") + sfx }; }
    if (auto r = validatedDbPath (reg, rootId, relPath, p); ! r.ok) { lock_.reset(); return r; }   // nothing swapped meanwhile
    const int rc = sqlite3_open_v2 (p.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, nullptr);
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
    return {};
}

std::function<void()> Db::testBetweenSnapshotReads;
std::function<bool (std::uint64_t)> Db::testAllocationGate;

bool Db::Fingerprint::operator== (const Fingerprint& o) const
{
    return mainPresent == o.mainPresent && walPresent == o.walPresent && mainVol == o.mainVol && mainIdx == o.mainIdx && mainSize == o.mainSize
        && mainMtime == o.mainMtime && walVol == o.walVol && walIdx == o.walIdx && walSize == o.walSize && walMtime == o.walMtime;
}
std::string Db::Fingerprint::text() const
{
    return "main " + (mainPresent ? std::to_string (mainSize) + "B@" + std::to_string (mainMtime) : std::string ("absent"))
         + ", wal " + (walPresent ? std::to_string (walSize) + "B@" + std::to_string (walMtime) : std::string ("absent"));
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
} // namespace

DbResult Db::fingerprint (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, Fingerprint& out)
{
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p, true); ! r.ok) return r;
    HeldFile m, w;
    const auto mr = m.open (p), wr = w.open (p + "-wal");
    if (mr == OpenRc::InUse || wr == OpenRc::InUse) return { false, SQLITE_BUSY, "store_in_use" };
    if (mr == OpenRc::Error || wr == OpenRc::Error) return { false, SQLITE_IOERR, "store_unreadable" };
    out.mainPresent = mr == OpenRc::Ok; out.walPresent = wr == OpenRc::Ok;
    if (! fingerprintOf (m, out.mainPresent, out.mainVol, out.mainIdx, out.mainSize, out.mainMtime)
        || ! fingerprintOf (w, out.walPresent, out.walVol, out.walIdx, out.walSize, out.walMtime)) return { false, SQLITE_IOERR, "store_unreadable" };
    return {};
}

DbResult Db::openSnapshot (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string* walInfo,
                           std::uint64_t budget, Fingerprint* fpOut)
{
    close();
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p, true); ! r.ok) return r;
    auto refuse = [] (int code, const std::string& m) { return DbResult { false, code, m }; };
    // 1. both files held for the whole snapshot
    HeldFile main, wal;
    const auto mr = main.open (p), wr = wal.open (p + "-wal");
    if (mr == OpenRc::InUse || wr == OpenRc::InUse) return refuse (SQLITE_BUSY, "store_in_use");
    if (mr == OpenRc::Error || wr == OpenRc::Error) return refuse (SQLITE_IOERR, "store_unreadable");
    Fingerprint before; before.mainPresent = mr == OpenRc::Ok; before.walPresent = wr == OpenRc::Ok;
    if (! fingerprintOf (main, before.mainPresent, before.mainVol, before.mainIdx, before.mainSize, before.mainMtime)
        || ! fingerprintOf (wal, before.walPresent, before.walVol, before.walIdx, before.walSize, before.walMtime)) return refuse (SQLITE_IOERR, "store_unreadable");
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
    if (before.mainSize > budget) return refuse (SQLITE_TOOBIG, "store_exceeds_bootstrap_budget");
    if (before.walSize > budget) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget");
    if (testBetweenSnapshotReads) testBetweenSnapshotReads();
    // 3. stream the WAL: frame headers + one page buffer; record only (page -> offset) of committed frames
    std::uint64_t dbPages = before.mainSize / pageSize;
    const std::uint64_t maxPages = budget / pageSize;
    std::unordered_map<std::uint32_t, std::uint64_t> committed, pending;
    std::string info = "wal: none";
    size_t frames = 0, commits = 0;
    try
    {
        if (before.walPresent && before.walSize > 0)
        {
            if (before.walSize < 32) return refuse (SQLITE_CORRUPT, "wal_unverifiable: shorter than its header");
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
                if (pgno > maxPages) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: page " + std::to_string (pgno));
                s0 = c0; s1 = c1; ++frames;
                pending[pgno] = off + 24;
                if (const std::uint32_t truncate = be32 (page + 4); truncate != 0)
                {
                    if (truncate > maxPages) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: commit declares " + std::to_string (truncate) + " pages");
                    for (auto& [k, v] : pending) committed[k] = v;
                    pending.clear(); dbPages = truncate; ++commits; lastCommitEnd = off + frameSize;
                }
                if ((committed.size() + pending.size()) * 64 > budget / 4) return refuse (SQLITE_TOOBIG, "wal_exceeds_bootstrap_budget: frame index");
            }
            // N15 SLD-G1a-022: the WAL must end EXACTLY with a verified commit frame. Anything after it - a frame
            // whose salt, commit field or checksum does not verify, an old-generation frame, a partial frame, or
            // verified frames without their commit - cannot be proven to hold no acknowledged root (its own fields are
            // what would have to be trusted), so the snapshot is refused. Our stores truncate the WAL when SQLite
            // restarts it (journal_size_limit=0), so a healthy WAL never carries an old-generation tail.
            if (lastCommitEnd != before.walSize)
                return refuse (SQLITE_CORRUPT, "wal_unverifiable: " + std::to_string (before.walSize - lastCommitEnd)
                                               + " bytes after the last verified commit cannot be proven obsolete (saved roots may be incomplete)");
            info = "wal: " + std::to_string (frames) + " verified frames, " + std::to_string (commits) + " commits applied, ends with a verified commit";
        }
    }
    catch (const std::bad_alloc&) { return refuse (SQLITE_NOMEM, "bootstrap_out_of_memory"); }
    // 4. one budgeted image: main file + committed pages, deserialized in place (no second copy)
    const std::uint64_t imageSize = dbPages * pageSize;
    if (imageSize == 0 || imageSize > budget || imageSize + committed.size() * 64 + pageSize > budget) return refuse (SQLITE_TOOBIG, "store_exceeds_bootstrap_budget");
    auto* img = (std::uint8_t*) budgetedAlloc (imageSize);
    if (! img) return refuse (SQLITE_NOMEM, "bootstrap_out_of_memory");
    bool owned = true;
    struct Guard { std::uint8_t*& p; bool& own; ~Guard() { if (own) sqlite3_free (p); } } guard { img, owned };
    const std::uint64_t fromMain = std::min (imageSize, before.mainSize);
    if (! main.readAt (0, img, (size_t) fromMain)) return refuse (SQLITE_IOERR, "short_read");
    if (imageSize > fromMain) std::memset (img + fromMain, 0, (size_t) (imageSize - fromMain));
    for (auto& [pgno, at] : committed)
        if (pgno <= dbPages && ! wal.readAt (at, img + (std::uint64_t) (pgno - 1) * pageSize, pageSize)) return refuse (SQLITE_IOERR, "short_read");
    // 5. the files must be exactly as they were when the read started
    Fingerprint after; after.mainPresent = true; after.walPresent = before.walPresent;
    if (! fingerprintOf (main, true, after.mainVol, after.mainIdx, after.mainSize, after.mainMtime)
        || ! fingerprintOf (wal, after.walPresent, after.walVol, after.walIdx, after.walSize, after.walMtime) || ! (after == before))
        return refuse (SQLITE_BUSY, "store_changed_during_snapshot");
    Fingerprint byPath;
    if (auto r = fingerprint (reg, rootId, relPath, byPath); ! r.ok || ! (byPath == before)) return refuse (SQLITE_BUSY, "store_changed_during_snapshot");
    img[18] = 1; img[19] = 1;                                  // private copy: rollback-journal format for the in-memory image
    if (sqlite3_open_v2 (":memory:", &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) { close(); return refuse (SQLITE_CANTOPEN, "snapshot_open_failed"); }
    owned = false;                                             // SQLite owns the buffer from here (freed on close)
    if (const int rc = sqlite3_deserialize (db_, "main", img, (sqlite3_int64) imageSize, (sqlite3_int64) imageSize, SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY); rc != SQLITE_OK)
    { close(); return refuse (rc, "snapshot_deserialize_failed"); }
    path_ = p;
    exec ("PRAGMA query_only=ON; PRAGMA trusted_schema=OFF;");
    std::vector<Row> ok; query ("PRAGMA quick_check", {}, ok);
    if (ok.empty() || ! std::holds_alternative<std::string> (ok[0][0]) || std::get<std::string> (ok[0][0]) != "ok") { close(); return refuse (SQLITE_CORRUPT, "snapshot_corrupt"); }
    if (walInfo) *walInfo = info;
    if (fpOut) *fpOut = before;
    return {};
}

DbResult Db::openMemory()
{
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
    if (h == INVALID_HANDLE_VALUE) { error = GetLastError() == ERROR_SHARING_VIOLATION ? "store_in_use" : "store_unreadable"; return nullptr; }
    OVERLAPPED ov {}; ov.Offset = 0; ov.OffsetHigh = 0x7FFF0000;   // far beyond SQLite's lock bytes and any file size
    if (! LockFileEx (h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) { CloseHandle (h); error = "store_in_use"; return nullptr; }
    l->native_ = (std::intptr_t) h;
#else
    const int fd = ::open (dbPath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { error = "store_unreadable"; return nullptr; }
    if (::flock (fd, LOCK_EX | LOCK_NB) != 0) { ::close (fd); error = "store_in_use"; return nullptr; }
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

std::int64_t Db::walBytes() const
{
    if (path_.empty()) return 0;
    std::error_code ec;
    const auto u8 = path_ + "-wal";
    const auto n = std::filesystem::file_size (std::filesystem::path (std::u8string (u8.begin(), u8.end())), ec);
    return ec ? 0 : (std::int64_t) n;
}

// N20 R2-07 / R3-12: waits at most waitMs for active readers; then the attempt is BUSY and simply skipped
Db::Checkpoint Db::checkpointBounded (int waitMs)
{
    // A TRUNCATE checkpoint can reset the WAL only in a moment with no reader on an old snapshot. With no wait at all
    // (R2-07 first attempt) a steady stream of Discover queries meant that moment was never caught and the WAL grew to
    // 228 MB at 100k files; an unbounded wait would stall the scan behind readers. A short bounded wait catches a gap.
    Checkpoint c;
    if (! db_) { c.rc = SQLITE_MISUSE; return c; }
    sqlite3_busy_timeout (db_, waitMs < 0 ? 0 : waitMs);
    c.rc = sqlite3_wal_checkpoint_v2 (db_, "main", SQLITE_CHECKPOINT_TRUNCATE, &c.logFrames, &c.checkpointed);
    sqlite3_busy_timeout (db_, kBusyTimeoutMs);
    if (c.rc == SQLITE_BUSY) { c.busy = 1; c.rc = SQLITE_OK; }
    return c;
}

Db::Checkpoint Db::checkpoint()
{
    Checkpoint c;
    if (! db_) { c.rc = SQLITE_MISUSE; return c; }
    c.rc = sqlite3_wal_checkpoint_v2 (db_, "main", SQLITE_CHECKPOINT_TRUNCATE, &c.logFrames, &c.checkpointed);
    if (c.rc == SQLITE_BUSY) { c.busy = 1; c.rc = SQLITE_OK; }
    return c;
}

DbResult Db::verifyFiles() const
{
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
    if (! db_) return { false, SQLITE_MISUSE, "not open" };
    char* err = nullptr;
    const int rc = sqlite3_exec (db_, sql.c_str(), nullptr, nullptr, &err);
    DbResult r { rc == SQLITE_OK, rc, err ? err : "" };
    if (err) sqlite3_free (err);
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

DbResult Db::query (const std::string& sql, const Row& params, std::vector<Row>& out, std::vector<std::string>* columns)
{
    out.clear();
    if (! db_) return { false, SQLITE_MISUSE, "not open" };
    sqlite3_stmt* st = nullptr;
    int rc = sqlite3_prepare_v2 (db_, sql.c_str(), -1, &st, nullptr);
    if (rc != SQLITE_OK) return { false, rc, sqlite3_errmsg (db_) };
    rc = bindAll (st, params);
    if (rc != SQLITE_OK) { sqlite3_finalize (st); return { false, rc, sqlite3_errmsg (db_) }; }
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
    return r;
}

DbResult Db::run (const std::string& sql, const Row& params)
{
    std::vector<Row> ignore; return query (sql, params, ignore);
}

std::int64_t Db::lastInsertId() const { return db_ ? (std::int64_t) sqlite3_last_insert_rowid (db_) : 0; }

std::optional<std::int64_t> Db::scalarInt (const std::string& sql, const Row& params)
{
    std::vector<Row> rows;
    if (! query (sql, params, rows).ok || rows.empty() || rows[0].empty()) return std::nullopt;
    if (auto* n = std::get_if<std::int64_t> (&rows[0][0])) return *n;
    return std::nullopt;
}

bool Db::inTransaction() const { return db_ != nullptr && sqlite3_get_autocommit (db_) == 0; }

Db::Tx::Tx (Db& d) : db_ (d)
{
    if (! db_.isOpen()) { begin_ = { false, SQLITE_MISUSE, "not open" }; return; }
    if (db_.inTransaction()) { begin_ = { false, SQLITE_MISUSE, "transaction_already_open" }; return; }
    begin_ = db_.exec ("BEGIN IMMEDIATE");
    active_ = begin_.ok && db_.inTransaction();
    if (begin_.ok && ! active_) begin_ = { false, SQLITE_ERROR, "begin_not_effective" };
}

Db::Tx::~Tx() { if (active_) rollback(); }

DbResult Db::Tx::commit()
{
    if (! active_) return { false, begin_.code ? begin_.code : SQLITE_MISUSE, "no_owned_transaction: " + begin_.message };
    auto r = db_.exec ("COMMIT");
    if (r.ok) { active_ = false; return r; }
    // a failed COMMIT (e.g. SQLITE_BUSY / SQLITE_FULL) may leave the transaction open: roll it back so nothing half-done stays
    if (db_.inTransaction()) db_.exec ("ROLLBACK");
    active_ = false;
    return r;
}

DbResult Db::Tx::rollback()
{
    if (! active_) return { false, SQLITE_MISUSE, "no_owned_transaction" };
    active_ = false;
    if (! db_.inTransaction()) return { false, SQLITE_ERROR, "transaction_already_ended" };   // e.g. SQLite rolled back on error
    return db_.exec ("ROLLBACK");
}
} // namespace sld::store
