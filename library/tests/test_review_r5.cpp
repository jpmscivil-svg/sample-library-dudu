// Adversarial review R5 (of 5159b31): each test asserts the REQUIRED behaviour; a failure = defect.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "sd/Sha256.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "worker/WorkerHost.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <chrono>
#include <cstring>
#include <fstream>
#include <thread>
#ifndef _WIN32
#include <sched.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace scanfx;
#if defined(__linux__)
#include <malloc.h>
// N20 R6-08 (author): a forked child inherits the suite's freed-but-resident heap, which a measurement would reuse
// without its RSS growing (under-reporting). Return it to the OS and reset the high-water mark before measuring.
static void sldt_resetPeak()
{
    ::malloc_trim (0);
    if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
}
#else
static void sldt_resetPeak() {}
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct RW5 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW5 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    std::int64_t tagOn (const std::string& loc, int tag) { return ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE scope = 'location' AND key = ? AND tag_id = ?", { loc, (std::int64_t) tag }).value_or (-1); }
    std::string offerList()
    {
        std::vector<store::Row> pay; ud.db().query ("SELECT id, location, reason, payload FROM reattach_offers ORDER BY id", {}, pay);
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]) + "=" + std::get<std::string> (p[3]) + " ";
        return s;
    }
    std::string events()
    {
        std::vector<store::Row> ev; idx.db().query ("SELECT id || ' ' || kind || ' ' || coalesce(from_rel_path,'-') || '->' || rel_path || ' gen=' || generation || ' from_event=' || coalesce(from_event,'-') FROM index_events ORDER BY id", {}, ev);
        std::string s; for (auto& e : ev) s += std::get<std::string> (e[0]) + "; ";
        return s;
    }
};
} // namespace

// R5-02: 5159b31 disclosed L-R4-04 as "an edit made before the scanner has read a replaced file attaches to the old item
// and is OFFERED when the replacement is seen - never lost, never applied to the new file". That holds only when the old
// item vanished. If the old take was KEPT under another name (the usual "keep the old take, record a new one" flow), the
// replaced event is continued by a move and the owner's edit - made while auditioning the NEW take at z.wav (audition
// reads the file on disk) - is silently restored onto the OLD take (b.wav). Nothing is offered; the owner is not asked.
TEST (ReviewR5, EditOnNotYetReadReplacementIsSilentlyAppliedToTheKeptOldTake)
{
    RW5 W ("r5-02");
    const int n = 4;
    for (int i = 0; i < n; ++i) writeFile (W.base / "Src" / ("t" + std::to_string (i) + ".wav"), "OLD-TAKE-" + std::to_string (i));
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'old-take'), (2, 'new-take-keeper')", {}).ok);
    for (int i = 0; i < n; ++i) CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', ?)", { "src:t" + std::to_string (i) + ".wav" }).ok);
    // the owner keeps each old take as kept_tN.wav and records a new take at tN.wav
    for (int i = 0; i < n; ++i)
    {
        fsys::rename (W.base / "Src" / ("t" + std::to_string (i) + ".wav"), W.base / "Src" / ("kept_t" + std::to_string (i) + ".wav"));
        writeFile (W.base / "Src" / ("t" + std::to_string (i) + ".wav"), "NEW-TAKE-DIFFERENT-" + std::to_string (i));
    }
    scan::ScanOptions o; o.threads = 1; o.batchSize = 1;
    o.testPoint = [&] (const char* p) { if (std::strcmp (p, "after_batch") == 0) W.sc.cancel(); };
    const auto r1 = W.sc.scanRoot ("src", o); W.follow();
    std::string k, kept;                                     // a new take whose replacement the scanner has NOT yet seen
    for (int i = 0; i < n && k.empty(); ++i)
        if (W.idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE rel_path = ?", { "t" + std::to_string (i) + ".wav" }).value_or (-1) == 0)
        { k = "src:t" + std::to_string (i) + ".wav"; kept = "src:kept_t" + std::to_string (i) + ".wav"; }
    CHECK (! k.empty()); if (k.empty()) return;
    // the library still shows tN.wav as the old item; the owner auditions tN.wav (the new take on disk) and tags it
    // N20 (test adapted, disclosed): an edit within 20 ms of the new file's change time is counted as the departed item's
    // (slack for coarse file-system clocks: NTFS ~15.6 ms, Linux one tick). An owner's edit comes later than that; here
    // the synthetic sequence took 19 ms, so the test waits 50 ms before the edit.
    std::this_thread::sleep_for (std::chrono::milliseconds (50));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', ?)", { k }).ok);
    { std::vector<store::Row> le; W.ud.db().query ("SELECT location || ' ' || kind || ' ' || ref || ' at=' || at || ' del=' || deleted FROM location_edits", {}, le);
      std::string x; for (auto& r : le) x += std::get<std::string> (r[0]) + "; "; sldt::note ("edits_before_second_scan", x); }
    const auto r2 = W.scan(); W.follow();
    { std::vector<store::Row> ev; W.idx.db().query ("SELECT id || ' ' || kind || ' ' || rel_path || ' since=' || coalesce (new_since, 'null') FROM index_events", {}, ev);
      std::string x; for (auto& r : ev) x += std::get<std::string> (r[0]) + "; "; sldt::note ("events_since", x); }
    sldt::note ("events", W.events());
    sldt::note ("state", std::string ("first: ") + (r1.cancelled ? "cancelled" : "other") + "; edited " + k + " before its replacement was seen; second: "
                         + (r2.completed ? "completed" : "other") + " moved=" + std::to_string (r2.moved)
                         + "; owner's new-take tag on " + k + "(new take)=" + std::to_string (W.tagOn (k, 2)) + " on " + kept + "(old take)=" + std::to_string (W.tagOn (kept, 2))
                         + "; old-take tag on " + kept + "=" + std::to_string (W.tagOn (kept, 1)) + "; offers: " + W.offerList());
    CHECK (r2.completed);
    // N20 R6 (adapted, disclosed): tag 1 was also given after the last check, so it is uncertain too: it is OFFERED at
    // the moved old take (reason edited_since_last_check), not applied - nothing is lost, nothing is guessed
    // N20 R8 (adapted again, disclosed): uncertain rows are now offered where the owner made them (the location, i.e. the
    // new take); tag 1 is on the old take or offered - never lost
    CHECK (W.tagOn (kept, 1) == 1 || W.offerList().find (k + "/edited_since_last_check") != std::string::npos);
    // the edit made on the new take is never SILENTLY put on another file: it stays on the new take or is offered
    CHECK_EQ (W.tagOn (kept, 2), (std::int64_t) 0);
}

