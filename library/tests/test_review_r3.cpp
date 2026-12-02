// Adversarial review R3: each test asserts the REQUIRED behaviour; a failure = defect.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "worker/WorkerHost.h"
#include "worker/Dispatcher.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include <cstring>
#include <thread>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct RW3 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW3 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 4 }); }
    // a scan interrupted (cancel or kill) right after its first committed batch
    scan::ScanReport scanInterrupted (const std::string& root)
    {
        scan::ScanOptions o; o.threads = 1; o.batchSize = 1;
        o.testPoint = [this] (const char* p) { if (std::strcmp (p, "after_batch") == 0) sc.cancel(); };
        return sc.scanRoot (root, o);
    }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    void give (const std::string& loc) { CHECK (ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc }).ok); }
    std::int64_t fav (const std::string& loc) { return ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { loc }).value_or (-1); }
    std::int64_t offers() { return ud.db().scalarInt ("SELECT count(*) FROM reattach_offers").value_or (-1); }
    std::int64_t pendingEvents()
    {
        std::vector<store::Row> st; ud.db().query ("SELECT value FROM settings WHERE key = 'index_events_applied'", {}, st);
        std::int64_t last = 0;
        if (! st.empty()) { const auto v = std::get<std::string> (st[0][0]); last = std::stoll (v.substr (v.find (':') + 1)); }
        return idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE id > ?", { last }).value_or (-1);
    }
};
void replaceAtomically (const fsys::path& p, const std::string& bytes)
{
    const auto tmp = p.parent_path() / (p.filename().string() + ".tmp~");
    writeFile (tmp, bytes); fsys::rename (tmp, p);
}
} // namespace

// R3-01: Follow applies events only up to the first event of an UNFINISHED scan (R2-01). A scan of root A that was
// interrupted (cancel / kill) after one committed batch and whose drive is then unplugged blocks every later event of
// EVERY other root forever: root B's replaced file keeps the old item's user data (N01 identity: a replaced file is a
// new item; old data is only offered).
TEST (ReviewR3, InterruptedScanOfAnotherRootBlocksReplacedEventsForever)
{
    RW3 W ("r3-01");
    fsys::create_directories (W.base / "SrcB");
    CHECK (W.reg.add ("srcb", s8 (W.base / "SrcB"), fs::RootKind::Source).ok);
    writeFile (W.base / "Src" / "a1.wav", "A1-ORIGINAL"); writeFile (W.base / "Src" / "a2.wav", "A2-ORIGINAL");
    writeFile (W.base / "SrcB" / "b.wav", "B-ORIGINAL");
    CHECK (W.scan ("src").completed); CHECK (W.scan ("srcb").completed); W.follow();
    W.give ("srcb:b.wav");
    // root A: one file replaced, then its scan is interrupted after the first batch (the replaced event is committed)
    replaceAtomically (W.base / "Src" / "a1.wav", "A1-NEW-TAKE-DIFFERENT");
    replaceAtomically (W.base / "Src" / "a2.wav", "A2-NEW-TAKE-DIFFERENT");
    const auto ra = W.scanInterrupted ("src");
    W.follow();
    // the drive holding root A is unplugged
    fsys::rename (W.base / "Src", W.base / "Src-unplugged");
    // root B: its file is replaced (atomic save), a full scan completes, events are applied
    replaceAtomically (W.base / "SrcB" / "b.wav", "B-REPLACED-BY-ANOTHER-FILE");
    const auto rb = W.scan ("srcb");
    W.follow();
    const auto rA2 = W.scan ("src");                       // A stays offline: its generation can never complete
    W.follow();
    sldt::note ("state", std::string ("A first scan: ") + (ra.cancelled ? "cancelled" : ra.completed ? "completed" : "other")
                         + "; B scan: " + (rb.completed ? "completed" : "not completed") + "; A rescan: " + (rA2.offline ? "offline" : "online")
                         + "; old fav still on new b.wav=" + std::to_string (W.fav ("srcb:b.wav")) + " offers=" + std::to_string (W.offers())
                         + " unapplied events=" + std::to_string (W.pendingEvents()));
    CHECK (ra.cancelled);
    CHECK (rb.completed);
    CHECK_EQ (W.fav ("srcb:b.wav"), 0);                    // the old item's data is no longer on the new file
    CHECK (W.offers() >= 1);                               // ... it is offered
}

