// Adversarial review R19 (of 69838a6): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "sqlite3.h"
#include <chrono>
#include <cstdlib>
#include <thread>
#include <atomic>
#include "worker/WorkerHost.h"
#ifndef _WIN32
#include <fcntl.h>
#endif
#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct RW19 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW19 (const std::string& tag) : World (tag)
    {
        fsys::create_directories (base / "SrcB");
        CHECK (reg.add ("srcb", s8 (base / "SrcB"), fs::RootKind::Source).ok);
        CHECK (ud.open (reg, "data").ok);
    }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64 }); }
    scan::FollowReport follow() { scan::FollowReport f; const auto r = scan::applyIndexEvents (ud, idx, f); CHECK (r.ok); if (! r.ok) sldt::note ("follow_error", r.message); return f; }
    std::string userRow (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT favourite, protected FROM location_user WHERE location = ?", { loc }, r);
        if (r.empty()) return "(none)";
        return "fav=" + std::to_string (std::get<std::int64_t> (r[0][0])) + " prot=" + std::to_string (std::get<std::int64_t> (r[0][1]));
    }
    std::string offerList()
    {
        std::vector<store::Row> pay; ud.db().query ("SELECT id, location, reason, payload FROM reattach_offers ORDER BY id", {}, pay);
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]) + "=" + std::get<std::string> (p[3]) + " ";
        return s.empty() ? "(none)" : s;
    }
    std::string events()
    {
        std::vector<store::Row> ev; idx.db().query ("SELECT id, kind, root_id, rel_path, from_root_id, from_rel_path, scan_root, generation FROM index_events ORDER BY id", {}, ev);
        auto t = [] (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::holds_alternative<std::int64_t> (v) ? std::to_string (std::get<std::int64_t> (v)) : std::string ("NULL"); };
        std::string s; for (auto& e : ev) { for (auto& v : e) s += t (v) + ","; s += " | "; }
        return s;
    }
};
} // namespace