#ifndef _WIN32
// R5-01: identityChainProven + insideByIdentity/insideIdentity walk the ".." chain of the MOUNT tree. A bind mount of a
// folder INSIDE a source (Linux; the Windows GUID-path walk is not affected) has the mount point's parent above it, never
// the source root: the chain is complete, link-free and "proven" outside every saved root, and recover creates
// userdata.sqlite inside the source. Run in a private mount namespace of a child (no mount leaks to the host).
TEST (ReviewR5, RecoverThroughABindMountOfASourceSubfolderWritesIntoTheSource)
{
    const auto base = fsys::path (sldt::tempDir ("r5-01"));
    fsys::create_directories (base / "Lib" / "Sub"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "Mnt");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    const auto before = sourceFingerprint (base / "Lib");
    const auto backup = s8 (base / "Data" / backupRel), target = s8 (base / "Mnt" / "Restored");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        if (::mount ((base / "Lib" / "Sub").c_str(), (base / "Mnt").c_str(), nullptr, MS_BIND, nullptr) != 0) ::_exit (93);
        const bool proven = fs::identityChainProven (s8 (base / "Mnt"));
        const auto r = app::recoverInto (backup, target);
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "chainProven=%d %s %s %s", proven ? 1 : 0, r.ok ? "ok" : "refused", r.error.c_str(), r.detail.substr (0, 160).c_str()); std::fclose (f); }
        ::_exit (r.ok ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93)
    {   // N20 (disclosed): the CI runner is unprivileged and cannot create a mount namespace; the test is exercised as root
        // (local evidence), and skipped - not passed - where the bind mount cannot be set up
        sldt::skip ("cannot set up a private bind mount here (exit " + std::to_string (WEXITSTATUS (st)) + ": needs CAP_SYS_ADMIN)");
        return;
    }
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    std::error_code ec;
    const bool created = fsys::exists (base / "Lib" / "Sub" / "Restored" / "userdata.sqlite", ec);
    sldt::note ("recover_via_bind_mount", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " result: " + childOut
                                         + "; store created inside the source (Lib/Sub/Restored): " + (created ? "yes" : "no"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);        // refused (91..93 = the test could not set up the mount)
    CHECK (! created);
    CHECK (sourceFingerprint (base / "Lib") == before);
    fsys::remove_all (base / "Lib" / "Sub" / "Restored", ec);
}

