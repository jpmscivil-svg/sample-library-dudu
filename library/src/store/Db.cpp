#include "Db.h"
#include "sqlite3.h"
#include <algorithm>
#include <cctype>
#include <cstring>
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

DbResult validatedDbPath (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string& outPath)
{
    const auto* root = reg.find (rootId);
    if (! root) return { false, 0, "unknown_root" };
    if (root->kind != fs::RootKind::Data) return { false, 0, "db_outside_data_root" };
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
    if (const auto* root = reg.find (rootId); ! root || root->kind != fs::RootKind::Data) return { false, 0, root ? "db_outside_data_root" : "unknown_root" };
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
    sqlite3_busy_timeout (db_, 5000);
    int persist = 1; sqlite3_file_control (db_, "main", SQLITE_FCNTL_PERSIST_WAL, &persist);
    // temp files in memory only; WAL for crash safety; full sync; foreign keys on; no extensions
    auto r = exec ("PRAGMA temp_store=MEMORY; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF;");
    if (! r.ok) { close(); return r; }
    if (auto v = verifyFiles(); ! v.ok) { close(); return v; }
    return {};
}

namespace
{
// reads a whole file without creating, locking (beyond a deny-write share mode on Windows) or writing anything
enum class ReadRc { Ok, Missing, InUse, TooLarge, Error };
ReadRc readWhole (const std::string& path, std::vector<std::uint8_t>& out, std::uint64_t maxBytes)
{
    out.clear();
#ifdef _WIN32
    const int n = MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w ((size_t) n, L'\0'); MultiByteToWideChar (CP_UTF8, 0, path.c_str(), -1, w.data(), n);
    HANDLE h = CreateFileW (w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? ReadRc::Missing : e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? ReadRc::InUse : ReadRc::Error;
    }
    LARGE_INTEGER sz {}; if (! GetFileSizeEx (h, &sz)) { CloseHandle (h); return ReadRc::Error; }
    if ((std::uint64_t) sz.QuadPart > maxBytes) { CloseHandle (h); return ReadRc::TooLarge; }
    out.resize ((size_t) sz.QuadPart);
    size_t done = 0;
    while (done < out.size())
    {
        DWORD got = 0; const DWORD want = (DWORD) std::min<size_t> (out.size() - done, 1u << 24);
        if (! ReadFile (h, out.data() + done, want, &got, nullptr)) { const DWORD e = GetLastError(); CloseHandle (h); return e == ERROR_LOCK_VIOLATION ? ReadRc::InUse : ReadRc::Error; }
        if (got == 0) break;
        done += got;
    }
    CloseHandle (h);
    out.resize (done);
#else
    const int fd = ::open (path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? ReadRc::Missing : ReadRc::Error;
    struct stat st {}; if (::fstat (fd, &st) != 0 || ! S_ISREG (st.st_mode)) { ::close (fd); return ReadRc::Error; }
    if ((std::uint64_t) st.st_size > maxBytes) { ::close (fd); return ReadRc::TooLarge; }
    out.resize ((size_t) st.st_size);
    size_t done = 0;
    while (done < out.size())
    {
        const ssize_t got = ::read (fd, out.data() + done, out.size() - done);
        if (got < 0) { if (errno == EINTR) continue; ::close (fd); return ReadRc::Error; }
        if (got == 0) break;
        done += (size_t) got;
    }
    ::close (fd);
    out.resize (done);
#endif
    return ReadRc::Ok;
}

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

// applies every committed transaction of `wal` to the database image `db`; returns false on an inconsistency that
// SQLite would not silently recover from (the caller fails closed)
bool applyWal (std::vector<std::uint8_t>& db, const std::vector<std::uint8_t>& wal, std::string& info)
{
    if (wal.size() < 32) { info = "wal: none"; return true; }
    const std::uint32_t magic = be32 (wal.data());
    if ((magic & 0xFFFFFFFEu) != 0x377f0682u || be32 (wal.data() + 4) != 3007000u) { info = "wal: invalid header (ignored, as SQLite does)"; return true; }
    const bool big = (magic & 1) != 0;
    const std::uint32_t pageSize = be32 (wal.data() + 8);
    if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1))) { info = "wal: invalid page size (ignored)"; return true; }
    std::uint32_t s0 = 0, s1 = 0;
    walChecksum (big, wal.data(), 24, s0, s1);
    if (s0 != be32 (wal.data() + 24) || s1 != be32 (wal.data() + 28)) { info = "wal: header checksum mismatch (ignored, as SQLite does)"; return true; }
    const std::uint32_t salt1 = be32 (wal.data() + 16), salt2 = be32 (wal.data() + 20);
    if (! db.empty())
    {
        if (db.size() < 100) return false;
        std::uint32_t dbPage = (std::uint32_t) db[16] << 8 | db[17]; if (dbPage == 1) dbPage = 65536;
        if (dbPage != pageSize) { info = "wal: page size differs from the database"; return false; }
    }
    std::vector<std::pair<std::uint32_t, size_t>> pending, committed;   // page number -> offset of its data in wal
    std::uint32_t dbPages = (std::uint32_t) (db.size() / pageSize);
    size_t frames = 0, commits = 0;
    const size_t frameSize = 24 + (size_t) pageSize;
    for (size_t off = 32; off + frameSize <= wal.size(); off += frameSize)
    {
        const std::uint8_t* f = wal.data() + off;
        if (be32 (f + 8) != salt1 || be32 (f + 12) != salt2) break;
        std::uint32_t c0 = s0, c1 = s1;
        walChecksum (big, f, 8, c0, c1);
        walChecksum (big, f + 24, pageSize, c0, c1);
        if (c0 != be32 (f + 16) || c1 != be32 (f + 20)) break;
        const std::uint32_t pgno = be32 (f);
        if (pgno == 0) break;
        s0 = c0; s1 = c1; ++frames;
        pending.push_back ({ pgno, off + 24 });
        if (const std::uint32_t truncate = be32 (f + 4); truncate != 0)
        {   // commit frame: everything up to here is one committed transaction
            for (auto& p : pending) committed.push_back (p);
            pending.clear(); dbPages = truncate; ++commits;
        }
    }
    if (! committed.empty())
    {
        db.resize ((size_t) dbPages * pageSize, 0);
        for (auto& [pgno, at] : committed)
            if (pgno <= dbPages) std::memcpy (db.data() + (size_t) (pgno - 1) * pageSize, wal.data() + at, pageSize);
    }
    info = "wal: " + std::to_string (frames) + " valid frames, " + std::to_string (commits) + " commits applied, " + std::to_string (pending.size()) + " uncommitted ignored";
    return true;
}
} // namespace