// R19-01: applyIndexEvents processes a chunk by KIND (all 'replaced' first, then 'ambiguous', then all 'moved'), not in
// event order. A chunk holds every event since the last apply - in the shell that is one whole indexing pass over ALL
// source roots (Main.cpp applies once, after every root's scan). A move INTO a location can be recorded by an earlier
// root's scan of the pass (the move pairing at completion takes candidate targets from ANY root: `xs` is not limited to
// the scanned root) and the REPLACEMENT of that same location by the later root's scan of the same pass. Applied out
// of order, the replaced step finds nothing at the location yet (no offer), and the move then restores the moved
// item's data onto the location - which by then holds a DIFFERENT file. The old item's favourite/protected/tags are
// silently attached to the replacement (hard property 2), with no offer anywhere.
// Sequence (two source roots, registration order A then B, as the shell scans them):
//   pass N: A scanned (p.wav present) -> the owner moves A/p.wav to B/z.wav -> B scanned (z.wav new candidate). Applied.
//   the owner replaces B/z.wav with another take.
//   pass N+1: A scanned: p.wav missing, paired with the indexed candidate B:z.wav -> 'moved A:p -> B:z';
//             B scanned: z.wav now holds another file -> 'replaced B:z'. Applied once, after both.
// Required: the departed item's data is never silently on the replacement - it is offered (or kept off z.wav).
TEST (ReviewR19, MoveAndReplacementInOnePassAttachOldDataToTheReplacementSilently)
{
    RW19 W ("r19-01");
    writeFile (W.base / "Src" / "p.wav", "P-TAKE-ORIGINAL-BYTES");
    CHECK (W.scan ("src").completed); CHECK (W.scan ("srcb").completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:p.wav', 1, 1, 1)", {}).ok);   // owner: favourite + protected
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
    // pass N
    CHECK (W.scan ("src").completed);
    fsys::rename (W.base / "Src" / "p.wav", W.base / "SrcB" / "z.wav");                 // moved while the pass runs (between A and B)
    CHECK (W.scan ("srcb").completed);
    W.follow();
    // the owner replaces z.wav with another take (a new file under the same name)
    fsys::remove (W.base / "SrcB" / "z.wav");
    writeFile (W.base / "SrcB" / "z.wav", "A-COMPLETELY-DIFFERENT-TAKE");
    // pass N+1
    CHECK (W.scan ("src").completed);
    CHECK (W.scan ("srcb").completed);
    W.follow();
    sldt::note ("events", W.events());
    sldt::note ("user_at_z", W.userRow ("srcb:z.wav"));
    sldt::note ("user_at_p", W.userRow ("src:p.wav"));
    sldt::note ("offers", W.offerList());
    CHECK_EQ (W.userRow ("srcb:z.wav"), std::string ("(none)"));                        // never silently on the replacement
    CHECK (W.offerList().find ("srcb:z.wav/replaced") != std::string::npos);            // offered there instead
}

// R19-02: a kill (crash, power loss, task-manager "End task") in the middle of the app's OWN user-data write transaction
// locks the owner out at every start, and the read-only diagnostic then steers the owner to a LOSSY restore. L0b made
// such transactions large and long: applyIndexEvents applies up to 2000 events (each with its location data) in one
// transaction, so SQLite spills dirty pages into the WAL as uncommitted frames long before COMMIT. After a kill there,
// SQLite's own recovery yields exactly the last committed state (nothing lost) - but the bootstrap snapshot refuses any
// WAL that does not END with a verified commit ("wal_unverifiable"), on every start; --diagnose reports the user data
// "unreadable" and advises "--recover <newest verified backup>", which drops every change made since that backup,
// although the stores are intact and the lossless way out exists (let SQLite recover the uncommitted tail).
// (ADV16.G3_CrashMidTransactionIsRefusedForeverAlthoughSqliteRecovers recorded the refusal at G1a with a hand-made
// spill; this test kills the product's own apply transaction and checks the advice, which that test did not.)
// Required: after a kill mid-transaction the app starts with the committed user data, and the diagnostic never advises
// a restore that would lose committed data.
#ifndef _WIN32
namespace
{
int (*prevR19Child) (int, char**) = nullptr;
int r19Child (int argc, char** argv)
{
    if (argc >= 4 && std::string (argv[2]) == "r19-kill-mid-apply")
    {
        const fsys::path base (argv[3]);
        fs::RootRegistry reg;
        if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) return 2;
        store::UserData ud; store::Index idx;
        if (! ud.open (reg, "data").ok || ! idx.open (reg, "data").ok) return 3;
        static int changes = 0;
        sqlite3_update_hook (ud.db().raw(), [] (void*, int, const char*, const char*, sqlite3_int64)
        {   // well into the apply transaction (after its dirty pages spilled to the WAL): the process is killed
            if (++changes == 60000) ::raise (SIGKILL);
        }, nullptr);
        scan::FollowReport f; (void) scan::applyIndexEvents (ud, idx, f);
        std::fprintf (stderr, "R19-CHILD: apply finished without the kill point (changes=%d)\n", changes);
        return 4;
    }
    if (argc >= 3 && std::string (argv[2]) == "r19-close-while-reading")
    {   // R19-04: workers destroyed while their reader thread is still draining frames; another thread opens pipes
        std::atomic<bool> stop { false }; std::atomic<long> stolen { 0 }, probes { 0 };
        std::thread thief ([&]
        {
            while (! stop.load())
            {
                int p[2]; if (::pipe2 (p, O_NONBLOCK | O_CLOEXEC) != 0) continue;
                const char tag[4] = { 'R', '1', '9', '!' };
                char back[4] = {};
                if (::write (p[1], tag, 4) == 4)
                {
                    for (int i = 0; i < 200; ++i) std::this_thread::yield();      // a window for a stale reader
                    ++probes;
                    if (::read (p[0], back, 4) != 4) ++stolen;                   // our own bytes were read by someone else
                }
                ::close (p[0]); ::close (p[1]);
            }
        });
        for (int i = 0; i < 300; ++i)
        {
            std::string err;
            worker::WorkerLimits lim; lim.maxStaleFrames = 2000;
            auto w = worker::Worker::spawn (SLD_TEST_WORKER_EXE, "scan", lim, "", err);
            if (! w) continue;
            mj::Value q = mj::Value::object(); q.set ("op", mj::Value::string ("test_flood_stale"));
            std::int64_t pid = 0; (void) w->post (q, pid);  // the worker floods frames; the reader thread is busy reading them
            std::this_thread::sleep_for (std::chrono::milliseconds (2));
            w.reset();                                      // ~Worker: kill, close the read end, THEN join the reader
        }
        stop.store (true); thief.join();
        std::fprintf (stderr, "R19-CHILD: probes=%ld stolen=%ld\n", probes.load(), stolen.load());
        return stolen.load() == 0 ? 0 : 5;
    }
    return prevR19Child ? prevR19Child (argc, argv) : 64;
}
struct InstallR19Child { InstallR19Child() { prevR19Child = sldt::childEntry; sldt::childEntry = &r19Child; } } installR19Child;
} // namespace
#endif

