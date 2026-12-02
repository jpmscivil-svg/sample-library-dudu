#include "AppModel.h"
#include "util/Platform.h"
#include <ctime>
#include <filesystem>

namespace sld::app
{
namespace fsys = std::filesystem;
namespace
{
fsys::path p8 (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
const char* kindName (fs::RootKind k)
{
    switch (k) { case fs::RootKind::Source: return "source"; case fs::RootKind::Protected: return "protected"; case fs::RootKind::Data: return "data";
                 case fs::RootKind::Assets: return "assets"; case fs::RootKind::Export: return "export"; }
    return "?";
}
fs::RootKind kindFrom (const std::string& s)
{
    return s == "assets" ? fs::RootKind::Assets : s == "export" ? fs::RootKind::Export : s == "protected" ? fs::RootKind::Protected : fs::RootKind::Source;
}
std::string rootRecord (const store::Row& r)
{
    std::string s;
    for (auto& v : r)
    {
        if (std::holds_alternative<std::string> (v)) s += "s:" + std::get<std::string> (v);
        else if (std::holds_alternative<std::int64_t> (v)) s += "i:" + std::to_string (std::get<std::int64_t> (v));
        else s += "null";
        s += '\x1f';
    }
    return s;
}
} // namespace

// N09 SLD-G1a-003 / N11 SLD-G1a-017/018: protection first, writable stores second. Saved roots are read from a private
// in-memory snapshot that includes every COMMITTED transaction in the -wal (nothing is written, created or locked), and
// registered before any writable store is created or migrated. Offline and replaced identities join the one protection
// set; if a registered writable root (the data folder itself included) lies inside one, the session fails closed. A saved root that now overlaps, was swapped, or became
// a link stops the session (fail closed: nothing writable is opened). A saved source that is offline keeps protecting
// through its recorded identity. A failed save of a new root un-registers it again.
bool AppModel::open (const std::string& dataDir, const std::string& exePath, std::string& error)
{
    exe_ = exePath;
    appDir_ = s8 (p8 (exePath).parent_path());
    dataDir_ = dataDir;
    std::error_code ec;
    if (! fsys::exists (p8 (dataDir_), ec)) fsys::create_directory (p8 (dataDir_), ec);   // the data root itself only (its parent must exist)
    if (ec) { error = "cannot create the data folder: " + ec.message(); return false; }
    if (auto s = reg_.add ("data", dataDir_, fs::RootKind::Data); ! s.ok) { error = "data folder refused: " + s.error + " " + s.detail; return false; }
    writer_ = std::make_unique<fs::SafeWriter> (reg_);
    // 1. bootstrap protection from the saved roots (read-only)
    const bool haveStore = fsys::exists (p8 (dataDir_) / "userdata.sqlite", ec);
    if (! haveStore && fsys::file_size (p8 (dataDir_) / "userdata.sqlite-wal", ec) > 0 && ! ec)
    { error = "user data unreadable: wal_without_database (refusing to start without the saved roots)"; return false; }
    store::Db::Fingerprint bootFp;
    if (haveStore)
    {
        // N13 SLD-G1a-020: one session per store, from before the snapshot until the session ends
        std::string le;
        storeLock_ = store::StoreLock::acquire (s8 (p8 (dataDir_) / "userdata.sqlite"), le);
        if (! storeLock_) { error = "user data in use by another instance: " + le; return false; }
        store::Db ro;
        if (auto r = ro.openSnapshot (reg_, "data", "userdata.sqlite", &bootWal_, snapshotBudget, &bootFp); ! r.ok) { error = "user data unreadable: " + r.message; return false; }
        std::vector<store::Row> cols;
        ro.query ("SELECT name FROM pragma_table_info('roots')", {}, cols);
        bool hasId = false; for (auto& c : cols) hasId |= std::get<std::string> (c[0]) == "fs_volume";
        std::vector<store::Row> rows;
        auto q = ro.query (hasId ? "SELECT id, path, kind, fs_volume, fs_id_hi, fs_id_lo FROM roots ORDER BY added_at"
                                 : "SELECT id, path, kind, NULL, NULL, NULL FROM roots ORDER BY added_at", {}, rows);
        if (! q.ok) { error = "saved roots unreadable: " + q.message; return false; }
        for (auto& r : rows) bootRoots_.push_back (rootRecord (r));
        for (auto& r : rows)
        {
            const auto id = std::get<std::string> (r[0]); const auto path = std::get<std::string> (r[1]); const auto kind = std::get<std::string> (r[2]);
            const bool protectedKind = kind == "source" || kind == "protected";
            fs::FileIdentity saved; const bool haveSaved = std::holds_alternative<std::int64_t> (r[3]);
            if (haveSaved) { saved.volume = (std::uint64_t) std::get<std::int64_t> (r[3]); saved.idHigh = (std::uint64_t) std::get<std::int64_t> (r[4]); saved.idLow = (std::uint64_t) std::get<std::int64_t> (r[5]); }
            auto s = reg_.add (id, path, kindFrom (kind));
            if (s.ok && haveSaved && reg_.find (id)->identity != saved)
            {   // a different folder now sits at the saved path
                if (protectedKind)
                {   // conservative: protect BOTH the new folder at the path and the old identity (it may reappear)
                    if (auto o = reg_.addOffline (id + "-previous", path, kindFrom (kind), saved); ! o.ok)
                    { error = "protection unresolved for saved " + kind + " root " + path + ": " + o.error + " " + o.detail; return false; }
                    failed_.push_back ({ id, path, kind, "replaced by another folder (both protected)" });
                    continue;
                }
                reg_.remove (id);
                failed_.push_back ({ id, path, kind, "replaced by another folder (not used)" });
                continue;
            }
            if (s.ok) continue;
            const bool unavailable = s.error == "open_failed" || s.error == "root_unavailable";
            if (unavailable && protectedKind && haveSaved)
            {
                if (auto o = reg_.addOffline (id, path, kindFrom (kind), saved); ! o.ok)
                { error = "protection unresolved for saved " + kind + " root " + path + ": " + o.error + " " + o.detail; return false; }
                failed_.push_back ({ id, path, kind, "offline (still protected)" }); continue;
            }
            if (unavailable && ! protectedKind) { failed_.push_back ({ id, path, kind, "unavailable" }); continue; }
            error = "protection unresolved for saved " + kind + " root " + path + ": " + s.error + " " + s.detail;
            return false;                                                   // fail closed
        }
    }
    // the complete protection set is re-proved against every registered root before anything writable opens
    if (auto s = reg_.revalidate(); ! s.ok) { error = "protection unresolved: " + s.error + " " + s.detail; return false; }
    // N13 SLD-G1a-020: the store files must be exactly those the snapshot read (no checkpoint, replacement or
    // change since) - checked immediately before the first writable open
    if (haveStore)
    {
        if (testAfterSnapshot) testAfterSnapshot();
        store::Db::Fingerprint now;
        if (auto r = store::Db::fingerprint (reg_, "data", "userdata.sqlite", now); ! r.ok || ! (now == bootFp))
        { error = "protection unresolved: user data changed after the bootstrap snapshot (" + bootFp.text() + " -> " + now.text() + ")"; return false; }
    }
    // 2. writable stores, only now
    if (auto r = ud_.open (reg_, "data"); ! r.ok) { error = "user data: " + r.message; return false; }
    if (! storeLock_)
    {   // a store created by this session: take the session lock now (a second instance is refused from here on)
        std::string le;
        storeLock_ = store::StoreLock::acquire (s8 (p8 (dataDir_) / "userdata.sqlite"), le);
        if (! storeLock_) { ud_.db().close(); error = "user data in use by another instance: " + le; return false; }
    }
    // N11 SLD-G1a-018: this session owns the user-data store exclusively (one writer, no foreign snapshot that could
    // hold a checkpoint back); a store already in use by another instance or reader makes the session fail closed
    if (auto r = ud_.db().exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;"); ! r.ok)
    { ud_.db().close(); error = "user data in use by another instance: " + r.message; return false; }
    {   // N13 SLD-G1a-020: the live store (SQLite's own recovery) must hold exactly the root RECORDS the bootstrap
        // snapshot protected (id, path, kind and saved identity) - otherwise the session fails closed
        std::vector<store::Row> cols, live;
        ud_.db().query ("SELECT name FROM pragma_table_info('roots')", {}, cols);
        bool hasId = false; for (auto& c : cols) hasId |= std::get<std::string> (c[0]) == "fs_volume";
        if (auto q = ud_.db().query (hasId ? "SELECT id, path, kind, fs_volume, fs_id_hi, fs_id_lo FROM roots ORDER BY added_at"
                                           : "SELECT id, path, kind, NULL, NULL, NULL FROM roots ORDER BY added_at", {}, live); ! q.ok)
        { ud_.db().close(); error = "saved roots unreadable: " + q.message; return false; }
        std::vector<std::string> liveRec; for (auto& r : live) liveRec.push_back (rootRecord (r));
        if (liveRec != bootRoots_)
        { ud_.db().close(); error = "protection unresolved: saved roots differ from the bootstrap snapshot"; return false; }
    }
    if (auto r = idx_.open (reg_, "data"); ! r.ok) { error = "index: " + r.message; return false; }
    // record identities of roots saved before identities were stored
    for (auto& root : reg_.roots())
        if (root.kind != fs::RootKind::Data)
            ud_.db().run ("UPDATE roots SET fs_volume=?, fs_id_hi=?, fs_id_lo=? WHERE id=? AND fs_volume IS NULL",
                          { (std::int64_t) root.identity.volume, (std::int64_t) root.identity.idHigh, (std::int64_t) root.identity.idLow, root.id });
    lastCheckpoint_ = ud_.db().checkpoint();
    pool_ = std::make_unique<worker::WorkerPool> (exe_, writer_.get(), "data");
    return true;
}

fs::Status AppModel::addRoot (const std::string& path, fs::RootKind kind, const std::string& prefix)
{
    const std::string id = prefix + "-" + std::to_string (std::time (nullptr)) + "-" + std::to_string (reg_.roots().size());
    if (auto s = reg_.add (id, path, kind); ! s.ok) return s;
    const auto& ident = reg_.find (id)->identity;
    store::Db::Tx tx (ud_.db());
    auto r = tx.active() ? ud_.db().run ("INSERT INTO roots (id, path, kind, added_at, fs_volume, fs_id_hi, fs_id_lo) VALUES (?,?,?,?,?,?,?)",
                                         { id, path, std::string (kindName (kind)), (std::int64_t) std::time (nullptr),
                                           (std::int64_t) ident.volume, (std::int64_t) ident.idHigh, (std::int64_t) ident.idLow })
                         : store::DbResult { false, 0, tx.beginResult().message };
    if (r.ok) r = tx.commit();
    if (r.ok && testAfterRootCommit) testAfterRootCommit();
    // the row is committed (synchronous=FULL) and the bootstrap recovers committed WAL transactions, so the root is
    // durable whatever the checkpoint does; its real outcome is recorded, not assumed
    if (r.ok) lastCheckpoint_ = ud_.db().checkpoint();
    if (r.ok) r = ud_.db().verifyFiles();
    if (! r.ok) { reg_.remove (id); return fs::Status::fail ("root_not_saved", r.message); }
    return fs::Status::good();
}

fs::Status AppModel::addSource (const std::string& path) { return addRoot (path, fs::RootKind::Source, "src"); }
fs::Status AppModel::addExport (const std::string& path) { return addRoot (path, fs::RootKind::Export, "exp"); }

fs::Status AppModel::setAssets (const std::string& path)
{
    if (fs::insideByIdentity (path, appDir_)) return fs::Status::fail ("assets_inside_app_folder", path);
    if (fs::insideByIdentity (path, dataDir_)) return fs::Status::fail ("assets_inside_data_root", path);
    if (fs::insideByIdentity (dataDir_, path)) return fs::Status::fail ("data_root_inside_assets", path);
    for (auto& r : reg_.roots()) if (r.kind == fs::RootKind::Assets) return fs::Status::fail ("assets_already_set", r.path);
    return addRoot (path, fs::RootKind::Assets, "assets");
}

std::vector<RootRow> AppModel::roots()
{
    std::vector<RootRow> out;
    for (auto& r : reg_.roots()) out.push_back ({ r.id, r.path, kindName (r.kind), "ok" });
    for (auto& f : failed_) out.push_back (f);
    return out;
}

std::string AppModel::backup (std::string& error)
{
    char stamp[32]; const std::time_t t = std::time (nullptr); std::strftime (stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", std::gmtime (&t));
    std::string rel;
    if (auto r = ud_.writeBackup (*writer_, "data", stamp, rel); ! r.ok) { error = r.message; return {}; }
    return rel;
}

std::string AppModel::workerStatus()
{
    std::string err;
    auto* w = pool_->get ("scan", err);
    if (! w) return "worker unavailable: " + err;
    mj::Value req = mj::Value::object(); req.set ("op", mj::Value::string ("selfcheck"));
    const auto r = w->call (req, 10000);
    if (r.kind != worker::CallResult::Ok) return std::string ("worker selfcheck failed: ") + worker::kindName (r.kind);
    const auto il = r.result.get ("integrity_rid").i;
    std::string s = "worker ok";
    if (il == 0x1000) s += ", Low integrity";
    else if (il >= 0) s += ", integrity " + std::to_string (il);
    if (r.result.get ("in_job").b) s += ", job memory limit " + std::to_string (r.result.get ("job_memory_limit").i >> 20) + " MB";
    return s;
}
} // namespace sld::app