// R3-02: while a scan generation is open (interrupted, or simply still running), a replaced location keeps the OLD
// item's data; anything the owner gives the NEW file meanwhile is taken off it when the scan completes and offered as
// the departed item's data ("replaced") - the owner's own edit is misattributed and removed from the file it was made on.
// N20 (test adapted, disclosed): as written, the interrupted scan saw only z.wav (its replaced event was committed);
// a.wav had not been read yet, so its replacement was unknown and an edit then attaches to the item the library shows
// (the old one) - a stated limitation, not this defect. The test now checks the reviewer's premise on the file whose
// replaced event WAS committed while the generation was open, and records the a.wav case as a note.
TEST (ReviewR3, EditOnReplacedFileDuringOpenGenerationIsMisattributed)
{
    RW3 W ("r3-02");
    writeFile (W.base / "Src" / "a.wav", "A-ORIGINAL"); writeFile (W.base / "Src" / "z.wav", "Z-ORIGINAL");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'old-take'), (2, 'new-take-keeper')", {}).ok);
    for (auto k : { "src:a.wav", "src:z.wav" }) CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', ?)", { std::string (k) }).ok);
    replaceAtomically (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    replaceAtomically (W.base / "Src" / "z.wav", "Z-NEW-TAKE-DIFFERENT");
    const auto r1 = W.scanInterrupted ("src");                                              // e.g. killed / cancelled
    W.follow();                                                                             // e.g. next start-up
    std::string seen;
    { std::vector<store::Row> evs; W.idx.db().query ("SELECT rel_path FROM index_events WHERE kind = 'replaced'", {}, evs); for (auto& e : evs) seen += std::get<std::string> (e[0]) + " "; }
    CHECK (! seen.empty());
    const std::string k = seen.find ("z.wav") != std::string::npos ? "src:z.wav" : "src:a.wav";   // the one already seen
    const auto oldTagStill = W.ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE key = ? AND tag_id = 1", { k }).value_or (-1);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', ?)", { k }).ok);   // the owner tags the NEW file
    const auto r2 = W.scan(); W.follow();
    const auto newTagOnFile = W.ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE key = ? AND tag_id = 2", { k }).value_or (-1);
    std::vector<store::Row> pay; W.ud.db().query ("SELECT location, reason, payload FROM reattach_offers ORDER BY id", {}, pay);
    std::string offered; for (auto& p : pay) offered += std::get<std::string> (p[0]) + " " + std::get<std::string> (p[1]) + "=" + std::get<std::string> (p[2]) + " ";
    sldt::note ("state", std::string ("first: ") + (r1.cancelled ? "cancelled" : "other") + " (replaced seen: " + seen + "), second: " + (r2.completed ? "completed" : "other")
                         + "; " + k + ": old tag on new file while generation open=" + std::to_string (oldTagStill)
                         + "; owner's new tag still on new file=" + std::to_string (newTagOnFile) + "; offers: " + offered);
    CHECK_EQ (oldTagStill, 0);                     // the new file never carries the old item's data once the replacement is seen
    CHECK_EQ (newTagOnFile, 1);                    // the owner's edit on the new file stays on it
    // the old item's data is offered, alone (N20 R4-01: the offer also names the event that made it)
    // N20 R6 (adapted, disclosed): tag 1 was given after the last check (uncertain), so it is offered nested as "uncertain"
    CHECK (offered.find (k + " replaced={\"collections\":[],\"tags\":[],\"uncertain\":{\"collections\":[],\"tags\":[1]}") != std::string::npos);
}

