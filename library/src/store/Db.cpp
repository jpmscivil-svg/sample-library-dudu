#include "Db.h"
#include "sqlite3.h"
#include <filesystem>
#include <system_error>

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
            if (ec || ! fsys::exists (st)) { fsys::create_directory (p, ec); if (ec) return { false, 0, "mkdir_failed" }; }
            else if (! fsys::is_directory (st)) return { false, 0, "not_directory" };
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
}

DbResult Db::open (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath)
{
    close();
    std::string p;
    if (auto r = validatedDbPath (reg, rootId, relPath, p); ! r.ok) return r;
    const int rc = sqlite3_open_v2 (p.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK)
    {
        DbResult r { false, rc, db_ ? sqlite3_errmsg (db_) : "open failed" };
        close(); return r;
    }
    path_ = p;
    sqlite3_extended_result_codes (db_, 1);
    sqlite3_busy_timeout (db_, 5000);
    // temp files in memory only; WAL for crash safety; full sync; foreign keys on; no extensions
    auto r = exec ("PRAGMA temp_store=MEMORY; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF;");
    if (! r.ok) { close(); return r; }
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

Db::Tx::Tx (Db& d) : db_ (d) { db_.exec ("BEGIN IMMEDIATE"); }
Db::Tx::~Tx() { if (! done_) db_.exec ("ROLLBACK"); }
DbResult Db::Tx::commit()
{
    auto r = db_.exec ("COMMIT");
    done_ = r.ok;
    return r;
}
} // namespace sld::store