// R5-03: backup verification now keeps the WHOLE restored database resident (SQLite :memory:, not bounded by the page
// cache) on top of the parsed JSON tree and the per-table Row copies, inside the diagnostic process. Measured in a
// forked child: peak (VmHWM) of one verification of a backup below diagnose's 64 MiB read cap vs the 800 MB UI budget.
namespace
{
long long statusKb (const char* key)
{
    std::ifstream f ("/proc/self/status"); std::string line; const std::string k (key);
    while (std::getline (f, line)) if (line.rfind (k, 0) == 0) return std::stoll (line.substr (k.size()));
    return -1;
}
}
TEST (ReviewR5, BackupVerificationPeakMemoryOfALargeValidBackup)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("N20 (disclosed): a Release measurement of a 200k-340k-location library; under ASan it takes many minutes and its memory figures are meaningless (the Release CI job runs it)");
    return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r5-03"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    std::string json;
    {
        store::UserData a; CHECK (a.open (reg, "a").ok);
        CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3')", {}).ok);
        // 200k located files, each with 3 tags and a favourite (location-scoped user data, as the scanner keys it)
        CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 199999)"
                            " INSERT INTO item_tags (tag_id, scope, key) SELECT t.id, 'location', 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav' FROM n, tags t;"
                            " WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 199999)"
                            " INSERT INTO location_user (location, favourite, protected, updated_at) SELECT 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav', 1, 0, 1700000000000 FROM n; COMMIT;").ok);
        CHECK (a.exportJson (json).ok);
    }
    sldt::note ("backup_bytes", std::to_string (json.size()) + " (diagnose reads backups up to 64 MiB)");
    CHECK (json.size() < (64u << 20));
    // one verification in a forked child: in memory (5159b31) or into an on-disk store (a6d33c7's way), for comparison
    auto measure = [&] (bool inMemory, long long& r0, long long& h1, long long& dbKb) -> bool
    {
        int pfd[2]; if (::pipe (pfd) != 0) return false;
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            ::close (pfd[0]);
            sldt_resetPeak();   // N20 R6-08: freed heap inherited from the suite returned to the OS, VmHWM reset
            const long long s0 = statusKb ("VmRSS:");
            long long db = -1; bool ok = false;
            {
                fs::RootRegistry vr; store::UserData u;
                const auto tmp = base / "verify-on-disk";
                fsys::create_directories (tmp);
                const bool opened = inMemory ? u.openInMemory().ok : (vr.add ("v", s8 (tmp), fs::RootKind::Data).ok && u.open (vr, "v").ok);
                if (opened && u.importJson (json).ok)
                {
                    ok = true;
                    const auto pc = u.db().scalarInt ("PRAGMA page_count").value_or (0), ps = u.db().scalarInt ("PRAGMA page_size").value_or (0);
                    db = (long long) (pc * ps / 1024);
                }
            }
            const long long hw = statusKb ("VmHWM:");
            char buf[256]; const int n = std::snprintf (buf, sizeof buf, "%d %lld %lld %lld", ok ? 1 : 0, s0, hw, db);
            ssize_t ig = ::write (pfd[1], buf, (size_t) n); (void) ig;
            ::_exit (0);
        }
        ::close (pfd[1]);
        char buf[256] = {}; ssize_t n = ::read (pfd[0], buf, sizeof buf - 1); (void) n; ::close (pfd[0]);
        int st = 0; ::waitpid (pid, &st, 0);
        int ok = 0; std::sscanf (buf, "%d %lld %lld %lld", &ok, &r0, &h1, &dbKb);
        return ok == 1;
    };
    long long mr0 = 0, mh1 = 0, mdb = 0, dr0 = 0, dh1 = 0, ddb = 0;
    const bool mok = measure (true, mr0, mh1, mdb), dok = measure (false, dr0, dh1, ddb);
    const long long memPeak = (mh1 - mr0) / 1024, diskPeak = (dh1 - dr0) / 1024;
    sldt::note ("verify_peak", std::string ("in-memory (5159b31): verified=") + (mok ? "yes" : "no") + " +" + std::to_string (memPeak) + " MB above start (DB "
                               + std::to_string (mdb / 1024) + " MB resident); on-disk (a6d33c7): verified=" + (dok ? "yes" : "no") + " +" + std::to_string (diskPeak)
                               + " MB; difference " + std::to_string (memPeak - diskPeak) + " MB. Start RSS " + std::to_string (mr0 / 1024) + " MB. UI budget 800 MB."
#if defined(__SANITIZE_ADDRESS__)
                               + " [ASan build: absolute numbers inflated]"
#endif
                               );
    CHECK (mok);
    CHECK (memPeak < 800);
}

