// Adversarial review R4 (of a6d33c7): each test asserts the REQUIRED behaviour; a failure = defect.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <chrono>
#include <cstring>
#include <thread>

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct RW4 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW4 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    void give (const std::string& loc) { CHECK (ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc }).ok); }
    std::int64_t fav (const std::string& loc) { return ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { loc }).value_or (-1); }
    std::int64_t offers() { return ud.db().scalarInt ("SELECT count(*) FROM reattach_offers").value_or (-1); }
    std::string offerList()
    {
        std::vector<store::Row> pay; ud.db().query ("SELECT id, location, reason FROM reattach_offers ORDER BY id", {}, pay);
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]) + " ";
        return s;
    }
    std::string events()
    {
        std::vector<store::Row> ev; idx.db().query ("SELECT id || ' ' || kind || ' ' || coalesce(from_rel_path,'-') || '->' || rel_path || ' gen=' || generation || ' from_event=' || coalesce(from_event,'-') FROM index_events ORDER BY id", {}, ev);
        std::string s; for (auto& e : ev) s += std::get<std::string> (e[0]) + "; ";
        return s;
    }
};
void replaceAtomically (const fsys::path& p, const std::string& bytes)
{
    const auto tmp = p.parent_path() / (p.filename().string() + ".tmp~");
    writeFile (tmp, bytes); fsys::rename (tmp, p);
}
} // namespace

// R4-01: a 'moved' event that continues a replaced event takes "the replaced offer" found by LOCATION + reason + old
// content hash (newest first), not by the event it continues. When this scan's replaced event produced no offer (the
// departed item had no data of its own), an OLDER pending 'replaced' offer at the same location with the same old hash -
// the data of a DIFFERENT, earlier item that the owner never re-attached - is silently restored onto the moved file and
// the offer is deleted. N01: old user data of a replaced item is only OFFERED, never silently applied to another file.
// Realistic sequence: a repair re-install rewrites a.wav with identical bytes (new file -> offer), later the owner keeps
// the old take as b.wav and records a new a.wav.
TEST (ReviewR4, StaleReplacedOfferIsSilentlyAppliedToAMovedFile)
{
    RW4 W ("r4-01");
    writeFile (W.base / "Src" / "a.wav", "TAKE-ONE-BYTES");
    CHECK (W.scan().completed); W.follow();
    W.give ("src:a.wav");                                                       // owner's favourite on item #1
    replaceAtomically (W.base / "Src" / "a.wav", "TAKE-ONE-BYTES");            // item #2: a new file, identical bytes
    CHECK (W.scan().completed); W.follow();
    const auto offersAfterReplace = W.offers();
    const auto favOnItem2 = W.fav ("src:a.wav");
    // the owner leaves the offer pending. Later: item #2 is renamed to b.wav and a new recording is saved as a.wav
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "b.wav");
    writeFile (W.base / "Src" / "a.wav", "TAKE-TWO-DIFFERENT-BYTES");
    const auto r = W.scan(); W.follow();
    sldt::note ("events", W.events());
    sldt::note ("state", "after replace: offers=" + std::to_string (offersAfterReplace) + " fav_on_item2=" + std::to_string (favOnItem2)
                         + "; after rename+new: moved=" + std::to_string (r.moved) + " fav_on_b(item2)=" + std::to_string (W.fav ("src:b.wav"))
                         + " fav_on_a(new)=" + std::to_string (W.fav ("src:a.wav")) + " offers=" + W.offerList());
    CHECK_EQ (offersAfterReplace, (std::int64_t) 1);
    CHECK_EQ (favOnItem2, (std::int64_t) 0);
    CHECK (r.completed);
    CHECK_EQ (W.fav ("src:b.wav"), (std::int64_t) 0);    // item #2 never had item #1's data: nothing is silently applied
    CHECK_EQ (W.offers(), (std::int64_t) 1);             // item #1's data is still only offered
}

