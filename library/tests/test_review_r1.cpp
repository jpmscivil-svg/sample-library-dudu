// Adversarial review R1: tests that demonstrate defects (each test asserts the REQUIRED behaviour; a failure = defect).
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "worker/WorkerHost.h"
#include <csignal>
#include <thread>
#ifndef _WIN32
#include <signal.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
// wraps the fake identifier; can make the next identifications report "busy" (a DAW holding the file)
struct FlakyIdentifier : scan::Identifier
{
    FakeIdentifier inner; std::atomic<bool> busy { false };
    scan::IdentifyResult identify (const scan::IdentifyRequest& q) override
    {
        if (busy.load()) { scan::IdentifyResult r; r.status = scan::IdentifyResult::Busy; r.detail = "busy"; return r; }
        return inner.identify (q);
    }
};
struct RW : World
{
    store::UserData ud;
    FlakyIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan() { return sc.scanRoot ("src", { 2, 4 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    void give (const std::string& loc) { CHECK (ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc }).ok); }
    std::int64_t fav (const std::string& loc) { return ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { loc }).value_or (-1); }
    std::int64_t events (const char* kind) { return idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE kind = ?", { std::string (kind) }).value_or (-1); }
};
} // namespace

// R1-01a: replacement observed across a scan in which the location was MISSING -> no 'replaced' event; the old
// location data is applied to the new content silently (N01 §5.2 violated)
TEST (ReviewR1, ReplacementAfterAMissingScanIsOffered)
{
    RW W ("r1-01a");
    writeFile (W.base / "Src" / "kick.wav", "KICK-V1-ORIGINAL");
    CHECK (W.scan().completed);
    W.give ("src:kick.wav");
    fsys::remove (W.base / "Src" / "kick.wav");
    CHECK (W.scan().completed);                                     // kick.wav: missing
    writeFile (W.base / "Src" / "kick.wav", "A-TOTALLY-DIFFERENT-KICK");
    CHECK (W.scan().completed);
    const auto f = W.follow();
    sldt::note ("replaced_events", std::to_string (W.events ("replaced")));
    sldt::note ("fav_on_new_content", std::to_string (W.fav ("src:kick.wav")));
    CHECK_EQ (W.events ("replaced"), 1);
    CHECK_EQ (W.fav ("src:kick.wav"), 0);                           // must not be silently applied to the new bytes
}

// R1-01b: same, with a transient BUSY in between (file held by a writer during one scan)
TEST (ReviewR1, ReplacementAfterABusyScanIsOffered)
{
    RW W ("r1-01b");
    writeFile (W.base / "Src" / "tom.wav", "TOM-V1");
    CHECK (W.scan().completed);
    W.give ("src:tom.wav");
    writeFile (W.base / "Src" / "tom.wav", "TOM-V2-RE-RENDERED-LONGER");   // re-rendered in place by a DAW
    W.id.busy = true;
    CHECK (W.scan().completed);                                     // the DAW still holds it: busy, content identity dropped
    W.id.busy = false;
    sldt::note ("state_after_busy", W.idx.db().scalarInt ("SELECT content_hash IS NULL FROM files WHERE rel_path = 'tom.wav'").value_or (-1) ? "hash NULL" : "hash kept");
    CHECK (W.scan().completed);
    W.follow();
    sldt::note ("replaced_events", std::to_string (W.events ("replaced")));
    CHECK_EQ (W.events ("replaced"), 1);
    CHECK_EQ (W.fav ("src:tom.wav"), 0);
}

// R1-02: move back to a location the index already knows (row in state 'moved'/'missing'): new_location is only set on
// INSERT, never on the ON CONFLICT update, so the move is not recognised; user data stays at the vanished location
TEST (ReviewR1, MoveBackToAPreviouslyKnownLocationCarriesUserData)
{
    RW W ("r1-02");
    writeFile (W.base / "Src" / "a" / "x.wav", "XXXX");
    fsys::create_directories (W.base / "Src" / "b");
    CHECK (W.scan().completed);
    W.give ("src:a/x.wav");
    fsys::rename (W.base / "Src" / "a" / "x.wav", W.base / "Src" / "b" / "x.wav");
    CHECK_EQ (W.scan().moved, 1);
    W.follow();
    CHECK_EQ (W.fav ("src:b/x.wav"), 1);
    fsys::rename (W.base / "Src" / "b" / "x.wav", W.base / "Src" / "a" / "x.wav");   // the owner undoes the move
    const auto r = W.scan();
    W.follow();
    sldt::note ("second_move", "moved=" + std::to_string (r.moved) + " fav_at_a=" + std::to_string (W.fav ("src:a/x.wav")) + " fav_at_b=" + std::to_string (W.fav ("src:b/x.wav")));
    CHECK_EQ (r.moved, 1);
    CHECK_EQ (W.fav ("src:a/x.wav"), 1);
}

