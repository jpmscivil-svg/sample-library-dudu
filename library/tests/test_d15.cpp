// WO-L-D15 (spec v1.6): one session from the very first write - the first-start lock. Two starts on the same data folder
// are serialised by a data-folder lock taken before anything is written into the folder; a first start creates
// userdata.sqlite empty and takes StoreLock on it before any store write; the data-folder lock is held for the whole
// session. Every child below is a separate process ("<selfExe> --child d15-start ..."): the product's test seams
// (AppModel::testOpLog, AppModel::testStartPause, DataFolderLock::testForceCreateFailure; all inert unless set) record
// each child's operations in order and pause it at named points. Nobody lists the data folder to judge the order.
//
// Environment (the J-W / J-L plans; defaults keep the ordinary suite short):
//   SLD_D15_C1_ROUNDS  rounds per C1 test run (default 8: rounds 1-4 missing folder, 5-8 existing empty folder)
//   SLD_D15_C2_ROUNDS  rounds per C2a / C2b / C2c check (default 2; the J-W plan uses 10)
//   SLD_D15_LOAD=1     CPU load (one busy thread per core) while C1 runs
#include "ScanFixtures.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "store/Db.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace scanfx;
namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
const char* kInUse = "user data in use by another instance";
const char* kLockFileMsg = "lock file (library-session.lock) in the data folder cannot be opened";
const char* kN17Msg = "user data unreadable: database_missing";
const char* kUnwritableMsg = "user data: sidecar_create_failed-wal";

