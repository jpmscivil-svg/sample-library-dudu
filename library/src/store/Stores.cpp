#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <map>
#include <unordered_set>
#include "Stores.h"
#include "sd/Sha256.h"
#include "util/MiniJson.h"
#include <cctype>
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
        if (! tx.active()) { outVersion = v; return { false, tx.beginResult().code, "migration_begin_failed: " + tx.beginResult().message }; }
        auto r = db.exec (m.sql);
        if (r.ok) r = db.exec ("PRAGMA user_version=" + std::to_string (m.toVersion));
        if (r.ok) r = tx.commit();
        if (! r.ok) { outVersion = v; r.message = "migration to v" + std::to_string (m.toVersion) + " failed: " + r.message; return r; }
        v = m.toVersion;
    }
    outVersion = v;
    return db.verifyFiles();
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
)SQL" },
        { 2, R"SQL(
ALTER TABLE roots ADD COLUMN fs_volume INTEGER;
ALTER TABLE roots ADD COLUMN fs_id_hi INTEGER;
ALTER TABLE roots ADD COLUMN fs_id_lo INTEGER;
)SQL" },
        { 3, R"SQL(
-- L0b WP3: location-scoped user data of a REPLACED file (or of a move whose target already had its own) is kept here,
-- complete, until the owner re-attaches or discards it. Nothing is applied to new content silently.
CREATE TABLE reattach_offers (id INTEGER PRIMARY KEY, location TEXT NOT NULL, reason TEXT NOT NULL,
  old_content_hash TEXT, old_pcm_id TEXT, payload TEXT NOT NULL, created_at INTEGER NOT NULL);
)SQL" },
        { 4, R"SQL(
-- N19 §6 C: a publication that failed verification and could not be moved back (Windows: files in it held open by
-- another process) stays at the export name. It is recorded here with its actual path and reason, shown as NOT a valid
-- export, and never used, opened or offered as one. Nothing removes it automatically.
CREATE TABLE invalid_publications (id INTEGER PRIMARY KEY, root_id TEXT NOT NULL, rel TEXT NOT NULL, abs_path TEXT NOT NULL,
  reason TEXT NOT NULL, at INTEGER NOT NULL);
)SQL" },
        { 5, R"SQL(
-- N20 R4-03: location-scoped user data is looked up by (scope, key) and offers by location when index events are
-- applied; without these, applying each event scanned the whole table. INDEXES ONLY: the tables are unchanged, so a
-- backup written at version 4 has exactly this layout and is still accepted (see kSameTablesSince).
CREATE INDEX item_tags_key ON item_tags (scope, key);
CREATE INDEX collection_items_key ON collection_items (scope, key);
CREATE INDEX reattach_offers_location ON reattach_offers (location);
)SQL" },
        { 6, R"SQL(
-- N20 R5-02: when the OWNER last added, changed or removed each location-scoped row (favourite/protected, tag,
-- collection entry). Applying a replaced event then keeps on the location the rows changed after the new file appeared
-- (they were made on the new file) and offers only the rest (the departed item's). The app's own writes (applying
-- index events, restoring a backup) are not edits: they run with the transaction-local 'system_write' setting.
-- Not part of the backup (userDataTables is unchanged: a v4/v5 backup has exactly this layout).
CREATE TABLE location_edits (location TEXT NOT NULL, kind TEXT NOT NULL, ref INTEGER NOT NULL, at INTEGER NOT NULL,
  deleted INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (location, kind, ref));
CREATE TRIGGER le_user_ins AFTER INSERT ON location_user WHEN NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.location, 'user', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_user_upd AFTER UPDATE ON location_user WHEN NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.location, 'user', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_user_del AFTER DELETE ON location_user WHEN NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (OLD.location, 'user', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 1)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_tag_ins AFTER INSERT ON item_tags WHEN NEW.scope = 'location' AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.key, 'tag', NEW.tag_id, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_tag_del AFTER DELETE ON item_tags WHEN OLD.scope = 'location' AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (OLD.key, 'tag', OLD.tag_id, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 1)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_col_ins AFTER INSERT ON collection_items WHEN NEW.scope = 'location' AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.key, 'collection', NEW.collection_id, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_col_upd AFTER UPDATE ON collection_items WHEN NEW.scope = 'location' AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.key, 'collection', NEW.collection_id, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
CREATE TRIGGER le_col_del AFTER DELETE ON collection_items WHEN OLD.scope = 'location' AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (OLD.key, 'collection', OLD.collection_id, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 1)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted; END;
)SQL" },
        { 7, R"SQL(
-- N20 R8-01: favourite and protected are two owner facts in one row; their edits are logged separately ('fav', 'prot'),
-- so editing one never makes the other uncertain (or takes it away from the item it belongs to).
DROP TRIGGER le_user_ins;
DROP TRIGGER le_user_upd;
DROP TRIGGER le_user_del;
CREATE TRIGGER le_user_ins7 AFTER INSERT ON location_user WHEN NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.location, 'fav', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted;
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.location, 'prot', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted;
END;
CREATE TRIGGER le_fav_upd7 AFTER UPDATE OF favourite ON location_user WHEN OLD.favourite IS NOT NEW.favourite AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.location, 'fav', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted;
END;
CREATE TRIGGER le_prot_upd7 AFTER UPDATE OF protected ON location_user WHEN OLD.protected IS NOT NEW.protected AND NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (NEW.location, 'prot', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 0)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted;
END;
CREATE TRIGGER le_user_del7 AFTER DELETE ON location_user WHEN NOT EXISTS (SELECT 1 FROM settings WHERE key = 'system_write') BEGIN
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (OLD.location, 'fav', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 1)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted;
  INSERT INTO location_edits (location, kind, ref, at, deleted) VALUES (OLD.location, 'prot', 0, CAST (ROUND ((julianday ('now') - 2440587.5) * 86400000.0) AS INTEGER), 1)
    ON CONFLICT (location, kind, ref) DO UPDATE SET at = excluded.at, deleted = excluded.deleted;
END;
)SQL" },
        { 8, R"SQL(
-- L0c (design D2 4.4/4.5, C0): Kit Builder drafts, label overrides, MIDI profiles, grouping edits, removed roots.
-- Size caps keep every backed-up value far below the restore's per-value limit (1 MiB, design review B1-01).
ALTER TABLE roots ADD COLUMN removed_at INTEGER;           -- a removed source: unregistered, its user data kept
CREATE TABLE kit_drafts (id INTEGER PRIMARY KEY, name TEXT NOT NULL, kit_json TEXT NOT NULL CHECK (length (kit_json) <= 262144),
  created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
CREATE TABLE kit_draft_pads (draft_id INTEGER NOT NULL REFERENCES kit_drafts(id) ON DELETE CASCADE,
  pad INTEGER NOT NULL CHECK (pad BETWEEN 0 AND 127), json TEXT NOT NULL CHECK (length (json) <= 262144), PRIMARY KEY (draft_id, pad));
-- undo history: NOT owner authority, NOT in the backup (bounded per op; pruned per draft by the app)
CREATE TABLE kit_ops (draft_id INTEGER NOT NULL REFERENCES kit_drafts(id) ON DELETE CASCADE, seq INTEGER NOT NULL,
  op_json TEXT NOT NULL CHECK (length (op_json) <= 65536), PRIMARY KEY (draft_id, seq));
CREATE TABLE label_override (pcm_id TEXT PRIMARY KEY, family TEXT NOT NULL, role TEXT NOT NULL, articulation TEXT,
  at INTEGER NOT NULL);
CREATE TABLE profiles (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, dudumap_json TEXT NOT NULL CHECK (length (dudumap_json) <= 262144),
  role_bindings_json TEXT NOT NULL CHECK (length (role_bindings_json) <= 262144), updated_at INTEGER NOT NULL);
CREATE TABLE grouping_edits (group_key TEXT PRIMARY KEY, json TEXT NOT NULL CHECK (length (json) <= 262144), at INTEGER NOT NULL);
-- the identity an edit was made against (location-scoped edits, design D2 4.2): NOT in the backup, like location_edits
CREATE TABLE edit_identity (location TEXT NOT NULL, kind TEXT NOT NULL, identity_json TEXT NOT NULL, at INTEGER NOT NULL,
  PRIMARY KEY (location, kind));
)SQL" } };
    return steps;
}

// L0c (design D2 4.5, review B1-06): what each schema version's backup contains, explicitly. A backup of an older
// version has exactly the tables and columns of THAT version; on restore the newer tables stay empty and the newer
// columns take their defaults. Unknown tables or columns are still refused.
namespace
{
struct AddedTable { const char* table; int version; };
const AddedTable kAddedTables[] = { { "kit_drafts", 8 }, { "kit_draft_pads", 8 }, { "label_override", 8 }, { "profiles", 8 }, { "grouping_edits", 8 } };
struct AddedColumn { const char* table; const char* column; int version; };
const AddedColumn kAddedColumns[] = { { "roots", "removed_at", 8 } };
} // namespace
constexpr int kOldestRestorableVersion = 4;                 // N20 R4-03: v4..v7 share one table layout
std::vector<std::string> userDataTablesAt (int version)
{
    std::vector<std::string> out;
    for (const auto& t : userDataTables())
    {
        bool later = false;
        for (const auto& a : kAddedTables) if (t == a.table && a.version > version) later = true;
        if (! later) out.push_back (t);
    }
    return out;
}
bool columnInVersion (const std::string& table, const std::string& column, int version)
{
    for (const auto& a : kAddedColumns) if (table == a.table && column == a.column && a.version > version) return false;
    return true;
}

const std::vector<std::string>& userDataTables()
{
    static const std::vector<std::string> t { "meta", "item_user", "location_user", "collections", "collection_items", "tags", "item_tags",
                                              "saved_searches", "roots", "settings", "history", "reattach_offers", "invalid_publications",
                                              "kit_drafts", "kit_draft_pads", "label_override", "profiles", "grouping_edits" };   // + L0c v8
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
)SQL" },
        { 3, R"SQL(
-- N09 SLD-G1a-015: container facts (declared format, bit depth, grid, ...) belong to the FILE (ContentHash): the same
-- audio (PcmId) in a WAV and a FLAC can have different container facts. Acoustic descriptors belong to the audio
-- (PcmId) and carry the version of the analysis that produced them.
DROP TABLE facts;
CREATE TABLE container_facts (content_hash TEXT PRIMARY KEY, format TEXT NOT NULL, json TEXT NOT NULL, facts_version INTEGER NOT NULL);
CREATE TABLE audio_descriptors (pcm_id TEXT NOT NULL, descriptor_version INTEGER NOT NULL, json TEXT NOT NULL, PRIMARY KEY (pcm_id, descriptor_version));
)SQL" },
        { 4, R"SQL(
-- L0b scanner (N01 §5.4): completion is per DIRECTORY. A file is missing only if its directory was fully enumerated in
-- the generation and the file was absent; unreadable directories keep their previous state; a killed scan resumes the
-- open generation from the last committed batch.
CREATE TABLE scan_dirs (root_id TEXT NOT NULL, generation INTEGER NOT NULL, rel_dir TEXT NOT NULL,
  state TEXT NOT NULL,                 -- pending | done | unreadable | gone
  detail TEXT, PRIMARY KEY (root_id, generation, rel_dir));
ALTER TABLE files ADD COLUMN dir_rel TEXT;          -- parent directory ("" = root)
ALTER TABLE files ADD COLUMN ctime_ns INTEGER;
ALTER TABLE files ADD COLUMN weak_id INTEGER NOT NULL DEFAULT 0;
ALTER TABLE files ADD COLUMN detail TEXT;           -- why a file is not verified (unstable, busy, unsupported, ...)
ALTER TABLE files ADD COLUMN format TEXT;
CREATE INDEX files_dir ON files (root_id, dir_rel);
CREATE INDEX files_fsid ON files (fs_volume, fs_id_hi, fs_id_lo);
)SQL" },
        { 5, R"SQL(
-- L0b WP3 (N01 §5.2): identity events for the user-data authority. moved = same FsInstanceId and same ContentHash at
-- a new Location (location-scoped user data follows); replaced = same Location with a new FsInstanceId or a new
-- ContentHash (a NEW item: location-scoped user data is offered for re-attachment, never moved silently).
ALTER TABLE files ADD COLUMN new_location INTEGER NOT NULL DEFAULT 0;
CREATE TABLE index_events (id INTEGER PRIMARY KEY, kind TEXT NOT NULL CHECK (kind IN ('moved','replaced')),
  root_id TEXT NOT NULL, rel_path TEXT NOT NULL, from_root_id TEXT, from_rel_path TEXT,
  old_content_hash TEXT, old_pcm_id TEXT, new_content_hash TEXT, new_pcm_id TEXT, generation INTEGER NOT NULL, at INTEGER NOT NULL);
)SQL" },
        { 6, R"SQL(
-- L0b WP7 (L-P2 at 100 k): measured flags as bits on the file row (store::kFact*), written by the scanner, so Discover
-- never parses JSON per row; and the set of PcmIds shared by more than one present file, rebuilt after every scan.
ALTER TABLE files ADD COLUMN facts_flags INTEGER;
UPDATE files SET facts_flags = (SELECT
    (json_extract(c.json, '$.digital_silence') = 1) * 1
  | (json_extract(c.json, '$.identical_channels') = 1) * 2
  | (json_extract(c.json, '$.inverted_copy') = 1) * 4
  | (json_array_length(c.json, '$.silent_channels') > 0) * 8
  | (EXISTS (SELECT 1 FROM json_each(c.json, '$.flat_top_runs') WHERE value > 0)) * 16
  | (json_extract(c.json, '$.float') = 1) * 32
  | (json_extract(c.json, '$.grid') LIKE '%grid in%') * 64
  FROM container_facts c WHERE c.content_hash = files.content_hash);
CREATE TABLE dup_pcm (pcm_id TEXT PRIMARY KEY) WITHOUT ROWID;
INSERT INTO dup_pcm SELECT pcm_id FROM files WHERE state = 'present' AND pcm_id IS NOT NULL GROUP BY pcm_id HAVING count(*) > 1;
)SQL" },
        { 7, R"SQL(
-- L0b W4: the generation in which a row was inserted. new_location ("a candidate move target") expires once the row's
-- own root completes a later generation, so a long-standing name of a file never becomes the target of a "move" when
-- another name (hard link) of the same file disappears.
ALTER TABLE files ADD COLUMN born_gen INTEGER;
UPDATE files SET born_gen = generation;
UPDATE files SET new_location = 0;
)SQL" },
        { 8, R"SQL(
-- N20 R1-01: the LAST VERIFIED identity of each location (content hash, PcmId, file id) survives any later state
-- (missing, busy, unstable, failed, quarantined, unsupported). Replacement and move decisions compare against it, so
-- an intermediate state can never make new content inherit an old item's user data. links: names of the file.
ALTER TABLE files ADD COLUMN lv_hash TEXT;
ALTER TABLE files ADD COLUMN lv_pcm TEXT;
ALTER TABLE files ADD COLUMN lv_vol INTEGER;
ALTER TABLE files ADD COLUMN lv_hi INTEGER;
ALTER TABLE files ADD COLUMN lv_lo INTEGER;
ALTER TABLE files ADD COLUMN links INTEGER NOT NULL DEFAULT 1;
UPDATE files SET lv_hash = content_hash, lv_pcm = pcm_id, lv_vol = fs_volume, lv_hi = fs_id_hi, lv_lo = fs_id_lo
  WHERE state IN ('present', 'missing', 'moved') AND content_hash IS NOT NULL;
CREATE INDEX files_lv ON files (lv_vol, lv_hi, lv_lo);
)SQL" },
        { 9, R"SQL(
-- N20 R2-01/R2-02: a replaced event records the file id of the item that left the location (so the item can be found
-- again at a new location in the same scan: rename-away + reuse, swaps, chains), and which scan (root + generation)
-- produced it (events are applied only once their scan has completed, and a scan's events are applied together).
-- 'ambiguous' (N20 R2-09): an item that could have come from several missing names of one file; its data is offered.
CREATE TABLE index_events_v9 (id INTEGER PRIMARY KEY, kind TEXT NOT NULL CHECK (kind IN ('moved','replaced','ambiguous')),
  root_id TEXT NOT NULL, rel_path TEXT NOT NULL, from_root_id TEXT, from_rel_path TEXT,
  old_content_hash TEXT, old_pcm_id TEXT, new_content_hash TEXT, new_pcm_id TEXT, generation INTEGER NOT NULL, at INTEGER NOT NULL,
  old_vol INTEGER, old_hi INTEGER, old_lo INTEGER, scan_root TEXT);
INSERT INTO index_events_v9 (id, kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, new_content_hash, new_pcm_id, generation, at, scan_root)
  SELECT id, kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, new_content_hash, new_pcm_id, generation, at, root_id FROM index_events;
DROP TABLE index_events;
ALTER TABLE index_events_v9 RENAME TO index_events;
)SQL" },
        { 10, R"SQL(
-- N20 R3-01/R3-02: events are applied as soon as they are committed (no longer held until their scan completes): a
-- replaced location's data becomes an offer at once. When the same scan later finds the departed item at a new
-- location, it records a NEW 'moved' event naming the replaced event it continues (from_event): that move takes its data
-- from the replaced offer, never from the live data at the old location (which belongs to the new occupant).
-- N20 R3-04: the pairing and the per-scan lookups are indexed.
ALTER TABLE index_events ADD COLUMN from_event INTEGER;
CREATE INDEX index_events_scan ON index_events (scan_root, generation, kind);
)SQL" },
        { 11, R"SQL(
-- N20 R5-02: a replaced event records when the NEW file appeared at the location (its change time, ms): user-data rows
-- the owner changed after that were made on the new file and stay with it; a continuing move copies the value.
ALTER TABLE index_events ADD COLUMN new_since INTEGER;
)SQL" },
        { 12, R"SQL(
-- N20 R6-01/02/06: new_since (the writer's clock) is NOT evidence of which file an edit was meant for, and is no longer
-- used (kept NULL). Instead a replaced event records old_checked_at: when THIS library last checked the departed item
-- at that location (the start of that scan; this machine's clock, like the owner-edit log). Rows the owner last changed
-- before that certainly belong to the departed item; rows changed since are uncertain - offered, never guessed.
ALTER TABLE index_events ADD COLUMN old_checked_at INTEGER;
)SQL" },
        { 13, R"SQL(
-- L0c C3 (design D2 4.3): the path label of each file (genre-neutral role model, deterministic lexicon), with the token
-- that produced it. A cache like everything here: recomputed when the lexicon version or the path changes
-- (label_ver / label_path). The owner's override lives in user data (label_override) and wins.
ALTER TABLE files ADD COLUMN label_family TEXT;
ALTER TABLE files ADD COLUMN label_role TEXT;
ALTER TABLE files ADD COLUMN label_art TEXT;
ALTER TABLE files ADD COLUMN label_evidence TEXT;
ALTER TABLE files ADD COLUMN label_path TEXT;
ALTER TABLE files ADD COLUMN label_ver INTEGER NOT NULL DEFAULT 0;
CREATE INDEX files_label ON files (label_family, label_role);
CREATE INDEX files_label_ver ON files (label_ver);
)SQL" },
        { 14, R"SQL(
-- L0d review B3-11 (L-P7 <= 256 B per audio, measured in pages): one descriptor is a 129-byte BLOB (32 little-endian
-- floats + a partial flag) in a WITHOUT ROWID table (the key is stored once). Descriptors are a cache: the previous
-- JSON rows are dropped and recomputed by the next describe pass.
DROP TABLE audio_descriptors;
CREATE TABLE audio_descriptors (pcm_id TEXT NOT NULL, descriptor_version INTEGER NOT NULL, vec BLOB NOT NULL,
  PRIMARY KEY (pcm_id, descriptor_version)) WITHOUT ROWID;
)SQL" } };
    return steps;
}

DbResult UserData::openInMemory()
{
    if (auto r = db_.openMemory(); ! r.ok) return r;
    return migrate (db_, userDataMigrations(), version_);
}

DbResult UserData::open (const fs::RootRegistry& reg, const std::string& dataRootId, const std::string& rel, const std::vector<Migration>* extra)
{
    if (auto r = db_.open (reg, dataRootId, rel); ! r.ok) return r;
    // N20 bounded saves (design v2 4.1): every file-backed user-data store records each commit's intent before it is
    // written - from the first write on (the migrations), so the strict bootstrap snapshot can tell an interrupted save
    if (auto r = db_.enableCommitIntent(); ! r.ok) { db_.close(); return r; }
    std::vector<Migration> steps = userDataMigrations();
    if (extra) steps.insert (steps.end(), extra->begin(), extra->end());
    return migrate (db_, steps, version_);
}

DbResult Index::open (const fs::RootRegistry& reg, const std::string& dataRootId, const std::string& rel)
{
    if (auto r = db_.open (reg, dataRootId, rel); ! r.ok) return r;
    // N20 design v2 4.4: the index is not snapshotted at bootstrap (SQLite's own recovery drops an interrupted write), so
    // its large transactions may spill to the WAL as SQLite normally does - memory stays bounded
    if (auto r = db_.exec ("PRAGMA cache_spill=ON"); ! r.ok) { db_.close(); return r; }
    int v = 0; return migrate (db_, indexMigrations(), v);
}

DbResult Index::exactGroups (bool byPcm, const GroupPage& page, std::vector<DuplicateGroup>& out)
{
    out.clear();
    if (page.offset < 0 || page.limit < 1 || page.limit > 10000 || page.memberLimit < 1 || page.memberLimit > 100000)
        return { false, 0, "bad_page" };
    const std::string col = byPcm ? "pcm_id" : "content_hash";        // fixed column names, never caller text
    // one read transaction: groups and their members come from the same snapshot (holding the connection's ownership
    // lock: N20 bounded saves - no other thread's statement inside it)
    Db::ReadTx rtx (db_);
    if (! rtx.beginResult().ok) return rtx.beginResult();
    std::vector<Row> keys;
    if (auto r = db_.query ("SELECT " + col + ", count(*) FROM files WHERE state='present' AND " + col + " IS NOT NULL GROUP BY " + col +
                            " HAVING count(*) > 1 ORDER BY count(*) DESC, " + col + " LIMIT ? OFFSET ?",
                            { (std::int64_t) page.limit, (std::int64_t) page.offset }, keys); ! r.ok) return r;
    for (auto& k : keys)
    {
        DuplicateGroup g; g.key = std::get<std::string> (k[0]); g.total = std::get<std::int64_t> (k[1]);
        std::vector<Row> m;
        if (auto r = db_.query ("SELECT root_id || ':' || rel_path FROM files WHERE state='present' AND " + col + "=? ORDER BY root_id, rel_path LIMIT ?",
                                { g.key, (std::int64_t) page.memberLimit }, m); ! r.ok) return r;
        for (auto& r : m) g.members.push_back (std::get<std::string> (r[0]));
        out.push_back (std::move (g));
    }
    return {};
}

DbResult Index::rebuildDuplicates (const std::string& excludeRootsJson)
{
    Db::Tx tx (db_);
    if (! tx.active()) return tx.beginResult();
    if (auto r = db_.exec ("DELETE FROM dup_pcm"); ! r.ok) return r;
    if (auto r = db_.run ("INSERT INTO dup_pcm SELECT pcm_id FROM files WHERE state = 'present' AND pcm_id IS NOT NULL"
                          " AND root_id NOT IN (SELECT value FROM json_each (?)) GROUP BY pcm_id HAVING count(*) > 1", { excludeRootsJson }); ! r.ok) return r;
    return tx.commit();
}

int factsFlags (const std::string& factsJson)
{
    mj::Value v; std::string e;
    if (factsJson.empty() || ! mj::parse (factsJson, v, e) || v.type != mj::Type::Object) return 0;
    auto b = [&] (const char* k) { const auto& x = v.get (k); return x.type == mj::Type::Bool && x.b; };
    auto anyPositive = [&] (const char* k) { const auto& x = v.get (k); if (x.type != mj::Type::Array) return false;
                                             for (auto& e2 : x.a) if ((e2.type == mj::Type::Int && e2.i > 0) || (e2.type == mj::Type::Real && e2.d > 0)) return true; return false; };
    const auto& sc = v.get ("silent_channels"); const auto& g = v.get ("grid");
    int f = 0;
    if (b ("digital_silence")) f |= kFactDigitalSilence;
    if (b ("identical_channels")) f |= kFactIdenticalChannels;
    if (b ("inverted_copy")) f |= kFactInvertedCopy;
    if (sc.type == mj::Type::Array && ! sc.a.empty()) f |= kFactSilentChannel;
    if (anyPositive ("flat_top_runs")) f |= kFactFlatTop;
    if (b ("float")) f |= kFactFloat;
    if (g.type == mj::Type::String)                         // case-insensitive, as migration 6's LIKE
    { std::string lg; for (char c : g.s) lg += (char) std::tolower ((unsigned char) c); if (lg.find ("grid in") != std::string::npos) f |= kFactGridBelowContainer; }
    return f;
}

std::vector<DuplicateGroup> Index::exactGroups (bool byPcm, int limitGroups)
{
    std::vector<DuplicateGroup> out; GroupPage p; p.limit = limitGroups;
    exactGroups (byPcm, p, out);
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

// N20 R5-07/R5-03: the same text as tableDigest's mj::write of {"columns":[...],"rows":[...]}, produced and hashed row by
// row (optionally appended to `out`), so no table is ever held as a JSON tree or as a vector of rows
struct TableHasher
{
    sd::Sha256 h; std::string* out = nullptr; bool first = true;
    static std::string key (const std::string& k) { return mj::write (mj::Value::string (k)); }
    void put (const std::string& x) { if (out) *out += x; h.update (x.data(), x.size()); }
    void begin (const std::vector<std::string>& cols)
    {
        std::string x = "{" + key ("columns") + ":[";
        for (size_t i = 0; i < cols.size(); ++i) x += (i ? "," : "") + key (cols[i]);
        put (x + "]," + key ("rows") + ":[");
    }
    void row (const Row& r, size_t from = 0)
    {
        std::string x = first ? "[" : ",["; first = false;
        for (size_t i = from; i < r.size(); ++i) x += (i > from ? "," : "") + mj::write (toJson (r[i]));
        put (x + "]");
    }
    std::string finish() { put ("]}"); return h.finishHex(); }
};
// the stored table, streamed in rowid pages
DbResult streamTable (Db& db, const std::string& t, TableHasher& th, const std::vector<std::string>* only = nullptr)
{
    std::vector<std::string> cols;
    { std::vector<Row> none; if (auto r = db.query ("SELECT * FROM " + t + " LIMIT 0", {}, none, &cols); ! r.ok) return r; }
    std::string sel = "*";
    if (only)
    {   // L0c: a backup of an older version is hashed over exactly its own columns (names from the fixed schema)
        cols = *only; sel.clear();
        for (size_t i = 0; i < cols.size(); ++i) sel += (i ? "," : "") + std::string ("\"") + cols[i] + "\"";
    }
    th.begin (cols);
    std::int64_t after = std::numeric_limits<std::int64_t>::min(); bool first = true;
    for (;;)
    {
        std::vector<Row> page;
        // N20 R6-09: the first page includes the lowest possible rowid (INT64_MIN), later pages continue after the last
        if (auto r = db.query ("SELECT rowid, " + sel + " FROM " + t + (first ? " WHERE rowid >= ?" : " WHERE rowid > ?") + " ORDER BY rowid LIMIT 4096", { after }, page); ! r.ok) return r;
        first = false;
        if (page.empty()) break;
        for (auto& row : page) th.row (row, 1);
        after = std::get<std::int64_t> (page.back()[0]);
    }
    return {};
}
} // namespace

// L0c: the digest a backup's manifest holds for one table (columns + rows), by the same hasher the restore uses
std::string hashBackupTable (const mj::Value& table)
{
    TableHasher th; std::vector<std::string> cn;
    for (auto& c : table.get ("columns").a) cn.push_back (c.s);
    th.begin (cn);
    for (auto& r : table.get ("rows").a) { Row row; for (auto& x : r.a) row.push_back (fromJson (x)); th.row (row); }
    return th.finish();
}

DbResult UserData::exportJson (std::string& out)
{
    // N20 R5-07: written as a stream - no JSON tree of the whole store (that peaked at +1.7 GB for a 42 MB backup in the UI
    // process, budget 800 MB). Rows are read in rowid pages; each table's text is hashed as it is written. The text is
    // byte-identical to the former mj::write of the tree (same writer for every scalar), so the manifest digests - and
    // importJson, which re-hashes the parsed tables - are unchanged.
    Db::Tx tx (db_);   // BEGIN IMMEDIATE: a consistent snapshot of all tables
    if (! tx.active()) return tx.beginResult().ok ? DbResult { false, 0, "no_transaction" } : tx.beginResult();
    auto key = [] (const std::string& k) { return mj::write (mj::Value::string (k)); };
    out.clear();
    out += "{" + key ("format") + ":" + key ("sld-userdata-backup") + "," + key ("store") + ":" + key ("userdata") + ","
         + key ("schema_version") + ":" + mj::write (mj::Value::integer (version_)) + "," + key ("tables") + ":{";
    std::vector<std::pair<std::string, std::string>> digests;
    bool firstTable = true;
    for (const auto& t : userDataTables())
    {
        if (! firstTable) out += ",";
        firstTable = false;
        out += key (t) + ":";
        TableHasher th; th.out = &out;
        if (auto r = streamTable (db_, t, th); ! r.ok) return r;
        digests.push_back ({ t, th.finish() });
    }
    out += "}," + key ("manifest") + ":{";
    for (size_t i = 0; i < digests.size(); ++i) out += (i ? "," : "") + key (digests[i].first) + ":" + key (digests[i].second);
    out += "}}";
    if (auto c = tx.commit(); ! c.ok) return c;
    return db_.verifyFiles();
}

namespace
{
struct ColInfo { std::string name, type; };
std::vector<ColInfo> tableColumns (Db& db, const std::string& table)   // table is from the fixed whitelist
{
    std::vector<ColInfo> out; std::vector<Row> rows;
    db.query ("SELECT name, upper(type) FROM pragma_table_info(?) ORDER BY cid", { table }, rows);
    for (auto& r : rows) out.push_back ({ std::get<std::string> (r[0]), std::get<std::string> (r[1]) });
    return out;
}
bool typeOk (const std::string& declared, const mj::Value& v)
{
    if (v.type == mj::Type::Null) return true;                          // NOT NULL is enforced by SQLite itself
    if (declared.find ("INT") != std::string::npos) return v.type == mj::Type::Int;
    if (declared.find ("TEXT") != std::string::npos || declared.find ("CHAR") != std::string::npos) return v.type == mj::Type::String;
    if (declared.find ("REAL") != std::string::npos) return v.type == mj::Type::Real || v.type == mj::Type::Int;
    return v.type == mj::Type::Int || v.type == mj::Type::Real || v.type == mj::Type::String;
}
} // namespace

// N09 SLD-G1a-009: nothing from the backup is trusted as SQL. Table names come from the fixed whitelist and column
// names from the live schema; the backup must match both exactly (names, order, count, value types), carry the same
// store and schema version, contain no duplicate or unknown keys, and stay within size limits. The manifest detects
// accidental damage only (it is not an authenticity check); after the inserts the restored tables are hashed again
// and must equal the manifest before the transaction commits.
namespace
{
// N20 R6-05: a strict scanner over the backup text. The document is never parsed as a whole (that tree was ~11x the
// backup's size); objects are walked key by key with spans, and each ROW is parsed on its own. Same strictness as the
// whole-document parse: unknown, missing or duplicate keys, trailing commas and trailing text are refused.
struct JScan
{
    const std::string& t; size_t i = 0; std::string err;
    explicit JScan (const std::string& s, size_t at = 0) : t (s), i (at) {}
    bool fail (const std::string& m) { if (err.empty()) err = m + " at " + std::to_string (i); return false; }
    void ws() { while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) ++i; }
    bool skipString()
    {
        if (i >= t.size() || t[i] != '"') return fail ("string expected");
        for (++i; i < t.size(); ++i) { if (t[i] == '\\') { ++i; continue; } if (t[i] == '"') { ++i; return true; } }
        return fail ("unterminated string");
    }
    bool skipValue (int depth = 0)
    {
        ws();
        if (depth > 64) return fail ("too deep");
        if (i >= t.size()) return fail ("value expected");
        const char c = t[i];
        if (c == '"') return skipString();
        if (c == '{' || c == '[')
        {
            const char close = c == '{' ? '}' : ']'; ++i; ws();
            if (i < t.size() && t[i] == close) { ++i; return true; }
            for (;;)
            {
                if (c == '{') { ws(); if (! skipString()) return false; ws(); if (i >= t.size() || t[i] != ':') return fail ("':' expected"); ++i; }
                if (! skipValue (depth + 1)) return false;
                ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == close) { ++i; return true; }
                return fail ("',' or close expected");
            }
        }
        const size_t b = i;
        while (i < t.size() && t[i] != ',' && t[i] != '}' && t[i] != ']' && t[i] != ' ' && t[i] != '\n' && t[i] != '\r' && t[i] != '\t') ++i;
        return i > b ? true : fail ("value expected");
    }
    // the members of the object starting at i: key -> [begin, end) of its value; duplicate keys refused
    bool members (std::vector<std::pair<std::string, std::pair<size_t, size_t>>>& out)
    {
        std::unordered_set<std::string> seen;
        ws(); if (i >= t.size() || t[i] != '{') return fail ("object expected");
        ++i; ws();
        if (i < t.size() && t[i] == '}') { ++i; return true; }
        for (;;)
        {
            ws(); const size_t kb = i; if (! skipString()) return false;
            mj::Value k; std::string e; if (! mj::parse (t.substr (kb, i - kb), k, e) || k.type != mj::Type::String) return fail ("bad key");
            if (! seen.insert (k.s).second) return fail ("duplicate key " + k.s);   // N20 R7-08: O(1), not a scan
            ws(); if (i >= t.size() || t[i] != ':') return fail ("':' expected"); ++i; ws();
            const size_t vb = i; if (! skipValue()) return false;
            out.push_back ({ k.s, { vb, i } });
            ws();
            if (i < t.size() && t[i] == ',') { ++i; continue; }
            if (i < t.size() && t[i] == '}') { ++i; return true; }
            return fail ("',' or '}' expected");
        }
    }
    // each element of the array spanning [b, e), as its own text
    template <class F> bool elements (size_t b, size_t e, F&& each)
    {
        i = b; ws(); if (i >= e || t[i] != '[') return fail ("array expected");
        ++i; ws();
        if (i < e && t[i] == ']') { ++i; return true; }
        for (;;)
        {
            ws(); const size_t vb = i; if (! skipValue()) return false;
            if (! each (vb, i)) return false;
            ws();
            if (i < e && t[i] == ',') { ++i; continue; }
            if (i < e && t[i] == ']') { ++i; return true; }
            return fail ("',' or ']' expected");
        }
    }
};
using Spans = std::vector<std::pair<std::string, std::pair<size_t, size_t>>>;
const std::pair<size_t, size_t>* spanOf (const Spans& s, const std::string& k) { for (auto& x : s) if (x.first == k) return &x.second; return nullptr; }
} // namespace

namespace
{
// N20 R8-04/R9-06/R9-07: what the database itself would enforce on a restore, checked while streaming (validate-only):
// each row is inserted into the empty in-memory schema and removed again (NOT NULL, CHECK, types), a NULL INTEGER
// PRIMARY KEY is refused, and foreign keys are checked against the parent values seen. DUPLICATE keys are not checked
// here (memory): the restore finds them and then rolls back, removing everything it created.
struct ConstraintCheck
{
    struct Fk { int col; std::string parent, parentCol; };
    std::map<std::string, int> intPk;                                 // table -> its INTEGER PRIMARY KEY column
    // N20 R10-06: duplicate PRIMARY KEY / UNIQUE values, memory-bounded: 8-byte key hashes up to kMaxKeyHashes in total
    // (beyond that duplicates are left to the restore and the verdict says so); a hash collision is confirmed exactly by
    // a second pass over the affected tables, so it can never refuse a valid backup.
    static constexpr std::size_t kMaxKeyHashes = 2'000'000;   // keys AND parent values together: <= 16 MB (R10-04)
    struct KeySet { std::vector<int> cols; std::vector<std::uint64_t> hashes; };
    std::map<std::string, std::vector<KeySet>> keys;
    std::size_t keyHashes = 0; bool dupUnchecked = false;
    static std::string keyText (const KeySet& k, const mj::Value& rr, bool& anyNull)
    {
        std::string key; anyNull = false;
        for (int c : k.cols) { if (c < 0) continue; if (rr.a[(size_t) c].type == mj::Type::Null) anyNull = true; key += mj::write (rr.a[(size_t) c]); key += '\x1f'; }
        return key;
    }
    std::map<std::string, std::vector<std::pair<size_t, std::uint64_t>>> suspects;   // table -> (key set, hash) seen twice
    // beyond the cap nothing more is collected: duplicates AND references are left to the restore (the verdict says so)
    void dropHashes()
    {
        dupUnchecked = true;
        for (auto& [tt, l] : keys) for (auto& kk : l) std::vector<std::uint64_t>().swap (kk.hashes);
        for (auto& [pc, v] : parentHas) std::vector<std::uint64_t>().swap (v);
        for (auto& [pc, v] : parentNeeds) std::vector<std::uint64_t>().swap (v);
    }
    std::string nullIntPk;
    std::map<std::string, std::vector<Fk>> fks;                       // child table -> its foreign keys
    // N20 R10-04: the parent values are kept as 64-bit hashes (8 bytes each; a std::set of strings was ~80 bytes per row)
    std::map<std::string, std::vector<std::uint64_t>> parentHas;      // "table.col" -> hashes of the values seen
    // N20 R11-06: the referenced values are hashes too, and count against the same cap
    std::map<std::string, std::vector<std::uint64_t>> parentNeeds;     // "table.col" -> hashes of the values referenced
    static std::uint64_t h64 (const std::string& x) { std::uint64_t a = 1469598103934665603ULL; for (unsigned char c : x) a = (a ^ c) * 1099511628211ULL; return a ^ (a >> 31); }
    std::map<std::string, std::vector<std::string>> parentCols;       // parent table -> referenced columns
    void prepare (Db& db, const std::string& t, const std::vector<std::string>& cols)
    {
        auto idx = [&] (const std::string& n) { for (size_t i = 0; i < cols.size(); ++i) if (cols[i] == n) return (int) i; return -1; };
        std::vector<Row> ti; db.query ("SELECT name, pk, upper(type) FROM pragma_table_info(?) ORDER BY pk", { t }, ti);
        std::vector<int> pk; for (auto& r : ti) if (std::get<std::int64_t> (r[1]) > 0) pk.push_back (idx (std::get<std::string> (r[0])));
        if (pk.size() == 1) for (auto& r : ti) if (std::get<std::int64_t> (r[1]) == 1 && std::get<std::string> (r[2]) == "INTEGER") intPk[t] = pk[0];
        if (! pk.empty()) keys[t].push_back ({ pk, {} });
        std::vector<Row> il; db.query ("SELECT name FROM pragma_index_list(?) WHERE \"unique\" = 1 AND origin = 'u' AND partial = 0", { t }, il);
        for (auto& r : il)
        {
            std::vector<Row> ii; db.query ("SELECT name FROM pragma_index_info(?) ORDER BY seqno", { std::get<std::string> (r[0]) }, ii);
            KeySet k; bool plain = true;
            for (auto& c : ii) { if (! std::holds_alternative<std::string> (c[0])) { plain = false; break; } k.cols.push_back (idx (std::get<std::string> (c[0]))); }
            if (plain) keys[t].push_back (std::move (k));
        }

        std::vector<Row> fl; db.query ("SELECT \"from\", \"table\", \"to\" FROM pragma_foreign_key_list(?)", { t }, fl);
        for (auto& r : fl)
        {
            Fk f { idx (std::get<std::string> (r[0])), std::get<std::string> (r[1]), std::get<std::string> (r[2]) };
            fks[t].push_back (f);
        }
    }
    void noteParents (Db& db)
    {   // every table referenced by some foreign key records the values of the referenced column
        for (auto& [t, list] : fks) for (auto& f : list) parentCols[f.parent].push_back (f.parentCol);
        (void) db;
    }
    void row (const std::string& t, const std::vector<std::string>& cols, const mj::Value& rr)
    {
        if (! dupUnchecked)
            for (auto& k : keys[t])
            {
                bool anyNull = false; const auto kt = keyText (k, rr, anyNull);
                if (anyNull) continue;                                       // NULLs never collide in UNIQUE
                k.hashes.push_back (h64 (kt));
                if (++keyHashes > kMaxKeyHashes) { dropHashes(); break; }
            }
        // N20 R9-07: an INTEGER PRIMARY KEY that is NULL would get an automatic id in the probe - refused explicitly
        if (auto ip = intPk.find (t); ip != intPk.end() && ip->second >= 0 && rr.a[(size_t) ip->second].type == mj::Type::Null) nullIntPk = t;
        if (auto it = parentCols.find (t); it != parentCols.end())
            for (auto& pc : it->second)
                for (size_t i = 0; i < cols.size(); ++i)
                    if (cols[i] == pc && ! dupUnchecked)
                    {
                        parentHas[t + "." + pc].push_back (h64 (mj::write (rr.a[i])));
                        if (++keyHashes > kMaxKeyHashes) dropHashes();
                    }
        if (auto it = fks.find (t); it != fks.end() && ! dupUnchecked)
            for (auto& f : it->second)
                if (f.col >= 0 && rr.a[(size_t) f.col].type != mj::Type::Null && ! dupUnchecked)
                {
                    parentNeeds[f.parent + "." + f.parentCol].push_back (h64 (mj::write (rr.a[(size_t) f.col])));
                    if (++keyHashes > kMaxKeyHashes) dropHashes();
                }
    }
    std::string finish()
    {
        if (! nullIntPk.empty()) return "null_primary_key: " + nullIntPk;
        if (! dupUnchecked)
            for (auto& [t, list] : keys)
                for (size_t ki = 0; ki < list.size(); ++ki)
                {
                    auto& h = list[ki].hashes; std::sort (h.begin(), h.end());
                    for (size_t i = 1; i < h.size(); ++i) if (h[i] == h[i - 1] && (suspects[t].empty() || suspects[t].back() != std::make_pair (ki, h[i]))) suspects[t].push_back ({ ki, h[i] });
                    std::vector<std::uint64_t>().swap (h);
                }
        for (auto& [pc, need] : parentNeeds)
        {   // (a hash collision could only let a missing parent pass here; the restore's own foreign-key check then refuses)
            auto& has = parentHas[pc];
            std::sort (has.begin(), has.end());
            for (auto v : need) if (! std::binary_search (has.begin(), has.end(), v)) return "foreign_key_violation: " + pc;
        }
        return {};
    }
};
} // namespace

DbResult UserData::backupTable (const std::string& json, const std::string& table, std::vector<std::string>& columns, std::vector<mj::Value>& rows)
{
    columns.clear(); rows.clear();
    JScan top (json); Spans keys;
    if (! top.members (keys)) return { false, 0, "backup_parse_error: " + top.err };
    const auto* ts = spanOf (keys, "tables"); if (! ts) return { false, 0, "not_a_backup" };
    JScan tj (json, ts->first); Spans tables; if (! tj.members (tables)) return { false, 0, "backup_parse_error: " + tj.err };
    const auto* t = spanOf (tables, table); if (! t) return { false, 0, "no_such_table: " + table };
    JScan pj (json, t->first); Spans parts; if (! pj.members (parts)) return { false, 0, "backup_parse_error: " + pj.err };
    const auto* c = spanOf (parts, "columns"); const auto* r = spanOf (parts, "rows");
    mj::Value jc; std::string e;
    if (! c || ! r || ! mj::parse (json.substr (c->first, c->second - c->first), jc, e) || jc.type != mj::Type::Array) return { false, 0, "bad_table: " + table };
    for (auto& x : jc.a) columns.push_back (x.s);
    std::string bad; JScan rs (json);
    if (! rs.elements (r->first, r->second, [&] (size_t b, size_t en) { mj::Value v; std::string pe; if (! mj::parse (json.substr (b, en - b), v, pe)) { bad = pe; return false; } rows.push_back (std::move (v)); return true; }))
        return { false, 0, "backup_parse_error: " + (bad.empty() ? rs.err : bad) };
    return {};
}

DbResult UserData::importJson (const std::string& json, const RestoreLimits& lim, bool validateOnly)
{
    if (json.size() > lim.maxBytes) return { false, 0, "backup_too_large" };
    JScan top (json);
    Spans keys;
    if (! top.members (keys)) return { false, 0, "backup_parse_error: " + top.err };
    top.ws(); if (top.i != json.size()) return { false, 0, "backup_parse_error: trailing text" };
    for (auto& kv : keys)
        if (kv.first != "format" && kv.first != "store" && kv.first != "schema_version" && kv.first != "tables" && kv.first != "manifest")
            return { false, 0, "unknown_key: " + kv.first };
    auto small = [&] (const char* k, mj::Value& v) -> bool
    {
        const auto* sp = spanOf (keys, k); std::string e;
        return sp && mj::parse (json.substr (sp->first, sp->second - sp->first), v, e);
    };
    mj::Value format, store, ver, manifest;
    if (! small ("format", format) || format.s != "sld-userdata-backup") return { false, 0, "not_a_backup" };
    if (! small ("store", store) || store.s != "userdata") return { false, 0, "wrong_store" };
    // L0c (B1-06): any version from kOldestRestorableVersion to the current one, each with its own exact table manifest
    if (! small ("schema_version", ver) || ver.type != mj::Type::Int || ver.i > version_ || ver.i < std::min (version_, kOldestRestorableVersion))
        return { false, 0, "schema_version_mismatch" };
    const int bver = (int) ver.i;
    auto colsAt = [&] (const std::string& t) { std::vector<ColInfo> c; for (auto& x : tableColumns (db_, t)) if (columnInVersion (t, x.name, bver)) c.push_back (x); return c; };
    if (! small ("manifest", manifest)) manifest = mj::Value();
    const auto* tablesSpan = spanOf (keys, "tables");
    Spans tables;
    if (tablesSpan) { JScan ts (json, tablesSpan->first); if (! ts.members (tables)) return { false, 0, "backup_parse_error: " + ts.err }; }
    const auto names = userDataTablesAt (bver);
    if (! tablesSpan || manifest.type != mj::Type::Object || tables.size() != names.size() || manifest.o.size() != names.size())
        return { false, 0, "table_set_mismatch" };
    std::uint64_t totalRows = 0;
    std::vector<std::vector<ColInfo>> schema;
    std::vector<std::pair<size_t, size_t>> rowSpans;
    // N20 R8-04: in validate-only mode the database's own rules are checked too (see ConstraintCheck)
    ConstraintCheck cc;
    std::unique_ptr<Db::Tx> probeTx;
    if (validateOnly)
    {
        for (const auto& t : names) { std::vector<std::string> cn; for (auto& c : colsAt (t)) cn.push_back (c.name); cc.prepare (db_, t, cn); }
        cc.noteParents (db_);
        if (auto r = db_.exec ("PRAGMA foreign_keys=OFF"); ! r.ok) return r;          // checked by ConstraintCheck instead
        probeTx = std::make_unique<Db::Tx> (db_);
        if (! probeTx->active()) return { false, 0, "probe_begin_failed" };
        if (auto r = db_.exec ("DELETE FROM meta; INSERT INTO settings (key, value) VALUES ('system_write', '1')"); ! r.ok) return r;
    }
    for (const auto& t : names)
    {
        const auto* tsp = spanOf (tables, t);
        if (! tsp) return { false, 0, "table_set_mismatch" };
        JScan tj (json, tsp->first); Spans parts;
        if (! tj.members (parts) || parts.size() != 2) return { false, 0, "bad_table: " + t };
        const auto* csp = spanOf (parts, "columns"); const auto* rsp = spanOf (parts, "rows");
        mj::Value jc; std::string e;
        if (! csp || ! rsp || ! mj::parse (json.substr (csp->first, csp->second - csp->first), jc, e) || jc.type != mj::Type::Array) return { false, 0, "bad_table: " + t };
        auto cols = colsAt (t);
        if (cols.empty() || jc.a.size() != cols.size()) return { false, 0, "column_mismatch: " + t };
        for (size_t i = 0; i < cols.size(); ++i)
            if (jc.a[i].type != mj::Type::String || jc.a[i].s != cols[i].name) return { false, 0, "column_mismatch: " + t };
        std::vector<std::string> cn; for (auto& c : cols) cn.push_back (c.name);
        TableHasher th; th.begin (cn);                                     // N20 R5-03: hashed row by row, no copies
        std::uint64_t n = 0; std::string bad;
        JScan rs (json);
        const bool ok = rs.elements (rsp->first, rsp->second, [&] (size_t b, size_t en) -> bool
        {
            mj::Value rr; std::string pe;
            if (! mj::parse (json.substr (b, en - b), rr, pe)) { bad = "backup_parse_error: " + pe; return false; }
            if (rr.type != mj::Type::Array || rr.a.size() != cols.size()) { bad = "row_shape: " + t; return false; }
            Row row;
            for (size_t i = 0; i < cols.size(); ++i)
            {
                if (! typeOk (cols[i].type, rr.a[i])) { bad = "value_type: " + t + "." + cols[i].name; return false; }
                if (rr.a[i].type == mj::Type::String && rr.a[i].s.size() > lim.maxValueBytes) { bad = "value_too_large: " + t; return false; }
                row.push_back (fromJson (rr.a[i]));
            }
            th.row (row);
            if (validateOnly)
            {   // the row as the database would take it, then removed again (constant memory)
                std::string colList, qs;
                for (size_t i = 0; i < cols.size(); ++i) { colList += (i ? "," : "") + std::string ("\"") + cols[i].name + "\""; qs += i ? ",?" : "?"; }
                if (auto r = db_.run ("INSERT INTO " + t + " (" + colList + ") VALUES (" + qs + ")", row); ! r.ok) { bad = "constraint: " + t + ": " + r.message; return false; }
                if (auto r = db_.run ("DELETE FROM " + t + " WHERE rowid = last_insert_rowid()", {}); ! r.ok) { bad = "constraint: " + t + ": " + r.message; return false; }
                cc.row (t, cn, rr);
            }
            ++n; ++totalRows;
            if (n > lim.maxRowsPerTable || totalRows > lim.maxRowsTotal) { bad = "too_many_rows: " + t; return false; }
            return true;
        });
        if (! ok) return { false, 0, bad.empty() ? "backup_parse_error: " + rs.err : bad };
        if (manifest.get (t).type != mj::Type::String || th.finish() != manifest.get (t).s) return { false, 0, "manifest_mismatch: " + t };
        schema.push_back (std::move (cols));
        rowSpans.push_back (*rsp);
    }
    if (validateOnly)
    {   // nothing is kept: the probe transaction is rolled back when probeTx goes out of scope
        if (auto e = cc.finish(); ! e.empty()) return { false, 0, e };
        // N20 R10-06: confirm suspected duplicates exactly (second pass over only the affected tables)
        for (auto& [t, sus] : cc.suspects)
        {
            size_t ti = 0; while (ti < names.size() && names[ti] != t) ++ti;
            if (ti == names.size()) continue;
            std::map<size_t, std::set<std::uint64_t>> want; for (auto& [ki, h] : sus) want[ki].insert (h);
            std::map<size_t, std::set<std::string>> seenKeys;
            std::string dup; JScan rs (json);
            rs.elements (rowSpans[ti].first, rowSpans[ti].second, [&] (size_t b, size_t en) -> bool
            {
                mj::Value rr; std::string pe; if (! mj::parse (json.substr (b, en - b), rr, pe)) return false;
                for (auto& [ki, hs] : want)
                {
                    bool anyNull = false; const auto kt = ConstraintCheck::keyText (cc.keys[t][ki], rr, anyNull);
                    if (anyNull || ! hs.count (ConstraintCheck::h64 (kt))) continue;
                    if (! seenKeys[ki].insert (kt).second) { dup = t; return false; }
                }
                return true;
            });
            if (! dup.empty()) return { false, 0, "duplicate_key: " + dup };
        }
        if (cc.dupUnchecked) return { true, 0, "duplicate_keys_unchecked" };   // and references
        return {};
    }
    // N20 R19 (budget): the RESTORE is one large transaction into a NEW data folder (not yet anyone's library; an
    // interrupted restore is undone and can be run again) - its pages may spill to the WAL as SQLite normally does, so
    // memory stays bounded (with cache_spill=OFF a 423 MiB restore peaked at 2 GB). Back to OFF after it.
    (void) db_.exec ("PRAGMA cache_spill=ON");
    struct SpillOff { Db& d; ~SpillOff() { (void) d.exec ("PRAGMA cache_spill=OFF"); } } spillOff { db_ };
    Db::Tx tx (db_);
    if (! tx.active()) return { false, tx.beginResult().code, "restore_begin_failed: " + tx.beginResult().message };
    if (auto r = db_.exec ("PRAGMA defer_foreign_keys=ON"); ! r.ok) return r;
    // N20 R5-02: restoring rows is not an owner edit - the location tables (restored before `settings`) are written with
    // the transaction-local 'system_write' flag, which is removed just before `settings` itself is restored
    if (auto r = db_.exec ("INSERT INTO settings (key, value) VALUES ('system_write', '1')"); ! r.ok) return r;
    for (const auto& t : userDataTables())                     // L0c: a table newer than the backup stays empty
        if (std::find (names.begin(), names.end(), t) == names.end())
            if (auto n = db_.scalarInt ("SELECT count(*) FROM " + t); ! n || *n != 0) return { false, 0, "restore_target_not_empty: " + t };
    for (size_t ti = 0; ti < names.size(); ++ti)
    {
        const auto& t = names[ti];
        if (t == "settings") if (auto r = db_.exec ("DELETE FROM settings WHERE key = 'system_write'"); ! r.ok) return r;
        const auto n = db_.scalarInt ("SELECT count(*) FROM " + t + (t == "meta" ? " WHERE key NOT IN ('store','created_by')" : ""));
        if (! n) return { false, 0, "restore_count_failed: " + t };
        if (*n != 0) return { false, 0, "restore_target_not_empty: " + t };
        if (t == "meta") { if (auto r = db_.exec ("DELETE FROM meta"); ! r.ok) return r; }
        std::string colList, qs;
        for (size_t i = 0; i < schema[ti].size(); ++i) { colList += (i ? "," : "") + std::string ("\"") + schema[ti][i].name + "\""; qs += i ? ",?" : "?"; }
        {   // N20 R6-05: the rows are parsed again one at a time (already validated above)
            DbResult failed; JScan rs (json);
            const bool ok = rs.elements (rowSpans[ti].first, rowSpans[ti].second, [&] (size_t b, size_t en) -> bool
            {
                mj::Value rr; std::string pe;
                if (! mj::parse (json.substr (b, en - b), rr, pe)) { failed = { false, 0, "backup_parse_error: " + pe }; return false; }
                Row row; for (auto& v : rr.a) row.push_back (fromJson (v));
                if (auto r = db_.run ("INSERT INTO " + t + " (" + colList + ") VALUES (" + qs + ")", row); ! r.ok) { failed = r; return false; }   // Tx rolls back
                return true;
            });
            if (! ok) return failed.ok ? DbResult { false, 0, "backup_parse_error: " + rs.err } : failed;
        }
    }
    // the restored content must hash to the manifest before anything is committed
    for (const auto& t : names)
    {
        TableHasher th;                                                    // N20 R5-03: streamed in rowid pages
        std::vector<std::string> only; for (auto& c : colsAt (t)) only.push_back (c.name);
        if (auto r = streamTable (db_, t, th, &only); ! r.ok) return r;
        if (th.finish() != manifest.get (t).s) return { false, 0, "restored_content_mismatch: " + t };
    }
    if (auto fk = db_.scalarInt ("SELECT count(*) FROM pragma_foreign_key_check"); ! fk || *fk != 0) return { false, 0, "foreign_key_violation" };
    // N20 R5-02: a restore replaces all user data - the owner-edit times of the previous content no longer apply
    if (auto r = db_.exec ("DELETE FROM location_edits"); ! r.ok) return r;
    // B3-13: 'system_write' is internal and transaction-local; a backup that carries it must not silence the edit log
    if (auto r = db_.exec ("DELETE FROM settings WHERE key = 'system_write'"); ! r.ok) return r;
    if (auto c = tx.commit(); ! c.ok) return c;
    return db_.verifyFiles();
}

namespace
{
// L0c C9 (B1-26): the backup text is streamed into SafeWriter (no second copy of a document of up to 448 MiB)
fs::Producer stringProducer (const std::string& text)
{
    auto pos = std::make_shared<size_t> (0);
    return [&text, pos] (std::uint8_t* buf, size_t cap) -> long long
    {
        const size_t n = std::min (cap, text.size() - *pos);
        std::memcpy (buf, text.data() + *pos, n); *pos += n; return (long long) n;
    };
}
} // namespace

DbResult UserData::writeBackup (const fs::SafeWriter& w, const std::string& dataRootId, const std::string& stamp, std::string& outRel)
{
    std::string json;
    if (auto r = exportJson (json); ! r.ok) return r;
    outRel = "backups/userdata-" + stamp + ".json";
    auto wr = w.createNewStream (dataRootId, outRel, stringProducer (json));
    if (! wr.status.ok) return { false, 0, "backup_write_failed: " + wr.status.error + " " + wr.status.detail };
    return {};
}

DbResult UserData::writeValidatedSlot (const fs::SafeWriter& w, const std::string& dataRootId, const std::string& rel, const std::string& json)
{
    // L0c C9: an automatic backup replaces its slot only with content already validated (the caller validated `json`)
    auto wr = w.replaceOwnStream (dataRootId, rel, stringProducer (json));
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