TEST (ReviewR19, KillMidApplyTransactionLocksTheOwnerOutAndDiagnoseAdvisesALossyRestore)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r19-02"));
    const auto src = base / "Samples"; writeFile (src / "kick.wav", "USER SAMPLE kick");
    std::string srcId;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (src)).ok);
        for (auto& r : m.roots()) if (r.kind == "source") srcId = r.id;
        std::string be; CHECK (! m.backup (be).empty());                                     // an earlier backup (before the owner's work below)
        auto& u = m.userData().db();
        CHECK (u.exec ("BEGIN").ok);
        for (int t = 1; t <= 30; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
        for (int i = 0; i < 2000; ++i)
        {
            const std::string loc = srcId + ":f" + std::to_string (i) + ".wav";
            u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
            for (int t = 1; t <= 30; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
        }
        CHECK (u.exec ("COMMIT").ok);                                                         // the owner's work: committed
    }
    {   // 2000 replaced events waiting to be applied (as a scan leaves them)
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        CHECK (idx.db().exec ("BEGIN").ok);
        for (int i = 0; i < 2000; ++i)
            idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, old_content_hash, new_content_hash, generation, at, scan_root, old_checked_at) VALUES ('replaced', ?, ?, 'old', 'new', 1, 1, ?, 0)",
                          { srcId, "f" + std::to_string (i) + ".wav", srcId });
        CHECK (idx.db().exec ("COMMIT").ok);
    }
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r19-kill-mid-apply \"" + s8 (base) + "\" 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    sldt::note ("child_exit", std::to_string (rc));
    { std::ifstream f (log); std::string l, all; while (std::getline (f, l)) all += l + " | "; sldt::note ("child_stderr", all.empty() ? "(none)" : all); }
    std::error_code ec;
    sldt::note ("wal_bytes_after_kill", std::to_string ((long long) fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec)));
    {   // what SQLite itself recovers (a copy): the committed state, complete
        fsys::create_directories (base / "Sq"); for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal" }) fsys::copy_file (base / "Data" / f, base / "Sq" / f, ec);
        sqlite3* db = nullptr; std::string n = "?";
        if (sqlite3_open_v2 (s8 (base / "Sq" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
        { sqlite3_stmt* st = nullptr; if (sqlite3_prepare_v2 (db, "SELECT (SELECT count(*) FROM location_user) || '/' || (SELECT count(*) FROM item_tags)", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) n = (const char*) sqlite3_column_text (st, 0); sqlite3_finalize (st); }
        sqlite3_close (db);
        sldt::note ("sqlite_recovers_location_rows_and_tags", n);
    }
    const auto diag = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : diag.advice) adv += a + " || ";
    sldt::note ("diagnose_advice", adv);
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("open", opened ? std::string ("opened") : "refused: " + err);
    CHECK (opened);                                                                           // committed data, not locked out
    CHECK (adv.find ("--recover") == std::string::npos);                                     // never steered to a lossy restore
#else
    sldt::skip ("POSIX child fixture");
#endif
}

// R19-03: N20 R16-03 claims "identities that followLink entries resolve stay protected for the session, so removing the
// link releases nothing". That holds only where the resolution happens on the REAL registry (addOfflineLink, add,
// isProtected). revalidate() - the check run before EVERY write - re-adds every root into a temporary `fresh` registry
// whose seen_ is a COPY (`fresh.seen_ = seen_`); writableClearOfOffline records what the saved path resolves to into
// that copy, which is discarded on return. When a saved source path starts to lead to a folder mid-session (the owner
// re-creates the junction at the old source path to where the library now is), revalidate refuses the export root
// inside it - but the identity is never remembered: once the link is removed again, writes into that folder resume.
// Required (the R16-03 rule): a folder the saved source path led to this session stays protected after the link goes.
#ifndef _WIN32
TEST (ReviewR19, FolderASavedPathLedToIsForgottenWhenOnlyRevalidateResolvedIt)
{
    const auto base = fsys::path (sldt::tempDir ("r19-03"));
    fsys::create_directories (base / "Data"); fsys::create_directories (base / "Y" / "Exp");
    writeFile (base / "Y" / "kick.wav", "USER SAMPLE (the library, now at Y)");
    const auto P = base / "OldSamples";                                               // the saved source path: gone at start
    fs::RootRegistry reg;
    CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    CHECK (reg.addOfflineLink ("src-follow", s8 (P), fs::RootKind::Source).ok);
    CHECK (reg.add ("exp", s8 (base / "Y" / "Exp"), fs::RootKind::Export).ok);         // saved export root (allowed: P leads nowhere)
    fs::SafeWriter w (reg);
    const std::vector<std::uint8_t> bytes { 'x' };
    CHECK (w.createNew ("exp", "a.txt", bytes).status.ok);
    fsys::create_directory_symlink (base / "Y", P);                                   // the owner points the old source path at the library
    const auto during = w.createNew ("exp", "b.txt", bytes);
    sldt::note ("write_while_linked", during.status.ok ? std::string ("written") : during.status.error + " " + during.status.detail);
    CHECK (! during.status.ok);                                                        // refused: Y is where the saved source leads
    fsys::remove (P);                                                                  // ... and removes the link again
    const auto after = w.createNew ("exp", "c.txt", bytes);
    sldt::note ("write_after_link_removed", after.status.ok ? std::string ("written into the library") : after.status.error + " " + after.status.detail);
    std::error_code ec;
    sldt::note ("library_now", std::to_string (fsys::exists (base / "Y" / "Exp" / "c.txt", ec)) + " (c.txt inside Y)");
    CHECK (! after.status.ok);                                                         // REQUIRED: still refused (R16-03)
}
#endif

// R19-04: Worker::~Worker (WorkerHost.cpp:305-310, POSIX) kills the child and then CLOSES fromChild_ (and toChild_)
// BEFORE joining the reader thread. The reader keeps calling read(fromChild_) while it drains frames still buffered in
// the pipe (a killed worker's last output stays readable), so it can read() a descriptor number that this thread has
// just closed and that another thread has already re-used (a new worker's pipe, a store file, a directory handle of a
// walk): a file-descriptor use-after-close. ThreadSanitizer reports it in the product path exercised by R18's own test
// (WorkerPool::lease/retire on the audition thread while the UI thread changes roots): on 69838a6 the R18 test still
// FAILS under TSan - "data race WorkerHost.cpp:308 in Worker::~Worker()" and the fd re-used by RootRegistry::add's
// ancestorIdentities (SafeWriter.cpp:1337). Consequence when it hits: bytes are stolen from whatever now owns that
// number (e.g. a fresh worker's reply frames -> a protocol error/timeout charged to a valid file).
// The child destroys flooding workers while another thread creates pipes and checks that its own bytes are still
// there. Required: no stolen bytes (and, under TSan, no report).
TEST (ReviewR19, WorkerDestructorClosesThePipeWhileItsReaderStillReadsIt)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r19-04"));
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r19-close-while-reading 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    std::string summary; { std::ifstream f (log); std::string l; while (std::getline (f, l)) if (l.find ("R19-CHILD:") != std::string::npos || l.find ("SUMMARY:") != std::string::npos) summary += l + " | "; }
    sldt::note ("child_exit", std::to_string (rc));
    sldt::note ("child_summary", summary.empty() ? std::string ("(none)") : summary);
    CHECK (rc == 0);
    CHECK (summary.find ("ThreadSanitizer") == std::string::npos);
#else
    sldt::skip ("POSIX child fixture");
#endif
}

// R19-05: --diagnose calls a library whose index.sqlite is simply ABSENT "index_needs_attention" - "the app will not
// repair it automatically ... keep this folder and ask for help rebuilding the index" - although AppModel::open starts
// normally on that folder and creates an empty index (a rescan rebuilds it). The state is reached by an ordinary event:
// a first start that was refused after the user-data store was created (seen in this round's full suite: the author's
// N19.E_CompetingFirstTimeOpensFromTwoProcesses failed with "none=1" - both competing first starts refused - and the
// folder they left, userdata v7 intact and no index, diagnosed unhealthy). The owner is told to seek help for a state
// that needs nothing. Required: a folder the app opens as it is (intact user data, index merely absent) is not
// reported as needing help - healthy, or at most a note that the index will be rebuilt by indexing.
TEST (ReviewR19, DiagnoseSendsTheOwnerForHelpWhenTheIndexIsMerelyAbsent)
{
    const auto base = fsys::path (sldt::tempDir ("r19-05"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    std::error_code ec;
    for (const char* f : { "index.sqlite", "index.sqlite-wal", "index.sqlite-shm" }) fsys::remove (base / "Data" / f, ec);   // as left by a refused first start
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    sldt::note ("diagnose_state", d.json.substr (d.json.find ("\"state\":\"", d.json.find ("\"saved_roots_not_used\""))));
    sldt::note ("diagnose_advice", adv);
    bool opens = false;
    { fsys::copy (base / "Data", base / "Copy", fsys::copy_options::recursive, ec); app::AppModel m; std::string err; opens = m.open (s8 (base / "Copy"), SLD_TEST_WORKER_EXE, err); sldt::note ("app_on_a_copy", opens ? std::string ("opened") : err); }
    CHECK (opens);
    CHECK (d.healthy || adv.find ("ask for help") == std::string::npos);
}