DbResult Db::openSnapshot (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string* walInfo)
{
    close();
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p); ! r.ok) return r;
    constexpr std::uint64_t kMax = 2ull << 30;                    // bootstrap bound; larger stores fail closed
    std::vector<std::uint8_t> main, wal;
    switch (readWhole (p, main, kMax))
    {
        case ReadRc::Ok: break;
        case ReadRc::Missing: break;                                // only a WAL can exist after a crash during creation
        case ReadRc::InUse: return { false, SQLITE_BUSY, "store_in_use" };
        case ReadRc::TooLarge: return { false, SQLITE_TOOBIG, "store_too_large_for_bootstrap" };
        case ReadRc::Error: return { false, SQLITE_IOERR, "store_unreadable" };
    }
    switch (readWhole (p + "-wal", wal, kMax))
    {
        case ReadRc::Ok: case ReadRc::Missing: break;
        case ReadRc::InUse: return { false, SQLITE_BUSY, "store_in_use" };
        case ReadRc::TooLarge: return { false, SQLITE_TOOBIG, "store_too_large_for_bootstrap" };
        case ReadRc::Error: return { false, SQLITE_IOERR, "wal_unreadable" };
    }
    std::string info;
    if (! applyWal (main, wal, info)) return { false, SQLITE_CORRUPT, "wal_inconsistent: " + info };
    if (walInfo) *walInfo = info;
    if (main.empty()) return { false, SQLITE_NOTFOUND, "store_empty" };
    if (main.size() < 100 || std::memcmp (main.data(), "SQLite format 3", 16) != 0) return { false, SQLITE_NOTADB, "store_not_a_database" };
    main[18] = 1; main[19] = 1;                                   // private copy: rollback-journal format for the in-memory image
    if (sqlite3_open_v2 (":memory:", &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) { close(); return { false, SQLITE_CANTOPEN, "snapshot_open_failed" }; }
    auto* buf = (unsigned char*) sqlite3_malloc64 (main.size());
    if (! buf) { close(); return { false, SQLITE_NOMEM, "snapshot_no_memory" }; }
    std::memcpy (buf, main.data(), main.size());
    if (const int rc = sqlite3_deserialize (db_, "main", buf, (sqlite3_int64) main.size(), (sqlite3_int64) main.size(), SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY); rc != SQLITE_OK)
    { close(); return { false, rc, "snapshot_deserialize_failed" }; }
    path_ = p;
    exec ("PRAGMA query_only=ON; PRAGMA trusted_schema=OFF;");
    std::vector<Row> ok; query ("PRAGMA quick_check", {}, ok);
    if (ok.empty() || ! std::holds_alternative<std::string> (ok[0][0]) || std::get<std::string> (ok[0][0]) != "ok") { close(); return { false, SQLITE_CORRUPT, "snapshot_corrupt" }; }
    return {};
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