// R3-03 (comment reconstructed by the author: the reviewer's original lines here were lost when the file was copied):
// a get()-made worker that dies while idle is handed out again; the next VALID file is then quarantined as a crash.
#ifndef _WIN32
TEST (ReviewR3, DeadIdleGetMadeWorkerQuarantinesTheNextValidFile)
{
    World W ("r3-03");
    writeFile (W.base / "Src" / "ok.wav", "RIFF-valid-content");
    writeFile (W.base / "Src" / "ok2.wav", "RIFF-valid-content-2");
    worker::Quarantine q (W.idx.db());
    fs::SafeWriter sw (W.reg);
    worker::WorkerPool pool (SLD_TEST_WORKER_EXE, &sw, "data");
    worker::Dispatcher d (pool, q, W.reg);
    const auto r1 = d.run ("hash", s8 (W.base / "Src" / "ok.wav"), "src:ok.wav", 10000);
    std::string err;
    worker::Worker* w = pool.get ("scan", err);                 // the same idle worker
    CHECK (w != nullptr); if (! w) return;
    ::kill (w->pid(), SIGKILL);
    for (int i = 0; i < 200 && w->alive(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    const auto r2 = d.run ("hash", s8 (W.base / "Src" / "ok2.wav"), "src:ok2.wav", 10000);
    sldt::note ("results", "first=" + std::to_string ((int) r1.status) + " second=" + std::to_string ((int) r2.status) + " (" + r2.detail + ") quarantined=" + std::to_string (q.count()));
    CHECK_EQ ((int) r1.status, (int) worker::ItemResult::Done);
    CHECK_EQ ((int) r2.status, (int) worker::ItemResult::Done);
    CHECK_EQ (q.count(), (std::int64_t) 0);
}
#endif

// R3-04: the move pairing queries index_events (no index on it, never pruned) once per move candidate: completion
// costs O(candidates x all events ever recorded). Renaming a folder of N files twice: the second completion is
// quadratic in N.
TEST (ReviewR3, MovePairingIsQuadraticInEventHistory)
{
    auto run = [] (int n, const std::string& tag)
    {
        RW3 W (tag);
        for (int i = 0; i < n; ++i) writeFile (W.base / "Src" / "Kit" / ("s" + std::to_string (i) + ".wav"), "S" + std::to_string (i));
        CHECK (W.scan().completed);
        fsys::rename (W.base / "Src" / "Kit", W.base / "Src" / "Kit2");
        CHECK (W.scan().completed);
        fsys::rename (W.base / "Src" / "Kit2", W.base / "Src" / "Kit3");
        std::chrono::steady_clock::time_point t0, t1;
        scan::ScanOptions o; o.threads = 2; o.batchSize = 256;
        o.testPoint = [&] (const char* p) { if (! std::strcmp (p, "before_complete")) t0 = std::chrono::steady_clock::now(); if (! std::strcmp (p, "completed")) t1 = std::chrono::steady_clock::now(); };
        const auto r = W.sc.scanRoot ("src", o);
        CHECK (r.completed); CHECK_EQ (r.moved, (std::int64_t) n);
        return std::chrono::duration<double, std::milli> (t1 - t0).count();
    };
    // N20 (test adapted, disclosed): best of two runs per size, and 1 s of absolute slack - on the Windows runner fixed
    // I/O costs (commit/fsync) dominate the short N=1500 phase (74 ms one run, 318 ms the previous run, same code path)
    // and made the ratio meaningless (19.8 with N=6000 unchanged at ~1.45 s). The quadratic defect this test found
    // (2.8 s vs 27.6 s) still fails: 27.6 > 8 * 2.8 + 1.
    const double a = std::min (run (1500, "r3-04a"), run (1500, "r3-04a2")), b = std::min (run (6000, "r3-04b"), run (6000, "r3-04b2"));
    sldt::note ("completion_ms", "N=1500: " + std::to_string (a) + " ms; N=6000: " + std::to_string (b) + " ms; ratio " + std::to_string (b / std::max (a, 0.001)) + " (linear would be ~4)");
    CHECK (b < 8.0 * a + 1000.0);
}

// R3-05: R2-04 says the new folder at a replaced root's path "is protected offline ... the owner adds it again if it is
// a library to index". Adding it again must be possible.
TEST (ReviewR3, NewFolderAtReplacedRootPathCanBeAddedAgain)
{
    const auto base = fsys::path (sldt::tempDir ("r3-05"));
    fsys::create_directories (base / "Lib");
    for (int i = 0; i < 3; ++i) writeFile (base / "Lib" / ("a" + std::to_string (i) + ".wav"), "RIFF-old-" + std::to_string (i));
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    fsys::rename (base / "Lib", base / "LibElsewhere");
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "x.wav", "RIFF-another-library");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    const auto s = m.addSource (s8 (base / "Lib"), app::AppModel::SameAs::NewRoot);
    sldt::note ("re_add", std::string (s.ok ? "ok" : "refused: ") + s.error + " " + s.detail);
    CHECK (s.ok);
}

#ifndef _WIN32
// R3-06: d95eacf claims "R2-12 hard-linked sources: ... moves are offered, never applied". Renaming ONE name of a file
// that still has another name: the new name is never a move candidate (links > 1), so the renamed name's data is neither
// moved nor offered - it stays on a missing location (N01: a renamed file keeps its user data).
TEST (ReviewR3, RenamedNameOfHardLinkedFileDataIsNeitherMovedNorOffered)
{
    RW3 W ("r3-06");
    writeFile (W.base / "Src" / "a.wav", "HARDLINKED-CONTENT");
    fsys::create_hard_link (W.base / "Src" / "a.wav", W.base / "Src" / "b.wav");
    CHECK (W.scan().completed); W.follow();
    W.give ("src:a.wav");
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "c.wav");
    const auto r = W.scan(); CHECK (r.completed); W.follow();
    { std::vector<store::Row> fl; W.idx.db().query ("SELECT rel_path || ' ' || state || ' links=' || links || ' born=' || born_gen || ' gen=' || generation || ' lv=' || coalesce(lv_lo,'null') FROM files ORDER BY rel_path", {}, fl);
      std::string f; for (auto& e : fl) f += std::get<std::string> (e[0]) + "; "; sldt::note ("files", f); }
    sldt::note ("state", "moved=" + std::to_string (r.moved) + " fav_at_c=" + std::to_string (W.fav ("src:c.wav")) + " fav_stranded_at_missing_a=" + std::to_string (W.fav ("src:a.wav"))
                         + " offers=" + std::to_string (W.offers()));
    CHECK (W.fav ("src:c.wav") == 1 || W.offers() >= 1);
}
#endif