// R5-05: deadIdle_ is capped at 16 on the claim that "after 16 later idle deaths the oldest parked object is certainly
// no longer in anyone's hands". Nothing enforces that: a get() pointer held across 17 idle deaths of the role's worker
// dangles. Contract probe (single thread, deterministic): ASan reports a use-after-free on the held pointer.
TEST (ReviewR5, ParkedDeadWorkerPointerIsFreedWhileStillHeld)
{
    World W ("r5-05");
    fs::SafeWriter sw (W.reg);
    worker::WorkerPool pool (SLD_TEST_WORKER_EXE, &sw, "data");
    std::string err;
    worker::Worker* held = pool.get ("scan", err);           // caller A takes the worker
    CHECK (held != nullptr); if (! held) return;
    const int heldPid = held->pid();
    ::kill (heldPid, SIGKILL);
    for (int i = 0; i < 400 && held->alive(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    int deaths = 0;
    for (int i = 0; i < 17; ++i)                             // other callers: each get() parks the dead one and spawns a fresh one
    {
        worker::Worker* w = pool.get ("scan", err);
        if (! w) break;
        ::kill (w->pid(), SIGKILL);
        for (int k = 0; k < 400 && w->alive(); ++k) std::this_thread::sleep_for (std::chrono::milliseconds (5));
        ++deaths;
    }
    worker::Worker* last = pool.get ("scan", err); (void) last;
    sldt::note ("deaths", std::to_string (deaths) + " later idle deaths while caller A still holds its pointer (pid " + std::to_string (heldPid) + ")");
    const int pidAgain = held->pid();                        // heap-use-after-free under ASan if the object was erased
    CHECK_EQ (pidAgain, heldPid);
}
#endif

// R5-06: a legitimate recovery into a NEW folder given with a trailing separator ("...\Restored\" - what shell
// completion produces) is refused as "inside a saved root": parent_path() of "X/Restored/" is "X/Restored" itself, which
// does not exist yet, so identityChainProven fails and the message blames a saved root that is nowhere near.
TEST (ReviewR5, RecoverIntoANewFolderWithTrailingSeparatorIsRefused)
{
    const auto base = fsys::path (sldt::tempDir ("r5-06"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    fsys::create_directories (base / "Elsewhere");
    const auto r = app::recoverInto (s8 (base / "Data" / backupRel), s8 (base / "Elsewhere" / "Restored") + "/");
    sldt::note ("recover_trailing_separator", r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 200));
    CHECK (r.ok);
}

#ifndef _WIN32
// R5-07 (context for R5-03, predates 5159b31): the in-session backup (AppModel::backup -> exportJson) builds the whole
// backup as a JSON tree in the UI process. Peak of one export of the same 200k-location user data, in a forked child.
TEST (ReviewR5, BackupExportPeakMemoryOfALargeLibrary)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("N20 (disclosed): a Release measurement of a 200k-340k-location library; under ASan it takes many minutes and its memory figures are meaningless (the Release CI job runs it)");
    return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r5-07"));
    fsys::create_directories (base / "A");
    {
        fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
        store::UserData a; CHECK (a.open (reg, "a").ok);
        CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3')", {}).ok);
        CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 199999)"
                            " INSERT INTO item_tags (tag_id, scope, key) SELECT t.id, 'location', 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav' FROM n, tags t;"
                            " WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 199999)"
                            " INSERT INTO location_user (location, favourite, protected, updated_at) SELECT 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav', 1, 0, 1700000000000 FROM n; COMMIT;").ok);
    }
    int pfd[2]; CHECK (::pipe (pfd) == 0);
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close (pfd[0]);
        sldt_resetPeak();   // N20 R6-08: freed heap inherited from the suite returned to the OS, VmHWM reset
            const long long s0 = statusKb ("VmRSS:");
        std::size_t bytes = 0; bool ok = false;
        {
            fs::RootRegistry reg; store::UserData a; std::string json;
            ok = reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok && a.open (reg, "a").ok && a.exportJson (json).ok;
            bytes = json.size();
        }
        const long long hw = statusKb ("VmHWM:");
        char buf[256]; const int n = std::snprintf (buf, sizeof buf, "%d %lld %lld %zu", ok ? 1 : 0, s0, hw, bytes);
        ssize_t ig = ::write (pfd[1], buf, (size_t) n); (void) ig;
        ::_exit (0);
    }
    ::close (pfd[1]);
    char buf[256] = {}; ssize_t n = ::read (pfd[0], buf, sizeof buf - 1); (void) n; ::close (pfd[0]);
    int st = 0; ::waitpid (pid, &st, 0);
    int ok = 0; long long s0 = 0, hw = 0; std::size_t bytes = 0;
    std::sscanf (buf, "%d %lld %lld %zu", &ok, &s0, &hw, &bytes);
    sldt::note ("export_peak", std::string ("exported=") + (ok ? "yes" : "no") + " " + std::to_string (bytes) + " bytes; +" + std::to_string ((hw - s0) / 1024)
                               + " MB above start (start " + std::to_string (s0 / 1024) + " MB). UI budget 800 MB."
#if defined(__SANITIZE_ADDRESS__)
                               + " [ASan build: absolute numbers inflated]"
#endif
                               );
    CHECK (ok == 1);
    CHECK ((hw - s0) / 1024 < 800);
}
#endif

