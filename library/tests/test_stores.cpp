// Stores: T-UD-1 (index rebuild keeps all user data), T-L10 (amended: JSON backup/restore of ALL user data with
// manifest), migrations (transactional, gap refused), disk-full rollback, DB placement safety (data root only, no links).
#include "T.h"
#include "store/Stores.h"
#include "util/MiniJson.h"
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
    CHECK (d.run ("INSERT INTO roots VALUES (?,?,?,?,?,?)", { std::string ("src"), std::string ("D:/Samples"), std::string ("source"), std::monostate {}, std::monostate {}, std::int64_t (107) }).ok);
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
    Env e ("st-migrate");
    std::vector<Migration> extra { { 2, "ALTER TABLE item_user ADD COLUMN colour TEXT; UPDATE item_user SET colour = 'red';" },
                                   { 3, "CREATE TABLE ok_part (x INTEGER); THIS IS NOT SQL;" } };
    {
        UserData u; CHECK (u.open (e.reg, "data").ok); populate (u);
    }
    UserData u; const auto r = u.open (e.reg, "data", "userdata.sqlite", &extra);
    CHECK (! r.ok);
    CHECK_EQ (u.version(), 2);                                                                   // v2 applied, v3 rolled back
    CHECK_EQ (schemaVersion (u.db()), 2);
    CHECK_EQ (u.db().scalarInt ("SELECT count(*) FROM sqlite_master WHERE name='ok_part'").value_or (-1), (std::int64_t) 0);
    CHECK_EQ (u.db().scalarInt ("SELECT count(*) FROM item_user WHERE colour='red'").value_or (-1), (std::int64_t) 2);
    std::vector<Migration> gap { { 5, "SELECT 1" } };
    int v = 0; CHECK (! migrate (u.db(), gap, v).ok); CHECK_EQ (v, 2);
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