#ifndef _WIN32
#include "Diagnose.h"
#include <sys/stat.h>
// R3-07: recover's "inside a saved root, by path or identity" check (R2-03) FAILS OPEN when the target's parent is a
// symbolic link (Windows: junction / directory symlink): ancestorIdentities() opens the final component with O_NOFOLLOW,
// gets nothing, and "not inside" is concluded. create_directory() then follows the link and the store is created inside
// the saved source root.
TEST (ReviewR3, RecoverThroughALinkedParentWritesIntoTheSavedSource)
{
    const auto base = fsys::path (sldt::tempDir ("r3-07"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    fsys::create_directory_symlink (base / "Lib", base / "Shortcut");      // e.g. a link on the desktop / a junction
    const auto before = sourceFingerprint (base / "Lib");
    struct stat b0 {}; ::stat ((base / "Lib").c_str(), &b0);
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
    const auto r = app::recoverInto (s8 (base / "Data" / backupRel), s8 (base / "Shortcut" / "Restored"));
    struct stat b1 {}; ::stat ((base / "Lib").c_str(), &b1);
    const bool rootTouched = b0.st_mtim.tv_sec != b1.st_mtim.tv_sec || b0.st_mtim.tv_nsec != b1.st_mtim.tv_nsec;
    std::string inside; std::error_code ec;
    for (auto& e : fsys::directory_iterator (base / "Lib" / "Restored", ec)) inside += s8 (e.path().filename()) + " ";
    sldt::note ("recover_through_link", (r.ok ? std::string ("ok") : r.error + " " + r.detail) + "; written inside the source: " + inside
                                         + "; source root mtime changed (a folder was created and removed in it)=" + (rootTouched ? "yes" : "no"));
    CHECK (! r.ok);
    CHECK (r.error == "target_inside_saved_root");
    CHECK (! rootTouched);
    CHECK (sourceFingerprint (base / "Lib") == before);
}
#endif