int envInt (const char* name, int dflt)
{
    const char* v = std::getenv (name);
    if (! v || ! *v) return dflt;
    const int n = std::atoi (v);
    return n > 0 ? n : dflt;
}
std::string readAll (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
std::vector<std::string> lines (const fsys::path& p)
{
    std::vector<std::string> v; std::ifstream f (p); std::string l;
    while (std::getline (f, l)) if (! l.empty()) v.push_back (l);
    return v;
}
bool waitFor (const fsys::path& p, int ms)
{
    for (int i = 0; i < ms / 5; ++i) { std::error_code ec; if (fsys::exists (p, ec)) return true; std::this_thread::sleep_for (std::chrono::milliseconds (5)); }
    std::error_code ec; return fsys::exists (p, ec);
}
void touch (const fsys::path& p, const std::string& text = "x")
{
    const auto tmp = p.string() + ".tmp";
    { std::ofstream f (tmp, std::ios::binary); f << text; }
    std::error_code ec; fsys::rename (tmp, p, ec);              // appears complete
}
std::string join (const std::vector<std::string>& v) { std::string s; for (auto& x : v) s += (s.empty() ? "" : ",") + x; return s; }

// ---- child process side
int d15Child (int argc, char** argv);
int (*prevD15Child) (int, char**) = nullptr;
struct InstallD15Child { InstallD15Child() { prevD15Child = sldt::childEntry; sldt::childEntry = &d15Child; } } installD15Child;

// d15-start <data> <ctl> <name> [go] [pause:<point>]... [force-create-fail]
//   writes <ctl>/<name>.ops (one operation per line, in order) and <ctl>/<name>.result ("opened" or "refused: ...");
//   at a pause point writes <ctl>/<name>.at-<point> and waits for <ctl>/<name>.go-<point>; an opened session writes
//   <ctl>/<name>.live and is held until <ctl>/<name>.release (or <ctl>/release) exists (bounded).
// d15-probe <data> <out>: the lock probe - tries the data-folder lock fail-immediately; writes held / in_use / other
int d15Child (int argc, char** argv)
{
    if (argc >= 5 && std::string (argv[2]) == "d15-probe")
    {
        auto r = store::DataFolderLock::acquire (argv[3]);
        const char* o = r.outcome == store::DataFolderLock::Outcome::Held ? "held" : r.outcome == store::DataFolderLock::Outcome::InUse ? "in_use" : "other";
        touch (argv[4], std::string (o) + " " + r.detail);
        return 0;
    }
    if (argc >= 6 && std::string (argv[2]) == "d15-start")
    {
        const std::string data = argv[3]; const fsys::path ctl (argv[4]); const std::string name = argv[5];
        bool waitGo = false; std::vector<std::string> pauses;
        for (int i = 6; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (a == "go") waitGo = true;
            else if (a.rfind ("pause:", 0) == 0) pauses.push_back (a.substr (6));
            else if (a == "force-create-fail") store::DataFolderLock::testForceCreateFailure = true;
            else if (a.rfind ("crash-at:", 0) == 0) pauses.push_back ("crash:" + a.substr (9));
            else if (a.rfind ("crash-op:", 0) == 0) pauses.push_back ("crashop:" + a.substr (9));
        }
        auto ops = std::make_shared<std::ofstream> (ctl / (name + ".ops"), std::ios::binary | std::ios::app);
        const std::string crashOp = [&] { for (auto& p : pauses) if (p.rfind ("crashop:", 0) == 0) return p.substr (8); return std::string(); }();
        app::AppModel::testOpLog = [ops, crashOp] (const char* what)
        {
            *ops << what << "\n"; ops->flush();
            if (! crashOp.empty() && crashOp == what) { *ops << "crash_" << what << "\n"; ops->flush(); std::_Exit (3); }   // a crash right after it
        };
        store::Db::testWriteLog = app::AppModel::testOpLog;          // store writes are logged where they happen (Db::open)
        app::AppModel::testStartPause = [&] (const char* point)
        {
            if (std::find (pauses.begin(), pauses.end(), "crash:" + std::string (point)) != pauses.end())
            { *ops << "crash_" << point << "\n"; ops->flush(); std::_Exit (3); }   // a crash at this point: no cleanup at all
            if (std::find (pauses.begin(), pauses.end(), std::string (point)) == pauses.end()) return;
            touch (ctl / (name + ".at-" + point));
            waitFor (ctl / (name + ".go-" + point), 120000);
        };
        if (waitGo) waitFor (ctl / "go", 30000);
        app::AppModel m; std::string err;
        if (! m.open (data, kExe, err)) { touch (ctl / (name + ".result"), "refused: " + err); return 10; }
        touch (ctl / (name + ".result"), "opened");
        touch (ctl / (name + ".live"));
        for (int i = 0; i < 24000; ++i)
        {
            std::error_code ec;
            if (fsys::exists (ctl / (name + ".release"), ec) || fsys::exists (ctl / "release", ec)) break;
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        const bool closed = m.close();
        touch (ctl / (name + ".closed"), closed ? "closed" : "close incomplete");
        return closed ? 0 : 11;
    }
    return prevD15Child ? prevD15Child (argc, argv) : 64;
}

// ---- parent side
std::string childCmd (const std::vector<std::string>& args)
{
    std::string cmd = "\"" + sldt::selfExe + "\" --child";
    for (auto& a : args) cmd += " \"" + a + "\"";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#else
    cmd += " 2>/dev/null";
#endif
    return cmd;
}
struct Child
{
    std::thread t; int rc = -1;
    void start (const std::vector<std::string>& args) { const auto cmd = childCmd (args); t = std::thread ([this, cmd] { rc = std::system (cmd.c_str()); }); }
    void join() { if (t.joinable()) t.join(); }
    ~Child() { join(); }
};
std::string probe (const fsys::path& data, const fsys::path& out)
{
    const int rc = std::system (childCmd ({ "d15-probe", s8 (data), s8 (out) }).c_str());
    (void) rc;
    const auto s = readAll (out);
    return s.substr (0, s.find (' '));
}
// a short in-process session on the folder afterwards: the library is healthy and opens (and closes) normally
bool healthyAfter (const fsys::path& data)
{
    const auto d = app::diagnose (s8 (data));
    if (! d.healthy) { sldt::note ("unhealthy", d.json.substr (0, 300)); return false; }
    app::AppModel m; std::string err;
    if (! m.open (s8 (data), kExe, err)) { sldt::note ("reopen_refused", err); return false; }
    return m.close();
}
size_t indexOf (const std::vector<std::string>& ops, const std::string& op)
{
    for (size_t i = 0; i < ops.size(); ++i) if (ops[i] == op) return i;
    return std::string::npos;
}
// C1 prefix rule: up to and including the first data-folder lock RESULT only folder creation, the artefact and the lock attempt
// (db_absent / db_observed: the existence check of userdata.sqlite, metadata only - observer ruling 13:05Z, D26; a
// start that finds no artefact must know whether a store exists before it may create one; artefact_replaced: the POSIX
// re-check that the path still names the locked file). The lock result must follow a lock attempt directly.
bool prefixOk (const std::vector<std::string>& ops)
{
    for (size_t i = 0; i < ops.size(); ++i)
    {
        const auto& o = ops[i];
        if (o == "data_lock_held" || o == "data_lock_refused") return i > 0 && (ops[i - 1] == "data_lock_attempt");
        if (o != "create_folder" && o != "artefact_open" && o != "artefact_absent" && o != "artefact_create" && o != "db_absent"
            && o != "db_observed" && o != "data_lock_attempt" && o != "artefact_replaced") return false;
    }
    return false;                                        // no lock result at all
}
// C1-order: every store write comes after this child holds BOTH the data-folder lock and StoreLock (whatever the outcome);
// creating the empty database file (to take StoreLock on it) comes after the data-folder lock
// store_write is logged by Db::open itself, right before its first write, for every writable open in the process
bool writeOrderOk (const std::vector<std::string>& ops)
{
    bool folder = false, store = false;
    for (auto& o : ops)
    {
        if (o == "data_lock_held") folder = true;
        else if (o == "store_lock_held") store = true;
        else if (o == "store_write" && ! (folder && store)) return false;
        else if ((o == "store_file_create" || o == "first_start_mark") && ! folder) return false;
    }
    return true;
}
// a session that opened must have written its stores (a trace without writes would make C1-order vacuous)
bool wroteStores (const std::vector<std::string>& ops) { return std::count (ops.begin(), ops.end(), std::string ("store_write")) >= 2; }
bool loserTraceOk (const std::vector<std::string>& ops) { return ! ops.empty() && ops.back() == "data_lock_refused" && indexOf (ops, "data_lock_refused") == ops.size() - 1; }

struct Load
{
    std::atomic<bool> stop { false }; std::vector<std::thread> t;
    explicit Load (bool on) { if (on) for (unsigned i = 0; i < std::max (1u, std::thread::hardware_concurrency()); ++i) t.emplace_back ([this] { volatile unsigned long x = 0; while (! stop.load()) ++x; }); }
    ~Load() { stop = true; for (auto& x : t) x.join(); }
};

// can this process actually be kept from creating files by permissions? (not as root on POSIX)
bool permissionsEnforced (const fsys::path& dir);
void makeReadOnly (const fsys::path& dir, bool ro)
{
#ifdef _WIN32
    const std::string cmd = ro ? "icacls \"" + s8 (dir) + "\" /deny *S-1-1-0:(WD,AD) >NUL 2>&1" : "icacls \"" + s8 (dir) + "\" /remove:d *S-1-1-0 >NUL 2>&1";
    const int rc = std::system (("\"" + cmd + "\"").c_str()); (void) rc;
#else
    std::error_code ec;
    fsys::permissions (dir, ro ? (fsys::perms::owner_read | fsys::perms::owner_exec | fsys::perms::group_read | fsys::perms::group_exec | fsys::perms::others_read | fsys::perms::others_exec)
                               : fsys::perms::owner_all | fsys::perms::group_read | fsys::perms::group_exec | fsys::perms::others_read | fsys::perms::others_exec, ec);
#endif
}
bool permissionsEnforced (const fsys::path& dir)
{
    const auto t = dir / "probe-ro-check";
    fsys::create_directories (t);
    makeReadOnly (t, true);
    bool created = false;
    { std::ofstream f (t / "x", std::ios::binary); created = (bool) f; }
    makeReadOnly (t, false);
    std::error_code ec; fsys::remove_all (t, ec);
    return ! created;
}
std::vector<std::string> listing (const fsys::path& p)
{
    std::vector<std::string> v; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (p, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec)) v.push_back (s8 (fsys::relative (it->path(), p)));
    std::sort (v.begin(), v.end());
    return v;
}
} // namespace

