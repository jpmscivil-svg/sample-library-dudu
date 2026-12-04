// L0c C9 (design D2 4.5; review B1-01/-06/-26): backups are verified when written, automatic backups roll over 10
// slots without ever losing the newest valid one, every schema version's backup restores against its OWN manifest, and
// the largest allowed kit draft backs up and restores. Synthetic data only.
#include "T.h"
#include "AppModel.h"
#include "store/Stores.h"
#include "util/MiniJson.h"
#include <filesystem>
#include <fstream>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string slurp (const fsys::path& p) { std::ifstream in (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (in)), {}); }
mj::Value& member (mj::Value& obj, const std::string& k) { for (auto& kv : obj.o) if (kv.first == k) return kv.second; static mj::Value none; return none; }
void eraseMember (mj::Value& obj, const std::string& k) { for (auto it = obj.o.begin(); it != obj.o.end(); ++it) if (it->first == k) { obj.o.erase (it); return; } }
} // namespace

TEST (L0cBackup, AManualBackupIsVerifiedAfterItIsWrittenAndADamagedOneIsReported)
{
    const auto base = fsys::path (sldt::tempDir ("l0c-bkp1"));
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    CHECK (m.userData().db().run ("INSERT INTO tags (name) VALUES ('kick'), ('pad')", {}).ok);
    const auto rel = m.backup (err);
    sldt::note ("backup", rel.empty() ? err : rel);
    CHECK (! rel.empty());
    std::string d; CHECK (m.verifyBackup (rel, d)); sldt::note ("verify", d);
    // a damaged copy (one byte of a value changed): the manifest no longer matches
    auto text = slurp (base / "Data" / fsys::u8path (rel));
    const auto at = text.find ("kick"); CHECK (at != std::string::npos);
    text[at] = 'K';
    { std::ofstream (base / "Data" / "backups" / "damaged.json", std::ios::binary) << text; }
    CHECK (! m.verifyBackup ("backups/damaged.json", d)); sldt::note ("damaged", d);
    CHECK (d.find ("manifest_mismatch") != std::string::npos);
    CHECK (! m.verifyBackup ("../userdata.sqlite", d));                      // only files of backups/
    CHECK (m.close());
}

TEST (L0cBackup, AutomaticBackupsRollOverTenSlotsAndOnlyWhenSomethingChanged)
{
    const auto base = fsys::path (sldt::tempDir ("l0c-bkp2"));
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    std::vector<std::string> written;
    for (int i = 0; i < 13; ++i)
    {
        CHECK (m.userData().db().run ("INSERT INTO tags (name) VALUES (?)", { "t" + std::to_string (i) }).ok);
        const auto rel = m.autoBackup (false, err);
        CHECK (! rel.empty()); written.push_back (rel);
        { std::string e2; CHECK (m.autoBackup (false, e2).empty()); CHECK (e2.empty()); }   // nothing changed: no write
    }
    CHECK (written[10] == "backups/auto-0.json" && written[12] == "backups/auto-2.json");
    int autos = 0; for (auto& b : m.listBackups()) autos += b.automatic;
    CHECK (autos == app::AppModel::kAutoBackupSlots);
    // the newest automatic backup holds the newest content and verifies
    std::string d; CHECK (m.verifyBackup (written.back(), d));
    CHECK (slurp (base / "Data" / "backups" / "auto-2.json").find ("\"t12\"") != std::string::npos);
    CHECK (slurp (base / "Data" / "backups" / "auto-3.json").find ("\"t12\"") == std::string::npos);   // older slot, older content
    CHECK (m.close());
}

