// L0c C2 (design D2 4.2, review B1-05/-27): edit-time identity of LOCATION-scoped edits ("this file here"). The file is
// re-checked by handle metadata in a worker (no re-hash); the index row is re-read inside the transaction; every item
// has an outcome. Synthetic files only.
#include "T.h"
#include "AppModel.h"
#include "store/Stores.h"
#include "util/Platform.h"
#include <filesystem>
#include <fstream>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
using Scope = app::AppModel::Scope;
using Field = app::AppModel::ItemField;

struct World
{
    fsys::path base; app::AppModel m; std::string src;
    std::vector<app::AppModel::DiscoverRow> rows;
    explicit World (const char* tag, bool weakLast = false)
    {
        base = fsys::path (sldt::tempDir (tag));
        const char* paths[] = { "Kit/a.wav", "Kit/b.wav", "Kit/c.wav", "Other/d.wav" };
        for (auto* p : paths) { fsys::create_directories ((base / "Samples" / p).parent_path()); std::ofstream (base / "Samples" / p, std::ios::binary) << "RIFF-synthetic-" << p; }
        std::string err;
        if (! m.open (s8 (base / "Data"), kExe, err)) return;
        m.addSource (s8 (base / "Samples"));
        for (auto& r : m.roots()) if (r.kind == "source") src = r.id;
        // index rows carrying the files' real identity (as a completed scan records it)
        fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
        store::Index ix; ix.open (reg, "data");
        // identity exactly as the scanner records it: from the directory listing (FsInstanceId, size, LastWrite, ChangeTime)
        const auto rootSt = plat::statNoFollow (s8 (base / "Samples"));
        const fs::FileIdentity rootId { rootSt.volume, rootSt.idHigh, rootSt.idLow };
        for (int i = 0; i < 4; ++i)
        {
            const fsys::path rel (paths[i]);
            const auto L = fs::listBeneath (s8 (base / "Samples"), rootId, rel.parent_path().generic_string());
            fs::DirEntry e; for (auto& x : L.entries) if (x.name == rel.filename().generic_string()) e = x;
            ix.db().run ("INSERT INTO files (root_id, rel_path, dir_rel, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, ctime_ns, weak_id, content_hash, pcm_id, generation, state, format, born_gen)"
                         " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,1,'present','wav',1)",
                         { src, std::string (paths[i]), rel.parent_path().generic_string(), (std::int64_t) e.id.volume, (std::int64_t) e.id.idHigh,
                           (std::int64_t) e.id.idLow, (std::int64_t) e.size, e.mtimeNs, e.ctimeNs, (std::int64_t) ((weakLast && i == 3) || e.weakId ? 1 : 0),
                           "c" + std::to_string (i), "p" + std::to_string (i) });
        }
        ix.db().close();
        rows = m.discoverPage ({}, 0, 100);
    }
    app::AppModel::DiscoverRow row (const std::string& rel) const { for (auto& r : rows) if (r.rel == rel) return r; return {}; }
    std::string outcomes (const app::AppModel::EditReport& r) { std::string s; for (auto& k : r.skipped) s += k.result + " "; return s; }
};
} // namespace

TEST (L0cIdentity, AnUnchangedFileIsEditedHereAndItsIdentityIsRecorded)
{
    World w ("l0c-id1");
    CHECK (w.rows.size() == 4);
    auto r = w.m.setItemField ({ w.row ("Kit/a.wav") }, Field::Favourite, 1, Scope::Location);
    sldt::note ("outcomes", w.outcomes (r) + r.error);
    CHECK (r.error.empty()); CHECK (r.ok == 1); CHECK (r.skipped.empty());
    const auto loc = w.src + ":Kit/a.wav";
    CHECK (w.m.userData().db().scalarInt ("SELECT favourite FROM location_user WHERE location = ?", { loc }).value_or (0) == 1);
    CHECK (w.m.userData().db().scalarInt ("SELECT count(*) FROM item_user WHERE pcm_id = 'p0'").value_or (-1) == 0);   // not the audio
    CHECK (w.m.userData().db().scalarInt ("SELECT count(*) FROM edit_identity WHERE location = ? AND kind = 'fav'", { loc }).value_or (0) == 1);
    // the location tag is found by a rule, and only for that file (not for other copies of the audio)
    CHECK (w.m.tagItems ({ w.row ("Kit/b.wav") }, "here", true, Scope::Location).ok == 1);
    app::AppModel::DiscoverFilter f; f.rule = R"({"f":"tag","op":"has","v":"here"})";
    std::string fe; auto found = w.m.discoverPage (f, 0, 10, &fe); sldt::note ("rule", fe + " n=" + std::to_string (found.size()));
    CHECK (found.size() == 1 && found[0].rel == "Kit/b.wav");
    CHECK (w.m.collectItems ({ w.row ("Kit/c.wav") }, "Picks", true, Scope::Location).ok == 1);
    // rating / archive belong to the audio: refused for location scope, visibly
    CHECK (! w.m.setItemField ({ w.row ("Kit/a.wav") }, Field::Rating, 3, Scope::Location).error.empty());
    CHECK (! w.m.setItemField ({ w.row ("Kit/a.wav") }, Field::Archived, 1, Scope::Location).error.empty());
    CHECK (w.m.close());
}