// R4-01b: same defect when the owner DISMISSED this scan's own offer before the move is applied (interrupted scan,
// owner acts on the offer, scan resumes): the move then falls back to an older offer of another item.
TEST (ReviewR4, DismissedOfferMakesMoveTakeAnOlderItemsOffer)
{
    RW4 W ("r4-01b");
    writeFile (W.base / "Src" / "a.wav", "SAME-BYTES");
    writeFile (W.base / "Src" / "z.wav", "Z");
    CHECK (W.scan().completed); W.follow();
    W.give ("src:a.wav");                                                       // item #1
    replaceAtomically (W.base / "Src" / "a.wav", "SAME-BYTES");                 // item #2 (identical bytes)
    CHECK (W.scan().completed); W.follow();                                     // offer O1 (item #1's favourite), pending
    W.give ("src:a.wav");                                                       // the owner favourites item #2 itself
    // item #2 renamed away, a new file at a.wav; the scan commits the replaced event, is interrupted, events applied
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "b.wav");
    writeFile (W.base / "Src" / "a.wav", "BRAND-NEW-OCCUPANT");
    scan::ScanOptions o; o.threads = 1; o.batchSize = 1;
    o.testPoint = [&] (const char* p) { if (std::strcmp (p, "after_batch") == 0 && W.idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE kind = 'replaced' AND generation = 3").value_or (0) > 0) W.sc.cancel(); };
    const auto r1 = W.sc.scanRoot ("src", o);
    W.follow();
    // the owner dismisses the NEWEST offer at a.wav (item #2's favourite: "not for the new recording")
    const auto newest = W.ud.db().scalarInt ("SELECT max(id) FROM reattach_offers WHERE location = 'src:a.wav'").value_or (0);
    const auto offersBefore = W.offerList();
    CHECK (scan::reattach (W.ud, W.idx, newest, false).ok);
    const auto r2 = W.scan(); W.follow();
    sldt::note ("events", W.events());
    sldt::note ("state", std::string ("first: ") + (r1.cancelled ? "cancelled" : r1.completed ? "completed" : "other") + "; offers before dismiss: " + offersBefore
                         + "; dismissed=" + std::to_string (newest) + "; second: " + (r2.completed ? "completed" : "other") + " moved=" + std::to_string (r2.moved)
                         + "; fav_on_b(item2)=" + std::to_string (W.fav ("src:b.wav")) + " offers now: " + W.offerList());
    CHECK (r2.completed);
    CHECK_EQ (W.fav ("src:b.wav"), (std::int64_t) 0);    // the owner dismissed item #2's data; item #1's data must not appear on it
}

// R4-02: the R3-02 move-from-offer lookup scans reattach_offers (no index on location) once per move: applying a
// scan in which N tagged files were "kept as old" (folder renamed away, new files saved under the old names) costs
// O(N x offers) on the UI (message) thread.
TEST (ReviewR4, FollowOfReplacedThenMovedIsQuadraticInOffers)
{
    auto run = [] (int n, const std::string& tag)
    {
        RW4 W (tag);
        for (int i = 0; i < n; ++i) writeFile (W.base / "Src" / "Kit" / ("s" + std::to_string (i) + ".wav"), "OLD" + std::to_string (i));
        CHECK (W.scan().completed); W.follow();
        { store::Db::Tx tx (W.ud.db()); for (int i = 0; i < n; ++i) W.give ("src:Kit/s" + std::to_string (i) + ".wav"); CHECK (tx.commit().ok); }
        // N20 R6 (adapted, disclosed): one check after the edits, so the favourites certainly belong to the old files
        std::this_thread::sleep_for (std::chrono::milliseconds (5)); CHECK (W.scan().completed);
        fsys::rename (W.base / "Src" / "Kit", W.base / "Src" / "Kit_old");
        for (int i = 0; i < n; ++i) writeFile (W.base / "Src" / "Kit" / ("s" + std::to_string (i) + ".wav"), "NEW" + std::to_string (i));
        const auto r = W.scan(); CHECK (r.completed); CHECK_EQ (r.moved, (std::int64_t) n);
        const auto t0 = std::chrono::steady_clock::now();
        const auto f = W.follow();
        const auto ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        CHECK_EQ (W.fav ("src:Kit_old/s0.wav"), (std::int64_t) 1);
        sldt::note ("n" + std::to_string (n), "follow " + std::to_string (ms) + " ms, moved=" + std::to_string (f.moved) + " offers left=" + std::to_string (W.offers()));
        return ms;
    };
    const double a = run (1000, "r4-02a"), b = run (4000, "r4-02b");
    sldt::note ("ratio", std::to_string (b / std::max (a, 0.001)) + " for 4x the files (linear ~4, quadratic ~16)");
    CHECK (b / std::max (a, 0.001) < 8.0);
}

// R4-03 (pre-existing in Follow, not introduced by a6d33c7): collect()/remove() look up item_tags and collection_items by
// (scope, key), but both primary keys lead with tag_id / collection_id: every moved/replaced event scans both tables.
// Renaming a folder of N tagged files costs O(N x tags) when the events are applied (UI thread).
TEST (ReviewR4, FollowOfTaggedFolderRenameIsQuadraticInTags)
{
    auto run = [] (int n, const std::string& tag)
    {
        RW4 W (tag);
        for (int i = 0; i < n; ++i) writeFile (W.base / "Src" / "Kit" / ("s" + std::to_string (i) + ".wav"), "S" + std::to_string (i));
        CHECK (W.scan().completed); W.follow();
        CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'kick')", {}).ok);
        { store::Db::Tx tx (W.ud.db()); for (int i = 0; i < n; ++i) W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', ?)", { "src:Kit/s" + std::to_string (i) + ".wav" }); CHECK (tx.commit().ok); }
        fsys::rename (W.base / "Src" / "Kit", W.base / "Src" / "Kit2");
        const auto r = W.scan(); CHECK (r.completed); CHECK_EQ (r.moved, (std::int64_t) n);
        const auto t0 = std::chrono::steady_clock::now();
        W.follow();
        const auto ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        sldt::note ("n" + std::to_string (n), "follow " + std::to_string (ms) + " ms");
        return ms;
    };
    const double a = run (1000, "r4-03a"), b = run (4000, "r4-03b");
    sldt::note ("ratio", std::to_string (b / std::max (a, 0.001)) + " for 4x the files (linear ~4, quadratic ~16)");
    CHECK (b / std::max (a, 0.001) < 8.0);
}

#ifndef _WIN32
// R4-04: R3-07 made insideSavedRoot fail closed only when the identity chain is EMPTY. A chain that is cut short
// (ancestorIdentities stops silently at depth 256, or at the first ancestor it cannot open) is treated as complete:
// a target below the cut is "proven" outside the saved root and the store is created inside the source.
TEST (ReviewR4, RecoverFailsOpenWhenTheIdentityChainIsTruncatedByDepth)
{
    const auto base = fsys::path (sldt::tempDir ("r4-04"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::path deep = base / "Lib";
    for (int i = 0; i < 260; ++i) deep /= "d";
    fsys::create_directories (deep);
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    const auto before = sourceFingerprint (base / "Lib");
    const auto r = app::recoverInto (s8 (base / "Data" / backupRel), s8 (deep / "Restored"));
    std::error_code ec;
    const bool created = fsys::exists (deep / "Restored" / "userdata.sqlite", ec);
    sldt::note ("recover_deep_in_source", (r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 80)) + "; store created inside the source: " + (created ? "yes" : "no"));
    CHECK (! r.ok);
    CHECK (! created);
    CHECK (sourceFingerprint (base / "Lib") == before);
}
#endif

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
// R4-04b: the same fail-open with an ordinary permission layout: a folder inside the source that the owner may traverse
// but not list (mode 0711, e.g. created by an installer as another user). ancestorIdentities() cannot open it O_RDONLY
// from its child, the chain stops there, the saved root above is never seen, and recover creates the store INSIDE the
// source. (Run as an unprivileged user in a child process; root bypasses the permission.)
TEST (ReviewR4, RecoverFailsOpenBelowAnUnlistableFolderInTheSource)
{
    const auto base = fsys::path (sldt::tempDir ("r4-04b"));
    fsys::create_directories (base / "Lib" / "Vendor" / "Kits"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    // the unprivileged owner can reach everything; Vendor is traverse-only; Kits is the owner's writable folder
    for (auto p = base; ; p = p.parent_path()) { ::chmod (p.c_str(), 0755); if (p == p.parent_path() || p.parent_path() == "/tmp") break; }
    std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (base, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        ::chmod (it->path().c_str(), it->is_directory() ? 0777 : 0666);
    ::chmod (base.c_str(), 0777);
    // N20 (test adapted, disclosed): CI runs unprivileged, so the child cannot switch to uid 65534 (exit 90). Without root
    // the test runs as the current user and makes Vendor traverse-only for its OWNER (0311) - the same layout as 0711 seen
    // by another user.
    const bool asRoot = ::geteuid() == 0;
    ::chmod ((base / "Lib" / "Vendor").c_str(), asRoot ? 0711 : 0311);
    const auto before = sourceFingerprint (base / "Lib");
    const auto backup = s8 (base / "Data" / backupRel), target = s8 (base / "Lib" / "Vendor" / "Kits" / "Restored");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (asRoot && (::setgid (65534) != 0 || ::setuid (65534) != 0)) ::_exit (90);
        const auto r = app::recoverInto (backup, target);
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "%s %s %s", r.ok ? "ok" : "refused", r.error.c_str(), r.detail.substr (0, 120).c_str()); std::fclose (f); }
        ::_exit (r.ok ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    const bool created = fsys::exists (base / "Lib" / "Vendor" / "Kits" / "Restored" / "userdata.sqlite", ec);
    sldt::note ("recover_as_owner", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " result: " + childOut
                                   + "; store created inside the source: " + (created ? "yes" : "no"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);
    CHECK (! created);
    CHECK (sourceFingerprint (base / "Lib") == before);
    ::chmod ((base / "Lib" / "Vendor").c_str(), 0755);
}
#endif

// R4-05: R3-02's original premise, on the file the interrupted scan had NOT yet read (a6d33c7 re-targeted the R3 test to
// the file that WAS read and disclosed this as a limitation). While a generation stays open (interrupted scan, root
// offline for days) the library keeps showing a.wav as the old item; the owner auditions the file on disk (the new
// take) and tags it; when the scan resumes the tag is taken off the file it was made on and offered away as the old
// item's data.
TEST (ReviewR4, EditOnNotYetReadReplacementIsOfferedAway)
{
    RW4 W ("r4-05");
    writeFile (W.base / "Src" / "a.wav", "A-ORIGINAL"); writeFile (W.base / "Src" / "z.wav", "Z-ORIGINAL");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'old-take'), (2, 'new-take-keeper')", {}).ok);
    for (auto k : { "src:a.wav", "src:z.wav" }) CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', ?)", { std::string (k) }).ok);
    replaceAtomically (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    replaceAtomically (W.base / "Src" / "z.wav", "Z-NEW-TAKE-DIFFERENT");
    scan::ScanOptions o; o.threads = 1; o.batchSize = 1;
    o.testPoint = [&] (const char* p) { if (std::strcmp (p, "after_batch") == 0) W.sc.cancel(); };
    const auto r1 = W.sc.scanRoot ("src", o); W.follow();
    std::string seen; { std::vector<store::Row> evs; W.idx.db().query ("SELECT rel_path FROM index_events WHERE kind = 'replaced'", {}, evs); for (auto& e : evs) seen += std::get<std::string> (e[0]) + " "; }
    const std::string k = seen.find ("z.wav") != std::string::npos ? "src:a.wav" : "src:z.wav";   // the one NOT yet read
    // N20 (test adapted, disclosed): an edit within 20 ms of the new file's change time counts as the departed item's (clock
    // granularity slack); an owner's edit comes later - the synthetic sequence is faster, so the test waits 50 ms
    std::this_thread::sleep_for (std::chrono::milliseconds (50));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', ?)", { k }).ok);   // owner tags the file on disk
    const auto r2 = W.scan(); W.follow();
    const auto newTagOnFile = W.ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE key = ? AND tag_id = 2", { k }).value_or (-1);
    sldt::note ("state", std::string ("first: ") + (r1.cancelled ? "cancelled" : "other") + " (replaced seen: " + seen + "); second: " + (r2.completed ? "completed" : "other")
                         + "; " + k + ": owner's tag still on the file=" + std::to_string (newTagOnFile) + "; offers: " + W.offerList());
    // N20 R6 (expectation changed again, disclosed): R5-02 kept this edit on the new file by comparing times from two
    // different clocks - R6-01/02 showed that misattributes old data. The edit was made after the library last checked
    // the file, so which file it was meant for is not known: it is OFFERED (with the departed item's data), never
    // silently kept on the new file and never lost.
    CHECK_EQ (newTagOnFile, (std::int64_t) 0);
    CHECK (W.offerList().find (k + "/replaced") != std::string::npos);
}

#ifndef _WIN32
// R4-06 probe (R3-06): the hard-link 'ambiguous' offer must be made once, not again on every later scan or resume
TEST (ReviewR4, HardLinkOfferIsNotRepeatedOnLaterScans)
{
    RW4 W ("r4-06");
    writeFile (W.base / "Src" / "a.wav", "HARDLINKED-CONTENT");
    fsys::create_hard_link (W.base / "Src" / "a.wav", W.base / "Src" / "b.wav");
    CHECK (W.scan().completed); W.follow();
    W.give ("src:a.wav");
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "c.wav");
    CHECK (W.scan().completed); W.follow();
    const auto o1 = W.offers();
    const auto ev1 = W.idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE kind = 'ambiguous'").value_or (-1);
    for (int i = 0; i < 3; ++i) { CHECK (W.scan().completed); W.follow(); }
    const auto ev2 = W.idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE kind = 'ambiguous'").value_or (-1);
    sldt::note ("state", "offers after rename=" + std::to_string (o1) + " ambiguous events=" + std::to_string (ev1) + "; after 3 more scans: offers=" + std::to_string (W.offers())
                         + " ambiguous events=" + std::to_string (ev2) + " list: " + W.offerList());
    CHECK_EQ (o1, (std::int64_t) 1);
    CHECK_EQ (W.offers(), (std::int64_t) 1);
    CHECK_EQ (ev2, ev1);
}
#endif

// N20 R4-03 (author): userdata migration 5 adds INDEXES only, so a backup written at version 4 has the same table
// layout and must still be accepted; older or newer versions are refused.
TEST (ReviewR4, Version4BackupStillImportsAfterTheIndexOnlyMigration)
{
    const auto base = fsys::path (sldt::tempDir ("r4-v4backup"));
    fsys::create_directories (base / "A"); fsys::create_directories (base / "B");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok); CHECK (reg.add ("b", s8 (base / "B"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.version() >= 5);                                     // 5 (indexes) and later index/edit-log-only versions
    CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'kept')", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    mj::Value v; std::string e; CHECK (mj::parse (json, v, e));
    // L0c (disclosed fixture change, D2 4.5): since user-data v8 the current layout is no longer the v4 one, so the v4
    // backup is built as a v4 backup really is: the tables added after v4 (empty here) and roots.removed_at (NULL here)
    // are removed, and the roots digest is recomputed with the store's own table hasher. The assertions are unchanged.
    auto member = [] (mj::Value& obj, const std::string& k) -> mj::Value& { for (auto& kv : obj.o) if (kv.first == k) return kv.second; static mj::Value none; return none; };
    auto erase = [] (mj::Value& obj, const std::string& k) { for (auto it = obj.o.begin(); it != obj.o.end(); ++it) if (it->first == k) { obj.o.erase (it); return; } };
    auto with = [&] (int ver)
    {
        mj::Value x = v; x.set ("schema_version", mj::Value::integer (ver));
        if (ver < 8)
        {
            auto& tables = member (x, "tables"); auto& man = member (x, "manifest");
            for (auto* t : { "kit_drafts", "kit_draft_pads", "label_override", "profiles", "grouping_edits" }) { erase (tables, t); erase (man, t); }
            auto& roots = member (tables, "roots"); auto& cols = member (roots, "columns").a;
            size_t k = 0; while (k < cols.size() && cols[k].s != "removed_at") ++k;
            if (k < cols.size()) { cols.erase (cols.begin() + (long) k); for (auto& r : member (roots, "rows").a) r.a.erase (r.a.begin() + (long) k); }
            member (man, "roots") = mj::Value::string (store::hashBackupTable (roots));
        }
        return mj::write (x);
    };
    { store::UserData b; CHECK (b.open (reg, "b", "v4.sqlite").ok); const auto r = b.importJson (with (4)); sldt::note ("v4", r.ok ? "accepted" : r.message); CHECK (r.ok);
      CHECK_EQ (b.db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'kept'").value_or (-1), (std::int64_t) 1); }
    { store::UserData b; CHECK (b.open (reg, "b", "v3.sqlite").ok); CHECK (! b.importJson (with (3)).ok); }
    { store::UserData b; CHECK (b.open (reg, "b", "vnext.sqlite").ok); CHECK (! b.importJson (with (a.version() + 1)).ok); }
}