// every version restores against its own manifest: a real v7-shaped backup (no v8 tables, no roots.removed_at) is
// accepted and the v8 tables stay empty; a v7 backup that carries v8 tables, or a backup with an unknown column, is refused
TEST (L0cBackup, EachSchemaVersionRestoresAgainstItsOwnManifest)
{
    const auto base = fsys::path (sldt::tempDir ("l0c-bkp3"));
    fsys::create_directories (base / "A"); fsys::create_directories (base / "B");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok); CHECK (reg.add ("b", s8 (base / "B"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.version() == 8);
    CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'kept')", {}).ok);
    CHECK (a.db().run ("INSERT INTO roots (id, path, kind, added_at) VALUES ('src-1', '/x', 'source', 1)", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    mj::Value v; std::string e; CHECK (mj::parse (json, v, e));
    auto asV7 = [&] (bool keepNewTables)
    {
        mj::Value x = v; x.set ("schema_version", mj::Value::integer (7));
        auto& tables = member (x, "tables"); auto& man = member (x, "manifest");
        if (! keepNewTables) for (auto* t : { "kit_drafts", "kit_draft_pads", "label_override", "profiles", "grouping_edits" }) { eraseMember (tables, t); eraseMember (man, t); }
        auto& roots = member (tables, "roots"); auto& cols = member (roots, "columns").a;
        size_t k = 0; while (k < cols.size() && cols[k].s != "removed_at") ++k;
        if (k < cols.size()) { cols.erase (cols.begin() + (long) k); for (auto& r : member (roots, "rows").a) r.a.erase (r.a.begin() + (long) k); }
        member (man, "roots") = mj::Value::string (store::hashBackupTable (roots));
        return mj::write (x);
    };
    { store::UserData b; CHECK (b.open (reg, "b", "v7.sqlite").ok); const auto r = b.importJson (asV7 (false)); sldt::note ("v7", r.ok ? "accepted" : r.message); CHECK (r.ok);
      CHECK (b.db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'kept'").value_or (-1) == 1);
      CHECK (b.db().scalarInt ("SELECT count(*) FROM roots WHERE id = 'src-1' AND removed_at IS NULL").value_or (-1) == 1);
      CHECK (b.db().scalarInt ("SELECT count(*) FROM kit_drafts").value_or (-1) == 0); }
    { store::UserData b; CHECK (b.open (reg, "b", "v7x.sqlite").ok); const auto r = b.importJson (asV7 (true)); sldt::note ("v7_with_v8_tables", r.message); CHECK (! r.ok); }
    {   // an unknown column in a current backup
        mj::Value x = v; auto& tags = member (member (x, "tables"), "tags");
        member (tags, "columns").a.push_back (mj::Value::string ("colour"));
        for (auto& r : member (tags, "rows").a) r.a.push_back (mj::Value::string ("red"));
        member (member (x, "manifest"), "tags") = mj::Value::string (store::hashBackupTable (tags));
        store::UserData b; CHECK (b.open (reg, "b", "vcol.sqlite").ok); const auto r = b.importJson (mj::write (x)); sldt::note ("unknown_column", r.message); CHECK (! r.ok);
    }
    { store::UserData b; CHECK (b.open (reg, "b", "v8.sqlite").ok); CHECK (b.importJson (json).ok); CHECK (b.contentDigest() == a.contentDigest()); }
}

// B1-01: the largest kit draft the schema allows (128 pads, every pad row near its 256 KiB cap) backs up, verifies and
// restores; a pad row above the cap is refused by the store itself
TEST (L0cBackup, TheLargestAllowedKitDraftBacksUpAndRestores)
{
    const auto base = fsys::path (sldt::tempDir ("l0c-bkp4"));
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    auto& db = m.userData().db();
    CHECK (db.run ("INSERT INTO kit_drafts (id, name, kit_json, created_at, updated_at) VALUES (1, 'big', '{}', 1, 1)", {}).ok);
    const std::string pad = "{\"x\":\"" + std::string (262144 - 16, 'a') + "\"}";
    CHECK (pad.size() <= 262144);
    for (int p = 0; p < 128; ++p) CHECK (db.run ("INSERT INTO kit_draft_pads (draft_id, pad, json) VALUES (1, ?, ?)", { (std::int64_t) p, pad }).ok);
    CHECK (! db.run ("INSERT INTO kit_draft_pads (draft_id, pad, json) VALUES (1, 200, '{}')", {}).ok);                 // pad range
    CHECK (! db.run ("UPDATE kit_draft_pads SET json = ? WHERE pad = 0", { pad + std::string (100, ' ') }).ok);       // per-row cap
    const auto rel = m.backup (err);
    sldt::note ("backup", rel.empty() ? err : rel + " (" + std::to_string (fsys::file_size (base / "Data" / fsys::u8path (rel))) + " bytes)");
    CHECK (! rel.empty());
    const std::string digest = m.userData().contentDigest();
    CHECK (m.close());
    store::UserData b; fs::RootRegistry reg; fsys::create_directories (base / "R"); CHECK (reg.add ("r", s8 (base / "R"), fs::RootKind::Data).ok);
    CHECK (b.open (reg, "r").ok);
    CHECK (b.importJson (slurp (base / "Data" / fsys::u8path (rel))).ok);
    CHECK (b.contentDigest() == digest);
    CHECK (b.db().scalarInt ("SELECT count(*) FROM kit_draft_pads").value_or (-1) == 128);
}