// C1: two first starts per round; exactly one opens and holds the session until the other has tried; the other is refused
// with "in use by another instance". Both traces: lock-only prefix, C1-order; the loser's trace ends at its refused lock.
TEST (D15, C1_TwoFirstStartsExactlyOneOpens)
{
    const int rounds = envInt ("SLD_D15_C1_ROUNDS", 8);
    Load load (std::getenv ("SLD_D15_LOAD") && std::string (std::getenv ("SLD_D15_LOAD")) == "1");
    int pass = 0; bool orderEvaluated = false, orderFailed = false;
    for (int round = 0; round < rounds; ++round)
    {
        const bool missing = (round % 8) < 4;           // rounds 1-4 missing folder, 5-8 existing empty folder
        const auto base = fsys::path (sldt::tempDir ("d15-c1")), data = base / "Data", ctl = base / "ctl";
        fsys::create_directories (ctl);
        if (! missing) fsys::create_directories (data);
        {
            Child a, b;
            a.start ({ "d15-start", s8 (data), s8 (ctl), "a", "go" });
            b.start ({ "d15-start", s8 (data), s8 (ctl), "b", "go" });
            std::this_thread::sleep_for (std::chrono::milliseconds (300));
            touch (ctl / "go");
            const bool ra = waitFor (ctl / "a.result", 60000), rb = waitFor (ctl / "b.result", 60000);
            touch (ctl / "release");                     // the contender has tried: the winner may end its session
            a.join(); b.join();
            CHECK (ra && rb);
        }
        const std::string resA = readAll (ctl / "a.result"), resB = readAll (ctl / "b.result");
        const auto opsA = lines (ctl / "a.ops"), opsB = lines (ctl / "b.ops");
        const std::string tag = "round " + std::to_string (round + 1) + (missing ? " (missing folder)" : " (empty folder)");
        // C1-order and the prefix rule: evaluated from BOTH traces, whatever the outcome
        const bool orderA = writeOrderOk (opsA), orderB = writeOrderOk (opsB);
        orderEvaluated = true; orderFailed |= ! orderA || ! orderB;
        if (! orderA || ! orderB) sldt::note ("c1_order_failed", tag + " a=[" + join (opsA) + "] b=[" + join (opsB) + "]");
        CHECK (orderA); CHECK (orderB);
        const bool prefA = prefixOk (opsA), prefB = prefixOk (opsB);
        if (! prefA || ! prefB) sldt::note ("c1_prefix_failed", tag + " a=[" + join (opsA) + "] b=[" + join (opsB) + "]");
        CHECK (prefA); CHECK (prefB);
        // outcomes: exactly one opened, the other refused with the contention message
        const bool aWon = resA == "opened", bWon = resB == "opened";
        const bool winnerWrote = wroteStores (aWon ? opsA : opsB);
        if (! winnerWrote) sldt::note ("c1_winner_trace", tag + " a=[" + join (opsA) + "] b=[" + join (opsB) + "]");
        CHECK (winnerWrote);
        const std::string& loserRes = aWon ? resB : resA;
        const auto& loserOps = aWon ? opsB : opsA;
        const bool one = aWon != bWon;
        const bool loserMsg = loserRes.find (kInUse) != std::string::npos;
        if (! one || ! loserMsg) sldt::note ("c1_outcome", tag + " a='" + resA.substr (0, 160) + "' b='" + resB.substr (0, 160) + "'");
        CHECK (one); CHECK (loserMsg);
        const bool loserEnd = loserTraceOk (loserOps);
        if (! loserEnd) sldt::note ("c1_loser_trace", tag + " [" + join (loserOps) + "]");
        CHECK (loserEnd);
        const bool healthy = healthyAfter (data);
        CHECK (healthy);
        if (orderA && orderB && prefA && prefB && one && loserMsg && loserEnd && healthy && winnerWrote) ++pass;
    }
    sldt::note ("rounds", std::to_string (pass) + " of " + std::to_string (rounds) + " passed");
    // the registered assertion of trial T1 (C1-order), recorded whenever it was evaluated (VP-1 §1 pair rule)
    if (orderEvaluated) sldt::note ("assert_C1_order", orderFailed ? "fail" : "pass");
}

