// Stores: T-UD-1 (index rebuild keeps all user data), T-L10 (amended: JSON backup/restore of ALL user data with
// manifest), migrations (transactional, gap refused), disk-full rollback, DB placement safety (data root only, no links).
#include "T.h"
#include "store/Stores.h"
#include "util/MiniJson.h"
#include "sd/Sha256.h"
#include "sqlite3.h"
#include <filesystem>
#include <fstream>

namespace fsys = std::filesystem;
using namespace sld;
using namespace sld::store;

namespace
{
struct Env
{
    fsys::path base, src, data, assets;
    fs::RootRegistry reg;
    explicit Env (const std::string& tag)
    {
        base = sldt::tempDir (tag); src = base / "Samples"; data = base / "AppData"; assets = base / "Assets";
        fsys::create_directories (src / "Kicks"); std::ofstream (src / "Kicks" / "k.wav") << "RIFF";
        fsys::create_directories (data); fsys::create_directories (assets);
        CHECK (reg.add ("src", src.string(), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", data.string(), fs::RootKind::Data).ok);
        CHECK (reg.add ("assets", assets.string(), fs::RootKind::Assets).ok);
    }
};

void populate (UserData& u)
{
    auto& d = u.db();
    CHECK (d.run ("INSERT INTO item_user (pcm_id, favourite, rating, liked, protected, soft_archived, ok_marks, updated_at) VALUES (?,?,?,?,?,?,?,?)",
                  { std::string ("pcmA"), std::int64_t (1), std::int64_t (5), std::int64_t (1), std::int64_t (0), std::int64_t (0), std::monostate {}, std::int64_t (100) }).ok);
    CHECK (d.run ("INSERT INTO item_user (pcm_id, favourite, rating, liked, protected, soft_archived, ok_marks, updated_at) VALUES (?,?,?,?,?,?,?,?)",
                  { std::string ("pcmB"), std::int64_t (0), std::monostate {}, std::int64_t (-1), std::int64_t (1), std::int64_t (1), std::string ("{\"clip\":\"ok\"}"), std::int64_t (101) }).ok);
    CHECK (d.run ("INSERT INTO location_user VALUES (?,?,?,?)", { std::string ("src:Kicks/k.wav"), std::int64_t (1), std::int64_t (0), std::int64_t (102) }).ok);
    CHECK (d.run ("INSERT INTO collections (name, smart_rule, created_at) VALUES (?,?,?)", { std::string ("Snares – bright ☆"), std::monostate {}, std::int64_t (103) }).ok);
    const auto cid = d.lastInsertId();
    CHECK (d.run ("INSERT INTO collection_items VALUES (?,?,?,?)", { cid, std::string ("pcm"), std::string ("pcmA"), std::int64_t (104) }).ok);
    CHECK (d.run ("INSERT INTO collection_items VALUES (?,?,?,?)", { cid, std::string ("location"), std::string ("src:Kicks/k.wav"), std::int64_t (105) }).ok);
    CHECK (d.run ("INSERT INTO tags (name) VALUES (?)", { std::string ("tight") }).ok);
    CHECK (d.run ("INSERT INTO item_tags VALUES (?,?,?)", { d.lastInsertId(), std::string ("pcm"), std::string ("pcmB") }).ok);
    CHECK (d.run ("INSERT INTO saved_searches (name, query, created_at) VALUES (?,?,?)", { std::string ("dark kicks"), std::string ("{\"class\":\"kick\",\"bright\":-0.5}"), std::int64_t (106) }).ok);
    CHECK (d.run ("INSERT INTO roots (id, path, kind, volume_guid, marker_hash, added_at) VALUES (?,?,?,?,?,?)", { std::string ("src"), std::string ("D:/Samples"), std::string ("source"), std::monostate {}, std::monostate {}, std::int64_t (107) }).ok);
    CHECK (d.run ("INSERT INTO settings VALUES (?,?)", { std::string ("audition.gain_db"), std::string ("-3.5") }).ok);
    CHECK (d.run ("INSERT INTO history (at, kind, payload) VALUES (?,?,?)", { std::int64_t (108), std::string ("audition"), std::string ("pcmA") }).ok);
}
} // namespace

TEST (Stores, IndexRebuildKeepsAllUserData)   // T-UD-1
{
    Env e ("st-rebuild");
    UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    const auto before = u.contentDigest();
    {
        Index idx; CHECK (idx.open (e.reg, "data").ok);
        CHECK (idx.db().run ("INSERT INTO files (root_id, rel_path, pcm_id, generation) VALUES ('src','Kicks/k.wav','pcmA',1)", {}).ok);
    }
    // delete the whole cache (db + wal + shm) and rebuild by "rescanning"
    for (const char* s : { "index.sqlite", "index.sqlite-wal", "index.sqlite-shm" }) fsys::remove (e.data / s);
    Index idx; CHECK (idx.open (e.reg, "data").ok);
    CHECK_EQ (idx.db().scalarInt ("SELECT count(*) FROM files").value_or (-1), (std::int64_t) 0);
    CHECK (idx.db().run ("INSERT INTO files (root_id, rel_path, pcm_id, generation) VALUES ('src','Kicks/k.wav','pcmA',1)", {}).ok);
    CHECK_EQ (u.contentDigest(), before);
    // user data re-attaches by identity after the rebuild
    CHECK (idx.db().exec ("ATTACH DATABASE '" + (e.data / "userdata.sqlite").string() + "' AS u").ok);
    CHECK_EQ (idx.db().scalarInt ("SELECT u.item_user.rating FROM files JOIN u.item_user ON files.pcm_id = u.item_user.pcm_id").value_or (-1), (std::int64_t) 5);
}

TEST (Stores, BackupRestoreRoundTripAllTables)   // T-L10 (amended)
{
    Env e ("st-backup");
    UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    fs::SafeWriter w (e.reg);
    std::string rel; CHECK (u.writeBackup (w, "data", "20261201T190000Z", rel).ok);
    std::ifstream f (e.data / fsys::path (std::u8string (rel.begin(), rel.end())), std::ios::binary); const std::string json { std::istreambuf_iterator<char> (f), {} };
    CHECK (! json.empty());
    // every user-data table is present in the backup
    mj::Value root; std::string err; CHECK (mj::parse (json, root, err));
    for (const auto& t : userDataTables()) CHECK (root.get ("tables").get (t).type == mj::Type::Object);
    UserData fresh; CHECK (fresh.open (e.reg, "data", "restored.sqlite").ok);
    const auto r = fresh.importJson (json);
    CHECK_EQ (r.message, std::string());
    CHECK_EQ (fresh.contentDigest(), u.contentDigest());
    // a backup never overwrites an older one
    CHECK (! u.writeBackup (w, "data", "20261201T190000Z", rel).ok);
    // restoring twice into the same (now non-empty) database is refused and changes nothing
    const auto d0 = fresh.contentDigest();
    CHECK (! fresh.importJson (json).ok);
    CHECK_EQ (fresh.contentDigest(), d0);
}

TEST (Stores, RestoreRejectsTamperedBackup)
{
    Env e ("st-tamper");
    UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    std::string json; CHECK (u.exportJson (json).ok);
    const auto pos = json.find ("pcmA"); CHECK (pos != std::string::npos);
    std::string bad = json; bad.replace (pos, 4, "pcmZ");
    UserData fresh; CHECK (fresh.open (e.reg, "data", "t.sqlite").ok);
    const auto r = fresh.importJson (bad);
    CHECK (! r.ok); CHECK (r.message.rfind ("manifest_mismatch", 0) == 0);
    CHECK_EQ (fresh.db().scalarInt ("SELECT count(*) FROM item_user").value_or (-1), (std::int64_t) 0);
    CHECK (! fresh.importJson ("{\"format\":\"x\"}").ok);
    CHECK (! fresh.importJson ("not json").ok);
}

TEST (Stores, MigrationsAreTransactionalAndOrdered)
{
    // independent of how many built-in migrations exist: the test's own steps follow the last built-in version
    Env e ("st-migrate");
    const int B = userDataMigrations().back().toVersion;
    std::vector<Migration> extra { { B + 1, "ALTER TABLE item_user ADD COLUMN colour TEXT; UPDATE item_user SET colour = 'red';" },
                                   { B + 2, "CREATE TABLE ok_part (x INTEGER); THIS IS NOT SQL;" } };
    {
        UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    }
    UserData u; const auto r = u.open (e.reg, "data", "userdata.sqlite", &extra);
    CHECK (! r.ok);
    CHECK_EQ (u.version(), B + 1);                                                               // built-ins and B+1 applied, B+2 rolled back
    CHECK_EQ (schemaVersion (u.db()), B + 1);
    CHECK_EQ (u.db().scalarInt ("SELECT count(*) FROM sqlite_master WHERE name='ok_part'").value_or (-1), (std::int64_t) 0);
    CHECK_EQ (u.db().scalarInt ("SELECT count(*) FROM item_user WHERE colour='red'").value_or (-1), (std::int64_t) 2);
    std::vector<Migration> gap { { B + 4, "SELECT 1" } };
    int v = 0; CHECK (! migrate (u.db(), gap, v).ok); CHECK_EQ (v, B + 1);
}

TEST (Stores, DiskFullRollsBackAndKeepsData)
{
    Env e ("st-full");
    UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    const auto before = u.contentDigest();
    const auto pages = u.db().scalarInt ("PRAGMA page_count").value_or (0);
    CHECK (u.db().exec ("PRAGMA max_page_count=" + std::to_string (pages + 1)).ok);                // simulate a full disk
    bool sawFull = false;
    {
        Db::Tx tx (u.db());
        for (int i = 0; i < 5000 && ! sawFull; ++i)
        {
            auto r = u.db().run ("INSERT INTO history (at, kind, payload) VALUES (?,?,?)", { std::int64_t (i), std::string ("x"), std::string (2000, 'p') });
            if (! r.ok) sawFull = (r.code & 0xff) == 13;   // SQLITE_FULL
        }
    }   // not committed -> rolled back
    CHECK (sawFull);
    CHECK (u.db().exec ("PRAGMA max_page_count=1073741823").ok);
    CHECK_EQ (u.contentDigest(), before);
    CHECK (u.db().run ("INSERT INTO settings VALUES ('after','full')", {}).ok);                    // still usable
}

TEST (Stores, DatabasesOnlyInDataRootAndNeverThroughLinks)
{
    Env e ("st-place");
    Db d;
    CHECK_EQ (d.open (e.reg, "assets", "x.sqlite").message, std::string ("db_outside_data_root"));
    CHECK_EQ (d.open (e.reg, "src", "x.sqlite").message, std::string ("db_outside_data_root"));
    CHECK (! d.open (e.reg, "data", "../escape.sqlite").ok);
    std::error_code ec; fsys::create_symlink (e.src / "Kicks" / "k.wav", e.data / "evil.sqlite", ec);
    if (! ec) CHECK (d.open (e.reg, "data", "evil.sqlite").message.rfind ("reparse_point", 0) == 0);
    fsys::create_hard_link (e.src / "Kicks" / "k.wav", e.data / "hl.sqlite", ec);
    if (! ec) CHECK (d.open (e.reg, "data", "hl.sqlite").message.rfind ("hard_link", 0) == 0);
    // nothing was created outside the data root
    std::ifstream f (e.src / "Kicks" / "k.wav"); std::string s; f >> s; CHECK_EQ (s, std::string ("RIFF"));
    CHECK (fsys::is_empty (e.assets));
    size_t srcFiles = 0; for (auto& x : fsys::recursive_directory_iterator (e.src)) srcFiles += x.is_regular_file(); CHECK_EQ (srcFiles, (size_t) 1);
}

TEST (MiniJson, RoundTripAndLimits)
{
    mj::Value v = mj::Value::object();
    v.set ("s", mj::Value::string ("é\"\\\n☆\x01")); v.set ("i", mj::Value::integer (-9007199254740993LL)); v.set ("d", mj::Value::real (0.1)); v.set ("n", mj::Value::null());
    const auto txt = mj::write (v);
    mj::Value back; std::string err; CHECK (mj::parse (txt, back, err));
    CHECK_EQ (mj::write (back), txt);
    std::string deep (200, '['); deep += std::string (200, ']');
    CHECK (! mj::parse (deep, back, err));
    CHECK (! mj::parse ("{\"a\":1,}", back, err));
    CHECK (! mj::parse ("\"\\ud800\"", back, err));
}

TEST (Stores, ExactDuplicateGroupsNotPairs)
{
    Env e ("st-dups");
    Index idx; CHECK (idx.open (e.reg, "data").ok);
    auto add = [&] (const std::string& rel, const char* ch, const char* pcm)
    { CHECK (idx.db().run ("INSERT INTO files (root_id, rel_path, content_hash, pcm_id, generation) VALUES ('src',?,?,?,1)", { rel, std::string (ch), std::string (pcm) }).ok); };
    // 200 byte-identical copies form ONE group of 200 (not 19,900 pairs); a FLAC/WAV pair shares audio, not bytes
    for (int i = 0; i < 200; ++i) add ("copies/c" + std::to_string (i) + ".wav", "hashA", "pcmA");
    add ("x.wav", "hashX", "pcmX"); add ("x.flac", "hashXF", "pcmX"); add ("solo.wav", "hashS", "pcmS");
    const auto bytes = idx.exactGroups (false);
    CHECK_EQ (bytes.size(), (size_t) 1); CHECK_EQ (bytes.empty() ? 0 : bytes[0].members.size(), (size_t) 200);
    const auto audio = idx.exactGroups (true);
    CHECK_EQ (audio.size(), (size_t) 2);
    CHECK_EQ (audio.size() > 1 ? audio[1].members.size() : 0, (size_t) 2);
    // a missing file leaves its group
    CHECK (idx.db().run ("UPDATE files SET state='missing' WHERE rel_path='x.flac'", {}).ok);
    CHECK_EQ (idx.exactGroups (true).size(), (size_t) 1);
}

// ---------------------------------------------------------------------------------------------------- N09 regressions
TEST (Stores, N09_004_InnerTxNeverCommitsAnOuterTransaction)   // R-004
{
    Env e ("st-tx");
    Db d; CHECK (d.open (e.reg, "data", "tx.sqlite").ok);
    CHECK (d.exec ("CREATE TABLE t (x INTEGER)").ok);
    CHECK (d.exec ("BEGIN IMMEDIATE").ok);
    CHECK (d.exec ("INSERT INTO t VALUES (1)").ok);
    {
        Db::Tx inner (d);
        CHECK (! inner.active());
        CHECK_EQ (inner.beginResult().message, std::string ("transaction_already_open"));
        CHECK (d.exec ("INSERT INTO t VALUES (2)").ok);
        CHECK (! inner.commit().ok);                                   // cannot commit what it does not own
        CHECK (d.inTransaction());                                     // outer still open
    }
    CHECK (d.inTransaction());                                         // inner destructor did not roll back either
    CHECK (d.exec ("ROLLBACK").ok);                                    // the OUTER owner decides
    CHECK_EQ (d.scalarInt ("SELECT count(*) FROM t").value_or (-1), (std::int64_t) 0);
    // BEGIN that fails because another connection holds the write lock
    Db other; CHECK (other.open (e.reg, "data", "tx.sqlite").ok);
    sqlite3_busy_timeout (other.raw(), 0);
    CHECK (d.exec ("BEGIN IMMEDIATE").ok);
    {
        Db::Tx busy (other);
        CHECK (! busy.active());
        CHECK (! busy.commit().ok);
    }
    CHECK (d.exec ("INSERT INTO t VALUES (3)").ok);
    CHECK (d.exec ("COMMIT").ok);
    CHECK_EQ (other.scalarInt ("SELECT count(*) FROM t").value_or (-1), (std::int64_t) 1);
    // an owned transaction rolls back on scope exit and commits only its own work
    { Db::Tx tx (d); CHECK (tx.active()); CHECK (d.exec ("INSERT INTO t VALUES (4)").ok); }
    CHECK_EQ (d.scalarInt ("SELECT count(*) FROM t").value_or (-1), (std::int64_t) 1);
    { Db::Tx tx (d); CHECK (d.exec ("INSERT INTO t VALUES (5)").ok); CHECK (tx.commit().ok); CHECK (! tx.commit().ok); }
    CHECK_EQ (d.scalarInt ("SELECT count(*) FROM t").value_or (-1), (std::int64_t) 2);
}

TEST (Stores, N09_004_FailedCommitLeavesNothingOpen)
{
    Env e ("st-txfull");
    Db d; CHECK (d.open (e.reg, "data", "f.sqlite").ok);
    CHECK (d.exec ("CREATE TABLE t (x TEXT)").ok);
    const auto pages = d.scalarInt ("PRAGMA page_count").value_or (0);
    CHECK (d.exec ("PRAGMA max_page_count=" + std::to_string (pages + 2)).ok);
    {
        Db::Tx tx (d); CHECK (tx.active());
        bool full = false;
        for (int i = 0; i < 2000 && ! full; ++i) full = ! d.run ("INSERT INTO t VALUES (?)", { std::string (4000, 'x') }).ok;
        CHECK (full);
    }
    CHECK (! d.inTransaction());
    CHECK (d.exec ("PRAGMA max_page_count=1073741823").ok);
    CHECK_EQ (d.scalarInt ("SELECT count(*) FROM t").value_or (-1), (std::int64_t) 0);
}

TEST (Stores, N09_009_RestoreTrustsNothingFromTheBackup)
{
    Env e ("st-restore");
    UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    std::string json; CHECK (u.exportJson (json).ok);
    mj::Value root; std::string err; CHECK (mj::parse (json, root, err));
    // recompute the manifest after a tamper, so the checksum is self-consistent and only the structural checks can catch it
    auto reseal = [] (mj::Value r)
    {
        auto& tables = const_cast<mj::Value&> (r.get ("tables"));
        mj::Value man = mj::Value::object();
        for (auto& kv : tables.o)
        {
            mj::Value t = mj::Value::object(); t.set ("columns", kv.second.get ("columns")); t.set ("rows", kv.second.get ("rows"));
            const auto s = mj::write (t); sd::Sha256 h; h.update (s.data(), s.size()); man.set (kv.first, mj::Value::string (h.finishHex()));
        }
        r.set ("manifest", man);
        return mj::write (r);
    };
    auto fresh = [&] (const std::string& name) { auto x = std::make_unique<UserData>(); CHECK (x->open (e.reg, "data", name).ok); return x; };
    auto expectFail = [&] (const std::string& doc, const std::string& prefix, const std::string& name)
    {
        auto x = fresh (name);
        const auto r = x->importJson (doc);
        CHECK (! r.ok);
        if (r.message.rfind (prefix, 0) != 0) sldt::note ("unexpected_" + name, r.message);
        CHECK (r.message.rfind (prefix, 0) == 0);
        CHECK_EQ (x->db().scalarInt ("SELECT count(*) FROM item_user").value_or (-1), (std::int64_t) 0);
    };
    {   // injected column name (SQL) with a self-consistent manifest
        mj::Value r = root; auto& t = const_cast<mj::Value&> (r.get ("tables").get ("settings"));
        const_cast<mj::Value&> (t.get ("columns")).a[1].s = "value) VALUES ('x','y'); DROP TABLE roots; --";
        expectFail (reseal (r), "column_mismatch", "c1.sqlite");
    }
    {   // a column dropped
        mj::Value r = root; auto& t = const_cast<mj::Value&> (r.get ("tables").get ("settings"));
        const_cast<mj::Value&> (t.get ("columns")).a.pop_back();
        expectFail (reseal (r), "column_mismatch", "c2.sqlite");
    }
    {   // wrong value type (text into an INTEGER column)
        mj::Value r = root; auto& t = const_cast<mj::Value&> (r.get ("tables").get ("item_user"));
        const_cast<mj::Value&> (t.get ("rows")).a[0].a[2] = mj::Value::string ("five");
        expectFail (reseal (r), "value_type", "c3.sqlite");
    }
    {   // short row
        mj::Value r = root; auto& t = const_cast<mj::Value&> (r.get ("tables").get ("item_user"));
        const_cast<mj::Value&> (t.get ("rows")).a[0].a.pop_back();
        expectFail (reseal (r), "row_shape", "c4.sqlite");
    }
    {   // unknown extra table, wrong store, future schema version, unknown top-level key
        mj::Value r = root; const_cast<mj::Value&> (r.get ("tables")).set ("evil", mj::Value::object());
        expectFail (reseal (r), "table_set_mismatch", "c5.sqlite");
        mj::Value s = root; s.set ("store", mj::Value::string ("index")); expectFail (mj::write (s), "wrong_store", "c6.sqlite");
        mj::Value v = root; v.set ("schema_version", mj::Value::integer (99)); expectFail (mj::write (v), "schema_version_mismatch", "c7.sqlite");
        mj::Value k = root; k.set ("extra", mj::Value::integer (1)); expectFail (mj::write (k), "unknown_key", "c8.sqlite");
    }
    // duplicate JSON keys are rejected by the parser
    expectFail ("{\"format\":\"sld-userdata-backup\",\"format\":\"x\"}", "backup_parse_error", "c9.sqlite");
    // size and row limits
    { auto x = fresh ("c10.sqlite"); RestoreLimits l; l.maxBytes = 100; CHECK_EQ (x->importJson (json, l).message, std::string ("backup_too_large")); }
    { auto x = fresh ("c11.sqlite"); RestoreLimits l; l.maxRowsPerTable = 1; CHECK (x->importJson (json, l).message.rfind ("too_many_rows", 0) == 0); }
    // disk full during restore: nothing restored, store usable
    {
        for (int i = 0; i < 20; ++i) CHECK (u.db().run ("INSERT INTO history (at, kind, payload) VALUES (?,?,?)", { std::int64_t (i), std::string ("big"), std::string (50000, 'h') }).ok);
        CHECK (u.exportJson (json).ok);
        auto x = fresh ("c12.sqlite");
        const auto pages = x->db().scalarInt ("PRAGMA page_count").value_or (0);
        CHECK (x->db().exec ("PRAGMA max_page_count=" + std::to_string (pages)).ok);
        CHECK (! x->importJson (json).ok);
        CHECK (! x->db().inTransaction());
        CHECK (x->db().exec ("PRAGMA max_page_count=1073741823").ok);
        CHECK_EQ (x->db().scalarInt ("SELECT count(*) FROM item_user").value_or (-1), (std::int64_t) 0);
        CHECK (x->importJson (json).ok);                                // and a later restore still works
        CHECK_EQ (x->contentDigest(), u.contentDigest());
    }
    // the untouched backup still restores exactly
    { auto x = fresh ("ok.sqlite"); CHECK (x->importJson (json).ok); CHECK_EQ (x->contentDigest(), u.contentDigest()); }
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-003
TEST (Stores, N09_003_LateSidecarAliasAndMovedDirectoryFailClosed)
{
    Env e ("st-sidecar");
    std::error_code ec;
    {
        Db d; CHECK (d.open (e.reg, "data", "u.sqlite").ok);
        CHECK (d.exec ("CREATE TABLE t (x INTEGER); INSERT INTO t VALUES (1);").ok);
        CHECK (fsys::exists (e.data / "u.sqlite-wal")); CHECK (fsys::exists (e.data / "u.sqlite-shm"));   // created by us, kept
        // a late hard-link alias at the -wal name while the store is open
        std::error_code rm; fsys::remove (e.data / "u.sqlite-wal", rm);
#if defined(_WIN32)
        CHECK ((bool) rm);                       // Windows: the open sidecar cannot be removed or replaced at all
        sldt::note ("late_alias_while_open", "refused: " + rm.message());
#else
        CHECK (! rm);
        fsys::create_hard_link (e.src / "Kicks" / "k.wav", e.data / "u.sqlite-wal", ec);
        if (! ec)
        {
            const auto v = d.verifyFiles();
            CHECK (! v.ok); sldt::note ("late_alias", v.message);
        }
#endif
    }
    // with the store closed, an alias planted at the -wal name is refused on reopen before SQLite touches anything
    if (fsys::is_regular_file (e.data / "u.sqlite-wal") && fsys::hard_link_count (e.data / "u.sqlite-wal") == 1)
    {
        fsys::remove (e.data / "u.sqlite-wal");
        fsys::create_hard_link (e.src / "Kicks" / "k.wav", e.data / "u.sqlite-wal", ec);
    }
    if (! ec)
    {
        Db d2; const auto r = d2.open (e.reg, "data", "u.sqlite");
        CHECK (! r.ok); CHECK (r.message.find ("hard_link") != std::string::npos);
        std::ifstream f (e.src / "Kicks" / "k.wav"); std::string s; f >> s; CHECK_EQ (s, std::string ("RIFF"));
    }
    // a store in a sub-directory whose directory is moved away while open
    {
        Db d; CHECK (d.open (e.reg, "data", "stores/x.sqlite").ok);
        const bool moved = ! [&] { std::error_code m; fsys::rename (e.data / "stores", e.data / "stores-moved", m); return (bool) m; }();
        sldt::note ("moved", moved ? "yes" : "no (refused)");
        if (moved) { const auto v = d.verifyFiles(); CHECK (! v.ok); sldt::note ("moved_dir", v.message); }
#if defined(_WIN32)
        CHECK (! moved);
#endif
    }
    // a store directory that is a link is refused
    fsys::create_directory_symlink (e.src, e.data / "linked", ec);
    if (! ec) { Db d; const auto r = d.open (e.reg, "data", "linked/y.sqlite"); CHECK (! r.ok); sldt::note ("linked_dir", r.message); }
    CHECK (! fsys::exists (e.src / "y.sqlite"));
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-015
TEST (Stores, N09_015_ContainerFactsByFileAndBoundedGroups)
{
    Env e ("st-groups");
    Index idx; CHECK (idx.open (e.reg, "data").ok);
    // the same audio in two containers keeps two different container-fact records
    CHECK (idx.db().run ("INSERT INTO container_facts VALUES (?,?,?,1)", { std::string ("hashWAV"), std::string ("wav"), std::string ("{\"bits\":24}") }).ok);
    CHECK (idx.db().run ("INSERT INTO container_facts VALUES (?,?,?,1)", { std::string ("hashFLAC"), std::string ("flac"), std::string ("{\"bits\":16}") }).ok);
    CHECK (idx.db().run ("INSERT INTO audio_descriptors VALUES (?,1,?)", { std::string ("pcmX"), std::string ("{}") }).ok);
    CHECK_EQ (idx.db().scalarInt ("SELECT count(*) FROM container_facts").value_or (-1), (std::int64_t) 2);
    CHECK_EQ (idx.db().scalarInt ("SELECT count(*) FROM sqlite_master WHERE name='facts'").value_or (-1), (std::int64_t) 0);
    // a large group is paginated and bounded; negative or huge pages are refused
    {
        Db::Tx tx (idx.db());
        for (int i = 0; i < 5000; ++i) idx.db().run ("INSERT INTO files (root_id, rel_path, content_hash, pcm_id, generation) VALUES ('src',?,?,?,1)", { "c/" + std::to_string (i), std::string ("H"), std::string ("P") });
        for (int g = 0; g < 30; ++g) for (int i = 0; i < 2; ++i) idx.db().run ("INSERT INTO files (root_id, rel_path, content_hash, pcm_id, generation) VALUES ('src',?,?,?,1)", { "g" + std::to_string (g) + "/" + std::to_string (i), "H" + std::to_string (g), "P" + std::to_string (g) });
        CHECK (tx.commit().ok);
    }
    std::vector<DuplicateGroup> out;
    GroupPage p; p.limit = 10; p.memberLimit = 100;
    CHECK (idx.exactGroups (false, p, out).ok);
    CHECK_EQ (out.size(), (size_t) 10);
    CHECK_EQ (out[0].total, (std::int64_t) 5000); CHECK_EQ (out[0].members.size(), (size_t) 100);
    p.offset = 25; CHECK (idx.exactGroups (false, p, out).ok); CHECK_EQ (out.size(), (size_t) 6);
    GroupPage bad; bad.limit = -1; CHECK (! idx.exactGroups (false, bad, out).ok);
    bad.limit = 10; bad.offset = -5; CHECK (! idx.exactGroups (false, bad, out).ok);
    bad.offset = 0; bad.memberLimit = 0; CHECK (! idx.exactGroups (false, bad, out).ok);
    // SQL errors propagate (table gone)
    CHECK (idx.db().exec ("DROP TABLE files").ok);
    CHECK (! idx.exactGroups (true, GroupPage {}, out).ok);
}