TEST (L0cIdentity, ChangedGoneWeakAndOfflineFilesAreRefusedPerItem)
{
    World w ("l0c-id2", true);
    { std::ofstream (w.base / "Samples" / "Kit" / "a.wav", std::ios::binary | std::ios::app) << "more"; }   // changed since the index
    std::error_code ec; fsys::remove (w.base / "Samples" / "Kit" / "b.wav", ec);                          // gone
    auto stale = w.row ("Kit/c.wav"); stale.pcmId = "pOLD";                                               // the owner saw other audio
    auto r = w.m.setItemField ({ w.row ("Kit/a.wav"), w.row ("Kit/b.wav"), stale, w.row ("Other/d.wav") }, Field::Protected, 1, Scope::Location);
    const auto o = w.outcomes (r);
    sldt::note ("outcomes", o);
    CHECK (r.error.empty()); CHECK (r.ok == 0); CHECK (r.skipped.size() == 4);
    CHECK (o == "changed changed changed weak_identity ");
    CHECK (w.m.userData().db().scalarInt ("SELECT count(*) FROM location_user").value_or (-1) == 0);
    CHECK (w.m.userData().db().scalarInt ("SELECT count(*) FROM edit_identity").value_or (-1) == 0);
    // nothing was written to the source folder by the check
    CHECK (fsys::exists (w.base / "Samples" / "Kit" / "c.wav"));
    // a removed source is offline for location edits
    CHECK (w.m.removeSource (w.src).ok);
    auto r2 = w.m.tagItems ({ w.row ("Kit/c.wav") }, "x", true, Scope::Location);
    CHECK (r2.ok == 0); CHECK (w.outcomes (r2) == "not_current ");   // its index rows are gone with it
    CHECK (w.m.close());
}

TEST (L0cIdentity, TheIndexRowIsReReadInsideTheTransaction)
{
    World w ("l0c-id3");
    // between the file check and the transaction a re-scan records a different identity for the row (stale generation)
    app::AppModel::testAfterLocationCheck = [&]
    {
        fs::RootRegistry reg; reg.add ("data", s8 (w.base / "Data"), fs::RootKind::Data);
        store::Index ix; ix.open (reg, "data");
        ix.db().run ("UPDATE files SET mtime_ns = mtime_ns + 1 WHERE rel_path = 'Kit/a.wav'", {});
        ix.db().close();
    };
    auto r = w.m.setItemField ({ w.row ("Kit/a.wav"), w.row ("Kit/b.wav") }, Field::Favourite, 1, Scope::Location);
    app::AppModel::testAfterLocationCheck = nullptr;
    sldt::note ("outcomes", w.outcomes (r));
    CHECK (r.ok == 1); CHECK (w.outcomes (r) == "changed ");
    CHECK (w.m.userData().db().scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { w.src + ":Kit/a.wav" }).value_or (-1) == 0);
    CHECK (w.m.close());
}

TEST (L0cIdentity, ProtectedFilesAreSkippedInBulkAndReported)
{
    World w ("l0c-id4");
    CHECK (w.m.setItemField ({ w.row ("Kit/a.wav") }, Field::Protected, 1, Scope::Location).ok == 1);
    CHECK (w.m.setItemField ({ w.row ("Kit/b.wav") }, Field::Protected, 1).ok == 1);                 // the audio is protected
    auto r = w.m.tagItems ({ w.row ("Kit/a.wav"), w.row ("Kit/b.wav"), w.row ("Kit/c.wav") }, "bulk", true, Scope::Location);
    CHECK (r.ok == 1); CHECK (w.outcomes (r) == "protected protected ");
    // one item: the owner's explicit single edit is allowed
    CHECK (w.m.tagItems ({ w.row ("Kit/a.wav") }, "bulk", true, Scope::Location).ok == 1);
    CHECK (w.m.close());
}