namespace
{
// C2a / C2b: a first starter paused at `point`; a fresh launcher started then is refused with "in use by another instance";
// the paused starter then completes and its session is healthy
void handoff (const char* point, const char* tag)
{
    const int rounds = envInt ("SLD_D15_C2_ROUNDS", 2);
    int pass = 0;
    for (int round = 0; round < rounds; ++round)
    {
        const auto base = fsys::path (sldt::tempDir (tag)), data = base / "Data", ctl = base / "ctl";
        fsys::create_directories (ctl);
        Child a;
        a.start ({ "d15-start", s8 (data), s8 (ctl), "a", std::string ("pause:") + point });
        const bool paused = waitFor (ctl / (std::string ("a.at-") + point), 60000);
        CHECK (paused);
        {
            Child b;
            b.start ({ "d15-start", s8 (data), s8 (ctl), "b" });
            b.join();
        }
        const std::string resB = readAll (ctl / "b.result");
        const auto opsB = lines (ctl / "b.ops");
        const bool refused = resB.find (kInUse) != std::string::npos;
        if (! refused) sldt::note ("fresh_launcher", "round " + std::to_string (round + 1) + ": " + resB.substr (0, 200));
        CHECK (refused);
        CHECK (loserTraceOk (opsB));
        touch (ctl / (std::string ("a.go-") + point));
        const bool live = waitFor (ctl / "a.result", 60000) && readAll (ctl / "a.result") == "opened";
        if (! live) sldt::note ("paused_starter", readAll (ctl / "a.result").substr (0, 200));
        CHECK (live);
        const auto opsA = lines (ctl / "a.ops");
        CHECK (writeOrderOk (opsA)); CHECK (prefixOk (opsA)); CHECK (wroteStores (opsA));
        touch (ctl / "release");
        a.join();
        CHECK (readAll (ctl / "a.closed") == "closed");
        const bool healthy = healthyAfter (data);
        CHECK (healthy);
        if (paused && refused && live && healthy) ++pass;
    }
    sldt::note ("rounds", std::to_string (pass) + " of " + std::to_string (rounds) + " passed");
}
} // namespace

TEST (D15, C2a_LauncherRefusedWhileStoreCreatedBeforeStoreLock) { handoff ("after_store_created", "d15-c2a"); }
TEST (D15, C2b_LauncherRefusedAfterStoreLockBeforeBootstrapCompletes) { handoff ("after_store_lock", "d15-c2b"); }