// R5-08 (predates 5159b31): the app writes backups of any size (exportJson / writeBackup have no cap), but diagnose and
// recover read at most 64 MiB (readSmall) - RestoreLimits allows 512 MiB. A larger valid backup is reported
// "unreadable" by diagnose and refused by recover: the owner's backups silently stop being recoverable.
TEST (ReviewR5, ValidBackupAbove64MiBCannotBeRecovered)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("N20 (disclosed): a Release measurement of a 200k-340k-location library; under ASan it takes many minutes and its memory figures are meaningless (the Release CI job runs it)");
    return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r5-08"));
    fsys::create_directories (base / "A");
    std::string json;
    {
        fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
        store::UserData a; CHECK (a.open (reg, "a").ok);
        CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3')", {}).ok);
        CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 339999)"
                            " INSERT INTO item_tags (tag_id, scope, key) SELECT t.id, 'location', 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav' FROM n, tags t;"
                            " WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 339999)"
                            " INSERT INTO location_user (location, favourite, protected, updated_at) SELECT 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav', 1, 0, 1700000000000 FROM n; COMMIT;").ok);
        CHECK (a.exportJson (json).ok);
    }
    { std::ofstream f (base / "big-backup.json", std::ios::binary); f << json; }
    const auto r = app::recoverInto (s8 (base / "big-backup.json"), s8 (base / "Restored"));
    sldt::note ("recover_large", std::to_string (json.size()) + " bytes (RestoreLimits.maxBytes " + std::to_string (store::RestoreLimits {}.maxBytes) + "): "
                                 + (r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 120)));
    CHECK (json.size() > (64u << 20));
    CHECK (r.ok);
}

// N20 R5-07 (author): the streamed export must be byte-for-byte what the former tree writer produced - otherwise backups
// written before this change (whose manifest is the SHA-256 of mj::write of each table node) would no longer verify.
// The manifest of a streamed export is recomputed here the old way: parse, mj::write each table node, hash.
TEST (ReviewR5, StreamedExportDigestsEqualTheTreeWritersDigests)
{
    const auto base = fsys::path (sldt::tempDir ("r5-stream"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'quote\" back\\\\slash'), (2, 'ünï cödé \t tab')", {}).ok);
    CHECK (a.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:a b/ç.wav', 1, 0, 1700000000123)", {}).ok);
    CHECK (a.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a b/ç.wav'), (2, 'pcm', 'pcm-x')", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    mj::Value v; std::string e; CHECK (mj::parse (json, v, e));
    CHECK_EQ (mj::write (v), json);                                         // the whole document: identical bytes
    int checked = 0;
    for (auto& kv : v.get ("tables").o)
    {
        const auto text = mj::write (kv.second);
        sd::Sha256 h; h.update (text.data(), text.size());
        CHECK_EQ (h.finishHex(), v.get ("manifest").get (kv.first).s);
        ++checked;
    }
    CHECK (checked >= 13);
    store::UserData b; CHECK (b.open (reg, "a", "copy.sqlite").ok); CHECK (b.importJson (json).ok);
}
