#include "Stores.h"
#include "sd/Sha256.h"
#include "util/MiniJson.h"
#include <cstdio>

namespace sld::store
{
int schemaVersion (Db& db)
{
    return (int) db.scalarInt ("PRAGMA user_version").value_or (0);
}

DbResult migrate (Db& db, const std::vector<Migration>& steps, int& outVersion)
{
    int v = schemaVersion (db);
    for (const auto& m : steps)
    {
        if (m.toVersion <= v) continue;
        if (m.toVersion != v + 1) { outVersion = v; return { false, 0, "migration gap: " + std::to_string (v) + " -> " + std::to_string (m.toVersion) }; }
        Db::Tx tx (db);
        auto r = db.exec (m.sql);
        if (r.ok) r = db.exec ("PRAGMA user_version=" + std::to_string (m.toVersion));
        if (r.ok) r = tx.commit();
        if (! r.ok) { outVersion = v; r.message = "migration to v" + std::to_string (m.toVersion) + " failed: " + r.message; return r; }
        v = m.toVersion;
    }
    outVersion = v;
    return {};
}

const std::vector<Migration>& userDataMigrations()
{
    static const std::vector<Migration> steps {
        { 1, R"SQL(
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE item_user (                -- keyed by audio identity (PcmId): survives moves, renames, re-encodes
  pcm_id TEXT PRIMARY KEY, favourite INTEGER NOT NULL DEFAULT 0, rating INTEGER CHECK (rating BETWEEN 0 AND 5),
  liked INTEGER NOT NULL DEFAULT 0 CHECK (liked IN (-1,0,1)), protected INTEGER NOT NULL DEFAULT 0,
  soft_archived INTEGER NOT NULL DEFAULT 0, ok_marks TEXT, updated_at INTEGER NOT NULL);
CREATE TABLE location_user (            -- keyed by location ("<rootId>:<relpath>") when the owner means "this file here"
  location TEXT PRIMARY KEY, favourite INTEGER NOT NULL DEFAULT 0, protected INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL);
CREATE TABLE collections (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, smart_rule TEXT, created_at INTEGER NOT NULL);
CREATE TABLE collection_items (collection_id INTEGER NOT NULL REFERENCES collections(id) ON DELETE CASCADE,
  scope TEXT NOT NULL CHECK (scope IN ('pcm','location')), key TEXT NOT NULL, added_at INTEGER NOT NULL,
  PRIMARY KEY (collection_id, scope, key));
CREATE TABLE tags (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);
CREATE TABLE item_tags (tag_id INTEGER NOT NULL REFERENCES tags(id) ON DELETE CASCADE,
  scope TEXT NOT NULL CHECK (scope IN ('pcm','location')), key TEXT NOT NULL, PRIMARY KEY (tag_id, scope, key));
CREATE TABLE saved_searches (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, query TEXT NOT NULL, created_at INTEGER NOT NULL);
CREATE TABLE roots (id TEXT PRIMARY KEY, path TEXT NOT NULL, kind TEXT NOT NULL, volume_guid TEXT, marker_hash TEXT, added_at INTEGER NOT NULL);
CREATE TABLE settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE history (id INTEGER PRIMARY KEY, at INTEGER NOT NULL, kind TEXT NOT NULL, payload TEXT);
INSERT INTO meta VALUES ('store','userdata'),('created_by','SampleLibraryDudu');
)SQL" } };
    return steps;
}

const std::vector<std::string>& userDataTables()
{
    static const std::vector<std::string> t { "meta", "item_user", "location_user", "collections", "collection_items", "tags", "item_tags",
                                              "saved_searches", "roots", "settings", "history" };
    return t;
}

const std::vector<Migration>& indexMigrations()
{
    static const std::vector<Migration> steps {
        { 1, R"SQL(
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE files (id INTEGER PRIMARY KEY, root_id TEXT NOT NULL, rel_path TEXT NOT NULL,
  fs_volume INTEGER, fs_id_hi INTEGER, fs_id_lo INTEGER, size INTEGER, mtime_ns INTEGER,
  content_hash TEXT, pcm_id TEXT, generation INTEGER NOT NULL, state TEXT NOT NULL DEFAULT 'present',
  UNIQUE (root_id, rel_path));
CREATE INDEX files_pcm ON files (pcm_id);
CREATE INDEX files_content ON files (content_hash);
CREATE TABLE facts (pcm_id TEXT PRIMARY KEY, json TEXT NOT NULL);
CREATE TABLE generations (root_id TEXT NOT NULL, generation INTEGER NOT NULL, started_at INTEGER, completed_at INTEGER,
  PRIMARY KEY (root_id, generation));
INSERT INTO meta VALUES ('store','index');
)SQL" },
        { 2, R"SQL(
CREATE TABLE quarantine (   -- N01 §3: keyed by FsInstanceId + size + LastWrite; retried when any of these change
  fs_volume INTEGER NOT NULL, fs_id_hi INTEGER NOT NULL, fs_id_lo INTEGER NOT NULL, size INTEGER NOT NULL, mtime_ns INTEGER NOT NULL,
  location TEXT, op TEXT NOT NULL, reason TEXT NOT NULL, detail TEXT, at INTEGER NOT NULL,
  PRIMARY KEY (fs_volume, fs_id_hi, fs_id_lo));
)SQL" } };
    return steps;
}

DbResult UserData::open (const fs::RootRegistry& reg, const std::string& dataRootId, const std::string& rel, const std::vector<Migration>* extra)
{
    if (auto r = db_.open (reg, dataRootId, rel); ! r.ok) return r;
    std::vector<Migration> steps = userDataMigrations();
    if (extra) steps.insert (steps.end(), extra->begin(), extra->end());
    return migrate (db_, steps, version_);
}

DbResult Index::open (const fs::RootRegistry& reg, const std::string& dataRootId, const std::string& rel)
{
    if (auto r = db_.open (reg, dataRootId, rel); ! r.ok) return r;
    int v = 0; return migrate (db_, indexMigrations(), v);
}

std::vector<DuplicateGroup> Index::exactGroups (bool byPcm, int limitGroups)
{
    const std::string col = byPcm ? "pcm_id" : "content_hash";
    std::vector<DuplicateGroup> out;
    std::vector<Row> keys;
    db_.query ("SELECT " + col + " FROM files WHERE state='present' AND " + col + " IS NOT NULL GROUP BY " + col + " HAVING count(*) > 1 ORDER BY count(*) DESC, " + col + " LIMIT ?",
               { (std::int64_t) limitGroups }, keys);
    for (auto& k : keys)
    {
        DuplicateGroup g; g.key = std::get<std::string> (k[0]);
        std::vector<Row> m;
        db_.query ("SELECT root_id || ':' || rel_path FROM files WHERE state='present' AND " + col + "=? ORDER BY root_id, rel_path", { g.key }, m);
        for (auto& r : m) g.members.push_back (std::get<std::string> (r[0]));
        out.push_back (std::move (g));
    }
    return out;
}

namespace
{
mj::Value toJson (const Value& v)
{
    if (std::holds_alternative<std::monostate> (v)) return mj::Value::null();
    if (auto* n = std::get_if<std::int64_t> (&v)) return mj::Value::integer (*n);
    if (auto* d = std::get_if<double> (&v)) return mj::Value::real (*d);
    return mj::Value::string (std::get<std::string> (v));
}
Value fromJson (const mj::Value& j)
{
    switch (j.type)
    {
        case mj::Type::Null: return std::monostate {};
        case mj::Type::Int: return j.i;
        case mj::Type::Real: return j.d;
        case mj::Type::String: return j.s;
        default: return std::monostate {};
    }
}
std::string tableDigest (const std::vector<std::string>& cols, const std::vector<Row>& rows)
{
    mj::Value t = mj::Value::object(); mj::Value c = mj::Value::array(), r = mj::Value::array();
    for (auto& n : cols) c.a.push_back (mj::Value::string (n));
    for (auto& row : rows) { mj::Value rr = mj::Value::array(); for (auto& v : row) rr.a.push_back (toJson (v)); r.a.push_back (rr); }
    t.set ("columns", c); t.set ("rows", r);
    const auto s = mj::write (t); sd::Sha256 h; h.update (s.data(), s.size()); return h.finishHex();
}
} // namespace

DbResult UserData::exportJson (std::string& out)
{
    Db::Tx tx (db_);   // BEGIN IMMEDIATE: a consistent snapshot of all tables
    mj::Value root = mj::Value::object();
    root.set ("format", mj::Value::string ("sld-userdata-backup"));
    root.set ("schema_version", mj::Value::integer (version_));
    mj::Value tables = mj::Value::object(), manifest = mj::Value::object();
    for (const auto& t : userDataTables())
    {
        std::vector<Row> rows; std::vector<std::string> cols;
        auto r = db_.query ("SELECT * FROM " + t + " ORDER BY rowid", {}, rows, &cols);
        if (! r.ok) return r;
        mj::Value jt = mj::Value::object(), jc = mj::Value::array(), jr = mj::Value::array();
        for (auto& c : cols) jc.a.push_back (mj::Value::string (c));
        for (auto& row : rows) { mj::Value rr = mj::Value::array(); for (auto& v : row) rr.a.push_back (toJson (v)); jr.a.push_back (rr); }
        jt.set ("columns", jc); jt.set ("rows", jr);
        tables.set (t, jt);
        manifest.set (t, mj::Value::string (tableDigest (cols, rows)));
    }
    root.set ("tables", tables); root.set ("manifest", manifest);
    out = mj::write (root);
    return tx.commit();
}

DbResult UserData::importJson (const std::string& json)
{
    mj::Value root; std::string err;
    if (! mj::parse (json, root, err)) return { false, 0, "backup_parse_error: " + err };
    if (root.get ("format").s != "sld-userdata-backup") return { false, 0, "not_a_backup" };
    if (root.get ("schema_version").i != version_) return { false, 0, "schema_version_mismatch" };
    const auto& tables = root.get ("tables"); const auto& manifest = root.get ("manifest");
    // verify the manifest before touching the database
    for (const auto& t : userDataTables())
    {
        const auto& jt = tables.get (t);
        if (jt.type != mj::Type::Object) return { false, 0, "missing_table: " + t };
        std::vector<std::string> cols; for (auto& c : jt.get ("columns").a) cols.push_back (c.s);
        std::vector<Row> rows; for (auto& rr : jt.get ("rows").a) { Row row; for (auto& v : rr.a) row.push_back (fromJson (v)); rows.push_back (row); }
        if (tableDigest (cols, rows) != manifest.get (t).s) return { false, 0, "manifest_mismatch: " + t };
    }
    Db::Tx tx (db_);
    db_.exec ("PRAGMA defer_foreign_keys=ON");
    for (const auto& t : userDataTables())
    {
        if (db_.scalarInt ("SELECT count(*) FROM " + t + (t == "meta" ? " WHERE key NOT IN ('store','created_by')" : "")).value_or (1) != 0)
            return { false, 0, "restore_target_not_empty: " + t };
        if (t == "meta") db_.exec ("DELETE FROM meta");
        const auto& jt = tables.get (t);
        std::string colList, qs;
        for (size_t i = 0; i < jt.get ("columns").a.size(); ++i) { colList += (i ? "," : "") + jt.get ("columns").a[i].s; qs += i ? ",?" : "?"; }
        for (auto& rr : jt.get ("rows").a)
        {
            Row row; for (auto& v : rr.a) row.push_back (fromJson (v));
            auto r = db_.run ("INSERT INTO " + t + " (" + colList + ") VALUES (" + qs + ")", row);
            if (! r.ok) return r;   // Tx destructor rolls back everything
        }
    }
    return tx.commit();
}

DbResult UserData::writeBackup (const fs::SafeWriter& w, const std::string& dataRootId, const std::string& stamp, std::string& outRel)
{
    std::string json;
    if (auto r = exportJson (json); ! r.ok) return r;
    outRel = "backups/userdata-" + stamp + ".json";
    auto wr = w.createNew (dataRootId, outRel, std::vector<std::uint8_t> (json.begin(), json.end()));
    if (! wr.status.ok) return { false, 0, "backup_write_failed: " + wr.status.error + " " + wr.status.detail };
    return {};
}

std::string UserData::contentDigest()
{
    std::string json;
    if (! exportJson (json).ok) return {};
    mj::Value root; std::string err; mj::parse (json, root, err);
    return mj::write (root.get ("manifest"));
}
} // namespace sld::store