// C2c: a fallback contender whose artefact creation is forced to fail is paused right after that failed creation; a normal
// first starter runs to the C2a pause (database created, before StoreLock); the contender resumes and must re-observe:
// refused with "in use by another instance", never StoreLock. The paused starter then completes, healthy.
TEST (D15, C2c_StaleAbsenceNeverLeadsToTheFallback)
{
    const int rounds = envInt ("SLD_D15_C2_ROUNDS", 2);
    int pass = 0;
    for (int round = 0; round < rounds; ++round)
    {
        const auto base = fsys::path (sldt::tempDir ("d15-c2c")), data = base / "Data", ctl = base / "ctl";
        fsys::create_directories (ctl); fsys::create_directories (data);
        Child x, a;
        x.start ({ "d15-start", s8 (data), s8 (ctl), "x", "force-create-fail", "pause:after_failed_create" });
        const bool xPaused = waitFor (ctl / "x.at-after_failed_create", 60000);
        CHECK (xPaused);
        a.start ({ "d15-start", s8 (data), s8 (ctl), "a", "pause:after_store_created" });
        const bool aPaused = waitFor (ctl / "a.at-after_store_created", 60000);
        CHECK (aPaused);
        touch (ctl / "x.go-after_failed_create");
        x.join();
        const std::string resX = readAll (ctl / "x.result");
        const auto opsX = lines (ctl / "x.ops");
        const bool refused = resX.find (kInUse) != std::string::npos;
        const bool noStoreLock = indexOf (opsX, "store_lock_attempt") == std::string::npos && indexOf (opsX, "store_write") == std::string::npos;
        // eligibility order after the failed create: the database is observed FIRST, then the artefact is looked for again
        const size_t f = indexOf (opsX, "artefact_create_failed");
        const bool reobserved = f != std::string::npos && f + 2 < opsX.size() && opsX[f + 1] == "db_observed"
                                && (opsX[f + 2] == "artefact_open" || opsX[f + 2] == "artefact_absent");
        if (! reobserved) sldt::note ("eligibility_order", "round " + std::to_string (round + 1) + ": [" + join (opsX) + "]");
        CHECK (reobserved);
        if (! refused || ! noStoreLock) sldt::note ("contender", "round " + std::to_string (round + 1) + ": '" + resX.substr (0, 200) + "' [" + join (opsX) + "]");
        CHECK (refused); CHECK (noStoreLock);
        touch (ctl / "a.go-after_store_created");
        const bool live = waitFor (ctl / "a.result", 60000) && readAll (ctl / "a.result") == "opened";
        CHECK (live);
        touch (ctl / "release");
        a.join();
        const bool healthy = healthyAfter (data);
        CHECK (healthy);
        if (xPaused && aPaused && refused && noStoreLock && reobserved && live && healthy) ++pass;
    }
    sldt::note ("rounds", std::to_string (pass) + " of " + std::to_string (rounds) + " passed");
}

// C5-exec: a first start on a folder holding only a stale lock artefact opens normally (N17 ignores the artefact)
TEST (D15, C5exec_StaleArtefactAloneIsAFirstStart)
{
    const auto base = fsys::path (sldt::tempDir ("d15-c5")), data = base / "Data";
    writeFile (data / store::DataFolderLock::kName, "");
    app::AppModel m; std::string err;
    const bool ok = m.open (s8 (data), kExe, err);
    if (! ok) sldt::note ("refused", err);
    sldt::note ("assert_C5_exec", ok ? "pass" : "fail");          // the registered assertion of trial T3
    CHECK (ok);
    CHECK (m.close());
    std::error_code ec;
    CHECK (fsys::exists (data / "userdata.sqlite", ec));
}

namespace
{
// C7: the lock probe (a separate process) tries the data-folder lock fail-immediately at the "session live" point
void probeWhileLive (bool existingStore)
{
    const auto base = fsys::path (sldt::tempDir (existingStore ? "d15-c7b" : "d15-c7a")), data = base / "Data", ctl = base / "ctl";
    fsys::create_directories (ctl);
    if (existingStore)
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (data), kExe, err));
        CHECK (m.close());
    }
    Child a;
    a.start ({ "d15-start", s8 (data), s8 (ctl), "a" });
    const bool live = waitFor (ctl / "a.live", 60000);
    CHECK (live);
    const auto during = live ? probe (data, ctl / "probe-during") : std::string ("not_reached");
    sldt::note ("probe_during_session", during);
    if (live) sldt::note (existingStore ? "assert_C7b_probe" : "assert_C7a_probe", during == "in_use" ? "pass" : "fail");   // trials T2 / T4
    CHECK_EQ (during, std::string ("in_use"));
    touch (ctl / "release");
    a.join();
    const auto after = probe (data, ctl / "probe-after");          // control: the probe can take the lock once the session ended
    sldt::note ("probe_after_session", after);
    CHECK_EQ (after, std::string ("held"));
}
} // namespace

TEST (D15, C7a_DataFolderLockHeldForAFirstStartSession) { probeWhileLive (false); }
TEST (D15, C7b_DataFolderLockHeldForAnExistingStoreSession) { probeWhileLive (true); }