// R1-03: rename ONTO an existing indexed file (a.wav -> b.wav, replacing b): the old row of b is overwritten in place,
// so a's move is never recognised; a's data stays at the vanished location and b's old data is "offered" at b
TEST (ReviewR1, RenameOverAnExistingFileCarriesTheMovedItemsData)
{
    RW W ("r1-03");
    writeFile (W.base / "Src" / "a.wav", "AAAA");
    writeFile (W.base / "Src" / "b.wav", "BBBBBB");
    CHECK (W.scan().completed);
    CHECK (W.scan().completed);                                     // steady state: a second generation has completed
    W.give ("src:a.wav");
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "b.wav");
    const auto r = W.scan();
    const auto f = W.follow();
    sldt::note ("rename_over", "moved=" + std::to_string (r.moved) + " replaced_events=" + std::to_string (W.events ("replaced")) + " fav_at_a=" + std::to_string (W.fav ("src:a.wav")) + " fav_at_b=" + std::to_string (W.fav ("src:b.wav")));
    CHECK_EQ (r.moved, 1);
    CHECK_EQ (W.fav ("src:b.wav"), 1);
}

#ifndef _WIN32
// R1-04: get() hands out a raw pointer to an UNLEASED lease-made worker; lease() of another role at the cap evicts it
// (kills and frees it) while the get() caller still holds the pointer; and lease() of the same role hands the same
// worker to a second caller.
TEST (ReviewR1, GetMadeWorkerIsNeverSharedOrEvicted)
{
    // N20 (fix of R1-04; reviewer's scenario adapted - disclosed): get() and lease() own separate workers. get() never
    // returns a lease-made worker (here: refused at the cap), a lease never returns a get()-made one, and eviction for an
    // audition lease never touches a get()-made worker.
    worker::WorkerPool pool (SLD_TEST_WORKER_EXE, nullptr, "", {}, 2);
    std::string err;
    worker::Worker* leaseMade = nullptr;
    { auto l = pool.lease ("scan", err, 1000); CHECK ((bool) l); leaseMade = l.get(); }   // a lease-made scan worker, now idle
    worker::Worker* render = pool.get ("render", err);                                    // a get()-made worker: cap reached
    CHECK (render != nullptr);
    if (! render) return;
    worker::Worker* w = pool.get ("scan", err);
    sldt::note ("get_scan_at_cap", w ? "returned a worker" : "refused: " + err);
    CHECK (w == nullptr || w != leaseMade);
    {
        auto same = pool.lease ("render", err, 0);                                        // never the get()-made render worker
        CHECK (! (same && same.get() == render));
    }
    const int pid = render->pid();
    auto a = pool.lease ("audition", err, 2000);                                          // may evict ONLY the idle lease-made scan worker
    CHECK ((bool) a);
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
    CHECK (::kill (pid, 0) == 0);                                                         // the get()-made worker is alive
    CHECK_EQ (render->pid(), pid);                                                        // and its object is valid
    CHECK (pool.liveCount() <= 2);
}
#endif

#include "AppModel.h"
#include "Diagnose.h"
// R1-05: --recover writes a new user-data store into a folder INSIDE a source root that the backup itself names
// (no protection set is loaded before the store is created; Data roots also skip the volume check in add())
TEST (ReviewR1, RecoverNeverWritesIntoASavedSourceRoot)
{
    const auto base = fsys::path (sldt::tempDir ("r1-05"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    const auto r = app::recoverInto (s8 (base / "Data" / backupRel), s8 (base / "Lib" / "Restored"));
    std::string inside; std::error_code ec;
    for (auto& e : fsys::directory_iterator (base / "Lib" / "Restored", ec)) inside += s8 (e.path().filename()) + " ";
    sldt::note ("recover_into_source", (r.ok ? std::string ("ok") : r.error) + "; written inside the source root: " + inside);
    CHECK (! r.ok);
    CHECK (! fsys::exists (base / "Lib" / "Restored"));
}

// R1-06: every completed directory runs "SELECT DISTINCT dir_rel FROM files WHERE root_id = ? AND state NOT IN (...)"
// over the WHOLE root: an unchanged rescan costs O(directories x files)
TEST (ReviewR1, UnchangedRescanScalesLinearly)
{
    auto run = [] (int dirs, int perDir, const char* tag)
    {
        RW W (tag);
        for (int d = 0; d < dirs; ++d)
        {
            const auto dir = W.base / "Src" / ("d" + std::to_string (d / 20)) / ("e" + std::to_string (d));
            fsys::create_directories (dir);
            for (int f = 0; f < perDir; ++f) std::ofstream (dir / ("f" + std::to_string (f) + ".wav"), std::ios::binary) << d << "-" << f;
        }
        CHECK (W.sc.scanRoot ("src", { 2, 256 }).completed);
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = W.sc.scanRoot ("src", { 2, 256 });
        const double ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        CHECK (r.completed); CHECK_EQ (r.unchanged, (std::int64_t) dirs * perDir);
        return ms;
    };
    const double smallRun = run (200, 25, "r1-06a"), big = run (800, 25, "r1-06b");
    sldt::note ("unchanged_rescan_ms", "5000 files/200 dirs=" + std::to_string (smallRun) + " 20000 files/800 dirs=" + std::to_string (big) + " ratio=" + std::to_string (big / smallRun));
    CHECK (big / smallRun < 8.0);                                       // linear would be ~4
}