// C6: an existing store, no lock artefact, a folder nothing can be created in: the start creates nothing and holds
// StoreLock; a second start is refused with "in use by another instance" because StoreLock is held (its trace ends at the
// refused StoreLock). The fallback is taken only after userdata.sqlite was observed and then a fresh create failed.
// Needs a folder the OS really refuses to create in (non-root POSIX, Windows deny ACE); otherwise SKIPPED.
TEST (D15, C6_ReadOnlyFolderExistingStoreHoldsStoreLock)
{
    const auto base = fsys::path (sldt::tempDir ("d15-c6")), data = base / "Data", ctl = base / "ctl";
    fsys::create_directories (ctl);
    if (! permissionsEnforced (base)) { sldt::skip ("permissions are not enforced for this user (root): no real read-only folder"); return; }
    { app::AppModel m; std::string err; CHECK (m.open (s8 (data), kExe, err)); CHECK (m.close()); }
    std::error_code ec; fsys::remove (data / store::DataFolderLock::kName, ec);
    CHECK (! fsys::exists (data / store::DataFolderLock::kName, ec));
    const auto before = listing (data);
    makeReadOnly (data, true);
    Child a;
    a.start ({ "d15-start", s8 (data), s8 (ctl), "a" });
    const bool live = waitFor (ctl / "a.live", 60000);
    if (! live) sldt::note ("first_start", readAll (ctl / "a.result").substr (0, 300));
    CHECK (live);
    const auto opsA = lines (ctl / "a.ops");
    sldt::note ("trace_a", join (opsA));
    // eligibility order: the database observed FIRST, then the last create attempt fails, then the fallback, then writes
    // (the first create failure is the attempt the fallback decision rests on; a later one is the retry before the writes)
    const size_t firstFailed = indexOf (opsA, "artefact_create_failed");
    const size_t seen = indexOf (opsA, "db_observed"), fb = indexOf (opsA, "fallback"), held = indexOf (opsA, "store_lock_held"), wr = indexOf (opsA, "store_write");
    CHECK (seen != std::string::npos && firstFailed != std::string::npos && fb != std::string::npos && held != std::string::npos && wr != std::string::npos);
    CHECK (seen < firstFailed); CHECK (firstFailed < fb); CHECK (held < firstFailed); CHECK (fb < wr);
    CHECK (indexOf (opsA, "data_lock_held") == std::string::npos);
    CHECK (indexOf (opsA, "store_file_create") == std::string::npos);
    {
        Child b;
        b.start ({ "d15-start", s8 (data), s8 (ctl), "b" });
        b.join();
    }
    const std::string resB = readAll (ctl / "b.result");
    const auto opsB = lines (ctl / "b.ops");
    sldt::note ("second_start", resB.substr (0, 200) + " [" + join (opsB) + "]");
    CHECK (resB.find (kInUse) != std::string::npos && resB.find ("store_in_use") != std::string::npos);
    CHECK (! opsB.empty() && opsB.back() == "store_lock_refused");
    touch (ctl / "release");
    a.join();
    makeReadOnly (data, false);
    const auto after = listing (data);
    if (before != after) sldt::note ("listing", "before [" + join (before) + "] after [" + join (after) + "]");
    CHECK (before == after);                                        // created nothing (the OS refused every creation)
}

namespace
{
// an in-process start with the operation log captured (the seams are process-wide: reset afterwards)
std::string startLogged (const fsys::path& data, std::vector<std::string>& ops, bool forceCreateFail = false)
{
    ops.clear();
    auto* sink = &ops;
    app::AppModel::testOpLog = [sink] (const char* w) { sink->push_back (w); };
    store::Db::testWriteLog = app::AppModel::testOpLog;
    store::DataFolderLock::testForceCreateFailure = forceCreateFail;
    std::string err;
    bool ok = false;
    { app::AppModel m; ok = m.open (s8 (data), kExe, err); if (ok) m.close(); }
    app::AppModel::testOpLog = nullptr; store::Db::testWriteLog = nullptr; store::DataFolderLock::testForceCreateFailure = false;
    return ok ? std::string ("opened") : err;
}
} // namespace

// C8: refusal messages without a store. A folder with neither userdata.sqlite nor the artefact, where nothing can be
// created: non-empty -> the N17 message; empty -> the unwritable-folder first-start message; never the contention
// message (needs a real read-only folder, else those two parts are SKIPPED). An existing artefact that cannot be opened
// (a folder of that name; with real permissions also a plain file without read access) -> the lock-file message, no
// fallback: StoreLock is never attempted and nothing is written.
TEST (D15, C8_RefusalMessagesWithoutAStore)
{
    const auto base = fsys::path (sldt::tempDir ("d15-c8"));
    // all of C8 needs real permissions: a run that cannot refuse creation reports C8 SKIPPED (never a partial pass)
    if (! permissionsEnforced (base)) { sldt::skip ("permissions are not enforced for this user (root): the read-only cases cannot run"); return; }
    std::vector<std::string> ops;
    {
        {
            const auto data = base / "NonEmpty"; writeFile (data / "leftover.txt", "x");
            makeReadOnly (data, true); const auto e = startLogged (data, ops); makeReadOnly (data, false);
            sldt::note ("non_empty", e);
            CHECK (e.rfind (kN17Msg, 0) == 0); CHECK (e.find (kInUse) == std::string::npos);
            CHECK (indexOf (ops, "store_lock_attempt") == std::string::npos); CHECK (indexOf (ops, "store_write") == std::string::npos);
        }
        {
            const auto data = base / "Empty"; fsys::create_directories (data);
            makeReadOnly (data, true); const auto e = startLogged (data, ops); makeReadOnly (data, false);
            sldt::note ("empty", e);
            CHECK (e.rfind (kUnwritableMsg, 0) == 0); CHECK (e.find (kInUse) == std::string::npos);
            CHECK (listing (data).empty());
        }
    }
    auto unopenable = [&] (const char* tag, bool asFile)
    {
        const auto data = base / tag;
        { app::AppModel m0; std::string err0; CHECK (m0.open (s8 (data), kExe, err0)); CHECK (m0.close()); }   // an existing store too
        std::error_code ec; fsys::remove (data / store::DataFolderLock::kName, ec);
        if (asFile)
        {
            writeFile (data / store::DataFolderLock::kName, "");
#ifdef _WIN32
            const std::string cmd = "icacls \"" + s8 (data / store::DataFolderLock::kName) + "\" /deny *S-1-1-0:(R) >NUL 2>&1";
            const int rc = std::system (("\"" + cmd + "\"").c_str()); (void) rc;
#else
            fsys::permissions (data / store::DataFolderLock::kName, fsys::perms::none, ec);
#endif
        }
        else fsys::create_directories (data / store::DataFolderLock::kName);
        const auto before = listing (data);
        const auto e = startLogged (data, ops);
        sldt::note (std::string ("unopenable_") + tag, e + " [" + join (ops) + "]");
        CHECK (e.find (kLockFileMsg) != std::string::npos); CHECK (e.find (kInUse) == std::string::npos);
        CHECK (indexOf (ops, "store_lock_attempt") == std::string::npos); CHECK (indexOf (ops, "store_write") == std::string::npos);
        CHECK (listing (data) == before);
    };
    unopenable ("UnopenableFolder", false);
    unopenable ("UnopenableFile", true);
}

// a first start that crashes (process ends, no cleanup) right after creating the empty userdata.sqlite, right after
// taking StoreLock on it, or right after SQLite initialised the file and before the user-data tables exist, leaves a
// library the next start opens normally: the artefact still carries the first-start mark, so the first start resumes
// under the lock; the mark is cleared once the stores are made
TEST (D15, CrashDuringFirstStartLeavesAnOpenableLibrary)
{
    for (const std::string arg : { "crash-at:after_store_created", "crash-at:after_store_lock", "crash-op:store_opened" })
    {
        const auto point = arg.substr (arg.find (':') + 1);
        const auto base = fsys::path (sldt::tempDir ("d15-crash")), data = base / "Data", ctl = base / "ctl";
        fsys::create_directories (ctl);
        { Child a; a.start ({ "d15-start", s8 (data), s8 (ctl), "a", arg }); a.join(); }
        const auto opsA = lines (ctl / "a.ops");
        CHECK (! opsA.empty() && opsA.back() == "crash_" + point);
        std::error_code ec;
        CHECK (fsys::exists (data / "userdata.sqlite", ec));
        if (point == "store_opened") CHECK (fsys::file_size (data / "userdata.sqlite", ec) > 0);   // no longer a zero-byte file
        std::vector<std::string> ops;
        const auto e = startLogged (data, ops);
        sldt::note ("restart_" + point, e + " [" + join (ops) + "]");
        CHECK_EQ (e, std::string ("opened"));
        CHECK (indexOf (ops, "resume_first_start") != std::string::npos);
        CHECK (indexOf (ops, "first_start_done") != std::string::npos);
        CHECK (writeOrderOk (ops)); CHECK (wroteStores (ops));
        CHECK (fsys::file_size (data / store::DataFolderLock::kName, ec) == 0 && ! ec);   // the mark is cleared
        CHECK (healthyAfter (data));
    }
}

// G2 (round 2): an empty userdata.sqlite WITHOUT the first-start mark (for example a partial restore) is never taken for
// an interrupted first start: it is refused as before and nothing is written
TEST (D15, ZeroByteStoreWithoutTheMarkIsNotAFirstStart)
{
    const auto data = fsys::path (sldt::tempDir ("d15-zero")) / "Data";
    writeFile (data / "userdata.sqlite", "");
    writeFile (data / store::DataFolderLock::kName, "");
    const auto before = listing (data);
    std::vector<std::string> ops;
    const auto e = startLogged (data, ops);
    sldt::note ("refused", e + " [" + join (ops) + "]");
    CHECK (e != "opened");
    CHECK (indexOf (ops, "resume_first_start") == std::string::npos);
    CHECK (indexOf (ops, "store_write") == std::string::npos);
    CHECK (listing (data) == before);
}

// N5 (round 2): a differently cased artefact name counts as the artefact only if it is the locked file. On a
// case-sensitive folder (Linux) a folder holding only LIBRARY-SESSION.LOCK is NOT empty (N17); on a case-insensitive one
// (Windows, macOS default) that file is the artefact itself and the first start opens
TEST (D15, DifferentlyCasedArtefactName)
{
    const auto data = fsys::path (sldt::tempDir ("d15-case")) / "Data";
    writeFile (data / "LIBRARY-SESSION.LOCK", "");
    std::error_code ec;
    const bool caseInsensitive = fsys::exists (data / store::DataFolderLock::kName, ec);
    std::vector<std::string> ops;
    const auto e = startLogged (data, ops);
    sldt::note (caseInsensitive ? "case_insensitive" : "case_sensitive", e);
    if (caseInsensitive) CHECK_EQ (e, std::string ("opened"));
    else { CHECK (e.rfind (kN17Msg, 0) == 0); CHECK (indexOf (ops, "store_write") == std::string::npos); }
}

// R4 (round 2): an artefact unlinked while a session is live never gives a second holder - a probe that creates and
// locks a replacement is still refused (POSIX: the data folder itself is locked too; Windows: the held artefact
// cannot be deleted)
TEST (D15, ArtefactRemovedDuringASessionStillExcludes)
{
    const auto base = fsys::path (sldt::tempDir ("d15-unlink")), data = base / "Data", ctl = base / "ctl";
    fsys::create_directories (ctl);
    Child a;
    a.start ({ "d15-start", s8 (data), s8 (ctl), "a" });
    const bool live = waitFor (ctl / "a.live", 60000);
    CHECK (live);
    std::error_code ec;
    const bool removed = fsys::remove (data / store::DataFolderLock::kName, ec);
    sldt::note ("artefact_removed", removed ? "yes" : "no: " + ec.message());
    const auto during = probe (data, ctl / "probe-during");
    sldt::note ("probe_during_session", during);
    CHECK_EQ (during, std::string ("in_use"));
    touch (ctl / "release");
    a.join();
    CHECK (readAll (ctl / "a.closed") == "closed");
}

// D26 (observer ruling 13:05Z 7 Dec): a store without an artefact (a library from before the lock, or a copy). StoreLock
// first, the read-only snapshot and the saved roots re-proved, only then the artefact and the data-folder lock, and only
// then any store write. The lock is held for the session (probe), and a data folder inside a saved source is refused
// with nothing created in it.
TEST (D15, LegacyStoreWithoutArtefactLocksBeforeAnyWrite)
{
    const auto base = fsys::path (sldt::tempDir ("d15-legacy")), data = base / "Data", ctl = base / "ctl";
    fsys::create_directories (ctl);
    { app::AppModel m; std::string err; CHECK (m.open (s8 (data), kExe, err)); CHECK (m.close()); }
    std::error_code ec; fsys::remove (data / store::DataFolderLock::kName, ec);
    Child a;
    a.start ({ "d15-start", s8 (data), s8 (ctl), "a" });
    CHECK (waitFor (ctl / "a.live", 60000));
    const auto during = probe (data, ctl / "probe-during");
    CHECK_EQ (during, std::string ("in_use"));
    touch (ctl / "release");
    a.join();
    const auto ops = lines (ctl / "a.ops");
    sldt::note ("trace", join (ops));
    const size_t absent = indexOf (ops, "artefact_absent"), seen = indexOf (ops, "db_observed"), sl = indexOf (ops, "store_lock_held"),
                 cr = indexOf (ops, "artefact_create"), dl = indexOf (ops, "data_lock_held"), wr = indexOf (ops, "store_write");
    CHECK (absent != std::string::npos && seen != std::string::npos && sl != std::string::npos && cr != std::string::npos && dl != std::string::npos && wr != std::string::npos);
    CHECK (absent < seen); CHECK (seen < sl); CHECK (sl < cr); CHECK (cr < dl); CHECK (dl < wr);
    CHECK (writeOrderOk (ops));
    CHECK (fsys::exists (data / store::DataFolderLock::kName, ec));
}

TEST (D15, LegacyStoreInsideASavedSourceIsRefusedUntouched)
{
    const auto base = fsys::path (sldt::tempDir ("d15-gsrc"));
    const auto src = base / "Samples", data = base / "Data";
    writeFile (src / "kick.wav", "RIFF");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (data), kExe, err));
        CHECK (m.addSource (s8 (src)).ok);
        CHECK (m.close());
    }
    std::error_code ec; fsys::remove (data / store::DataFolderLock::kName, ec);
    const auto moved = src / "LibraryCopy";
    fsys::rename (data, moved, ec);                                 // the library folder now lies inside its own saved source
    CHECK (! ec);
    const auto before = listing (moved);
    std::vector<std::string> ops;
    const auto e = startLogged (moved, ops);
    sldt::note ("refused", e + " [" + join (ops) + "]");
    CHECK (e.find ("not_disjoint") != std::string::npos && e.find ("overlaps data root") != std::string::npos);   // refused for the overlap itself
    CHECK (indexOf (ops, "artefact_create") == std::string::npos);
    CHECK (indexOf (ops, "store_write") == std::string::npos);
    CHECK (! fsys::exists (moved / store::DataFolderLock::kName, ec));
    CHECK (listing (moved) == before);
}
