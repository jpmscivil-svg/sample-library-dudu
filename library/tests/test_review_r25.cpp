// Adversarial review R25 of 7ddf821 (R24 fixes) + 01932e8 (R20-scale criterion restated), on 5440e2d / c77eb8f / 2f9b7f1 /
// 442234a (bounded saves + background apply), base 7ed01db. Synthetic data only (temp dirs, removed). Each test asserts
// REQUIRED behaviour: a failure is a defect.
//
//  * R25-01: the UI waits for the whole of any storage stall in a commit of the background apply - also for a READ of the
//    user data that needs no I/O at all (deterministic: a SQLite VFS shim delays the sync of one apply commit's WAL)
//  * R25-02: N20B.R20Scale's restated responsiveness criterion (01932e8) accepts a run in which the UI is frozen for
//    seconds (per-sample percentiles: a frozen UI produces one sample per freeze, whatever its length)
//  * R25-03 (measurement, gated by R25_SCALE=<files>): the R20 scenario instrumented per batch (work / commit), with an idle
//    control of as many UI commits as the apply made, and a probe thread syncing an unrelated file
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "sqlite3.h"
#include "util/MiniJson.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
using Clock = std::chrono::steady_clock;
double msSince (Clock::time_point a) { return std::chrono::duration<double, std::milli> (Clock::now() - a).count(); }
double msOf (Clock::time_point t) { return std::chrono::duration<double, std::milli> (t.time_since_epoch()).count(); }

// ---- a SQLite VFS shim (default VFS while installed) that can delay the sync of a WAL file on one thread: a storage
// stall in a commit, as measured by the author (0.7-1.4 s COMMITs on the 2-core VM) - injected, so the test is exact
namespace stallvfs
{
struct ShimFile { sqlite3_file base; sqlite3_file* real; bool wal; };
sqlite3_vfs* realVfs = nullptr;
sqlite3_vfs shimVfs {};
sqlite3_io_methods shimMethods {};
std::atomic<int> armed { 0 };                 // stalls still to inject
std::atomic<int> stallMs { 0 };
std::atomic<std::thread::id> onThread {};     // only syncs made by this thread are delayed
std::atomic<int> injected { 0 };
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real; }
int xClose (sqlite3_file* f) { auto* r = R (f); const int rc = r->pMethods ? r->pMethods->xClose (r) : SQLITE_OK; f->pMethods = nullptr; return rc; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xWrite (R (f), b, n, o); }
int xTruncate (sqlite3_file* f, sqlite3_int64 sz) { return R (f)->pMethods->xTruncate (R (f), sz); }
int xSync (sqlite3_file* f, int fl)
{
    auto* s = (ShimFile*) f;
    if (s->wal && std::this_thread::get_id() == onThread.load())
    {
        int a = armed.load();
        while (a > 0 && ! armed.compare_exchange_weak (a, a - 1)) {}
        if (a > 0) { ++injected; std::this_thread::sleep_for (std::chrono::milliseconds (stallMs.load())); }
    }
    return R (f)->pMethods->xSync (R (f), fl);
}
int xFileSize (sqlite3_file* f, sqlite3_int64* sz) { return R (f)->pMethods->xFileSize (R (f), sz); }
int xLock (sqlite3_file* f, int l) { return R (f)->pMethods->xLock (R (f), l); }
int xUnlock (sqlite3_file* f, int l) { return R (f)->pMethods->xUnlock (R (f), l); }
int xCheckReservedLock (sqlite3_file* f, int* o) { return R (f)->pMethods->xCheckReservedLock (R (f), o); }
int xFileControl (sqlite3_file* f, int op, void* a) { return R (f)->pMethods->xFileControl (R (f), op, a); }
int xSectorSize (sqlite3_file* f) { return R (f)->pMethods->xSectorSize (R (f)); }
int xDeviceCharacteristics (sqlite3_file* f) { return R (f)->pMethods->xDeviceCharacteristics (R (f)); }
int xShmMap (sqlite3_file* f, int i, int sz, int ext, void volatile** p) { return R (f)->pMethods->xShmMap (R (f), i, sz, ext, p); }
int xShmLock (sqlite3_file* f, int o, int n, int fl) { return R (f)->pMethods->xShmLock (R (f), o, n, fl); }
void xShmBarrier (sqlite3_file* f) { R (f)->pMethods->xShmBarrier (R (f)); }
int xShmUnmap (sqlite3_file* f, int d) { return R (f)->pMethods->xShmUnmap (R (f), d); }
int xFetch (sqlite3_file* f, sqlite3_int64 o, int n, void** p) { return R (f)->pMethods->xFetch (R (f), o, n, p); }
int xUnfetch (sqlite3_file* f, sqlite3_int64 o, void* p) { return R (f)->pMethods->xUnfetch (R (f), o, p); }
int xOpen (sqlite3_vfs*, sqlite3_filename name, sqlite3_file* f, int flags, int* outFlags)
{
    auto* s = (ShimFile*) f;
    s->real = (sqlite3_file*) (s + 1);
    std::memset (s->real, 0, (size_t) realVfs->szOsFile);
    const int rc = realVfs->xOpen (realVfs, name, s->real, flags, outFlags);
    if (rc != SQLITE_OK || ! s->real->pMethods) { f->pMethods = nullptr; return rc; }
    s->wal = (flags & SQLITE_OPEN_WAL) != 0;
    if (shimMethods.iVersion == 0)
    {
        shimMethods.iVersion = s->real->pMethods->iVersion;
        shimMethods.xClose = xClose; shimMethods.xRead = xRead; shimMethods.xWrite = xWrite; shimMethods.xTruncate = xTruncate;
        shimMethods.xSync = xSync; shimMethods.xFileSize = xFileSize; shimMethods.xLock = xLock; shimMethods.xUnlock = xUnlock;
        shimMethods.xCheckReservedLock = xCheckReservedLock; shimMethods.xFileControl = xFileControl; shimMethods.xSectorSize = xSectorSize;
        shimMethods.xDeviceCharacteristics = xDeviceCharacteristics; shimMethods.xShmMap = xShmMap; shimMethods.xShmLock = xShmLock;
        shimMethods.xShmBarrier = xShmBarrier; shimMethods.xShmUnmap = xShmUnmap; shimMethods.xFetch = xFetch; shimMethods.xUnfetch = xUnfetch;
    }
    f->pMethods = &shimMethods;
    return SQLITE_OK;
}
int xDelete (sqlite3_vfs*, const char* n, int d) { return realVfs->xDelete (realVfs, n, d); }
int xAccess (sqlite3_vfs*, const char* n, int fl, int* o) { return realVfs->xAccess (realVfs, n, fl, o); }
int xFullPathname (sqlite3_vfs*, const char* n, int m, char* o) { return realVfs->xFullPathname (realVfs, n, m, o); }
void* xDlOpen (sqlite3_vfs*, const char* n) { return realVfs->xDlOpen (realVfs, n); }
void xDlError (sqlite3_vfs*, int n, char* m) { realVfs->xDlError (realVfs, n, m); }
void (*xDlSym (sqlite3_vfs*, void* h, const char* s)) (void) { return realVfs->xDlSym (realVfs, h, s); }
void xDlClose (sqlite3_vfs*, void* h) { realVfs->xDlClose (realVfs, h); }
int xRandomness (sqlite3_vfs*, int n, char* o) { return realVfs->xRandomness (realVfs, n, o); }
int xSleep (sqlite3_vfs*, int us) { return realVfs->xSleep (realVfs, us); }
int xCurrentTime (sqlite3_vfs*, double* t) { return realVfs->xCurrentTime (realVfs, t); }
int xGetLastError (sqlite3_vfs*, int n, char* m) { return realVfs->xGetLastError ? realVfs->xGetLastError (realVfs, n, m) : 0; }
int xCurrentTimeInt64 (sqlite3_vfs*, sqlite3_int64* t) { return realVfs->xCurrentTimeInt64 (realVfs, t); }
// installed as the default for the life of the guard (connections opened meanwhile keep using it; the shim stays registered)
struct Installed
{
    bool ok = false;
    Installed()
    {
        sqlite3_initialize();
        if (! realVfs)
        {
            realVfs = sqlite3_vfs_find (nullptr);
            if (! realVfs) return;
            shimVfs.iVersion = 2; shimVfs.szOsFile = (int) sizeof (ShimFile) + realVfs->szOsFile; shimVfs.mxPathname = realVfs->mxPathname;
            shimVfs.zName = "sld-r25-stall";
            shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
            shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
            shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
            shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        ok = sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
    }
    ~Installed() { armed.store (0); if (realVfs) sqlite3_vfs_register (realVfs, 1); }
};
} // namespace stallvfs

// the R20 scenario (smaller): `n` files under Pack/ with `k` location tags and a favourite each, top folder renamed, the
// next indexing pass done - its n move events are what the background apply carries over
fsys::path buildRenameScenario (const std::string& tag, int n, int k)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    auto rel = [] (int i) { return "Pack/d" + std::to_string (i / 100) + "/f" + std::to_string (i) + ".wav"; };
    for (int i = 0; i < n; ++i) writeFile (base / "Src" / rel (i), "SAMPLE-" + std::to_string (i));
    World W ("unused", base);
    store::UserData ud; CHECK (ud.open (W.reg, "data").ok);
    FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
    scan::ScanOptions o; o.threads = 2; o.batchSize = 256;
    CHECK (sc.scanRoot ("src", o).completed);
    { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, W.idx, f).ok); }
    auto& u = ud.db();
    CHECK (u.exec ("BEGIN").ok);
    for (int t = 1; t <= k; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
    for (int i = 0; i < n; ++i)
    {
        const std::string loc = "src:" + rel (i);
        u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
        for (int t = 1; t <= k; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
    }
    CHECK (u.exec ("COMMIT").ok);
    std::error_code ec;
    fsys::rename (base / "Src" / "Pack", base / "Src" / "Pack (2026)", ec); CHECK (! ec);
    CHECK (sc.scanRoot ("src", o).completed);
    u.checkpoint(); W.idx.db().checkpoint();
    return base;
}

struct UiRun
{
    std::vector<double> lockWait, edit, read;       // per UI iteration during the apply (N20B's loop)
    double frozenMs = 0;                            // sum of the waits over 300 ms
    int batches = 0; long long moved = -1, left = -1; std::string error;
    int injected = 0;
};

// N20B.R20Scale's "message thread" loop (a Discover count + page on the index's own connection, then the wait for the
// user-data connection and an owner edit, 10 ms pause) while the ApplyRunner applies the events; `stalls` commits of the
// apply (every `every`-th from the 3rd) get a storage stall of `stallMs` in their WAL sync
UiRun runUiDuringApply (const fsys::path& base, int stalls, int stallMs, int every, bool readOnlyProbe)
{
    UiRun out;
    stallvfs::Installed shim; CHECK (shim.ok);
    fs::RootRegistry reg;
    CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
    store::Index idx; store::UserData ud; store::Db discover;
    CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok); CHECK (scan::ensureIndexInstance (idx).ok);
    CHECK (discover.open (reg, "data", "index.sqlite").ok); discover.exec ("PRAGMA query_only = 1");
    auto factory = [&] (std::string& e) -> std::unique_ptr<store::Index> { auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } x->db().exec ("PRAGMA query_only = 1"); return x; };
    std::atomic<int> commitsSeen { 0 };
    {
        scan::ApplyRunner runner (ud, factory);
        stallvfs::stallMs.store (stallMs);
        runner.control.at = [&] (const char* p)
        {
            if (std::strcmp (p, "batch_begin") == 0) stallvfs::onThread.store (std::this_thread::get_id());
            if (std::strcmp (p, "before_commit") == 0)
            {
                const int c = ++commitsSeen;
                if (c >= 3 && (c - 3) % every == 0 && (c - 3) / every < stalls) stallvfs::armed.store (1);   // this commit's WAL sync stalls
            }
        };
        runner.request();
        int uiEdits = 0;
        for (;;)
        {
            std::vector<store::Row> rows;
            discover.query ("SELECT count(*) FROM files WHERE state = 'present' AND rel_path LIKE ?", { std::string ("%f1%") }, rows);
            discover.query ("SELECT id, rel_path FROM files WHERE state = 'present' ORDER BY rel_path LIMIT 50", {}, rows);
            const auto b = Clock::now();
            if (readOnlyProbe)
            {   // a READ of the user data (what any view of tags / favourites does): it needs no I/O
                ud.db().query ("SELECT count(*) FROM tags", {}, rows);
                out.read.push_back (msSince (b));
            }
            const auto c = Clock::now();
            {
                std::unique_lock<std::recursive_mutex> own (ud.db().ownership());
                out.lockWait.push_back (msSince (c));
                ud.db().run ("INSERT INTO tags (name) VALUES (?)", { "owner-" + std::to_string (uiEdits++) });
            }
            out.edit.push_back (msSince (c));
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
            const auto st = runner.status();
            if (st.runs >= 1 && ! st.running && ! st.pending) { out.batches = st.last.batches; out.error = st.error; break; }
        }
        runner.stop();
    }
    for (double v : out.lockWait) if (v > 300) out.frozenMs += v;
    out.moved = ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location LIKE 'src:Pack (2026)/%'").value_or (-1);
    out.left = ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location LIKE 'src:Pack/%'").value_or (-1);
    out.injected = stallvfs::injected.exchange (0);
    stallvfs::onThread.store (std::thread::id());
    return out;
}

std::string stats (std::vector<double> v)
{
    if (v.empty()) return "n=0";
    std::sort (v.begin(), v.end());
    auto pct = [&] (double p) { return v[(size_t) std::min<double> ((double) v.size() - 1, p * (double) v.size())]; };
    char b[200]; std::snprintf (b, sizeof b, "n=%zu p50=%.1f p95=%.1f p99=%.1f max=%.1f", v.size(), pct (0.5), pct (0.95), pct (0.99), v.back()); return b;
}
double pctOf (std::vector<double> v, double p) { if (v.empty()) return 0; std::sort (v.begin(), v.end()); return v[(size_t) std::min<double> ((double) v.size() - 1, p * (double) v.size())]; }
} // namespace

// R25-01: design 4.3 / the N20B criterion say the UI "waits at most one batch (~25 ms of work + its commit)". The commit
// includes the WAL's fsync, and the UI's wait for the shared connection includes ALL of it: a storage stall in a commit of
// the BACKGROUND apply freezes the message thread for the stall's full length - also for a READ of the user data, which
// needs no I/O of its own and never waits for a disk when no apply runs. Required (non-negotiable "UI responsive during
// large operations"): the UI does not wait for the background work's storage stalls - a UI read/edit during the apply
// waits about one batch of work, not for a disk flush of the apply (bound used: 300 ms, N20B's original criterion).
TEST (ReviewR25, UiDoesNotWaitForAStorageStallInACommitOfTheBackgroundApply)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const int n = std::getenv ("R25_N") ? std::atoi (std::getenv ("R25_N")) : 4000;
    const auto base = buildRenameScenario ("r25-stall", n, 2);
    // the control: the same run without an injected stall
    std::error_code ec;
    fsys::copy (base / "Data", base / "DataPristine", fsys::copy_options::recursive, ec); CHECK (! ec);
    const auto calm = runUiDuringApply (base, 0, 0, 1, true);
    sldt::note ("control_no_stall", "batches " + std::to_string (calm.batches) + " moved " + std::to_string (calm.moved) + "; ui read [" + stats (calm.read) + "] lockwait [" + stats (calm.lockWait) + "]");
    fsys::remove_all (base / "Data", ec); fsys::copy (base / "DataPristine", base / "Data", fsys::copy_options::recursive, ec); CHECK (! ec);
    // one storage stall of 1200 ms (the author measured 0.7-1.4 s COMMITs on this VM) in the WAL sync of the apply's 3rd commit
    const auto r = runUiDuringApply (base, 1, 1200, 1, true);
    const double readMax = r.read.empty() ? 0 : *std::max_element (r.read.begin(), r.read.end());
    const double lwMax = r.lockWait.empty() ? 0 : *std::max_element (r.lockWait.begin(), r.lockWait.end());
    sldt::note ("one_stall_of_1200ms", "injected " + std::to_string (r.injected) + ", batches " + std::to_string (r.batches) + " moved " + std::to_string (r.moved) + " left " + std::to_string (r.left)
                + "; ui READ of the user data [" + stats (r.read) + "] lockwait [" + stats (r.lockWait) + "] edit [" + stats (r.edit) + "]");
    CHECK (r.injected == 1);
    CHECK (r.moved == n && r.left == 0 && r.error.empty());               // the apply itself is correct
    CHECK (readMax <= 300);                                                 // a UI read waits for no disk flush of the apply
    CHECK (lwMax <= 300);                                                   // nor does the UI's wait for the connection
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (timing)");
#endif
}

// R25-02 - REPLACED as authorised by GPT N21 section 4 (4 Dec 2026). The original reviewer test
// "R20ScaleCriterionRejectsARunInWhichTheUiFreezesForSeconds" (a valid failing-first demonstration on 01932e8: two
// 2.5 s storage stalls froze the UI ~5 s while the per-sample criterion of 01932e8 still passed) is kept unchanged in
// the history (c590224 and earlier) and in the N20a/N22a evidence. Since the R25-01 fix the UI no longer freezes in that
// scenario, so its precondition (>= 4 s frozen) cannot hold. Its replacement is the POSITIVE regression below on the same
// scenario, plus a small deterministic check of why a bound on the worst wait (not per-sample percentiles) is required.

// the same scenario: two 2500 ms storage stalls in the apply's commits - both injected, the apply correct and complete,
// and the UI's worst read of the user data and worst wait for its connection stay <= 300 ms (measurements non-empty)
TEST (ReviewR25, TwoMultiSecondStorageStallsInTheApplyNeverFreezeTheUi)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const int n = std::getenv ("R25_N2") ? std::atoi (std::getenv ("R25_N2")) : 30000;
    const auto base = buildRenameScenario ("r25-crit", n, 10);
    const auto r = runUiDuringApply (base, 2, 2500, 100, true);
    const double readMax = r.read.empty() ? -1 : *std::max_element (r.read.begin(), r.read.end());
    const double lwMax = r.lockWait.empty() ? -1 : *std::max_element (r.lockWait.begin(), r.lockWait.end());
    sldt::note ("run", "injected " + std::to_string (r.injected) + " stalls, batches " + std::to_string (r.batches) + ", moved " + std::to_string (r.moved)
                + " left " + std::to_string (r.left) + "; ui read [" + stats (r.read) + "] lockwait [" + stats (r.lockWait) + "] edit [" + stats (r.edit) + "]");
    sldt::note ("ui_frozen_ms_total", std::to_string ((long long) r.frozenMs));
    CHECK (r.injected == 2);                                                // both stalls really happened
    CHECK (r.error.empty());                                                // no operation error
    CHECK (r.moved == n && r.left == 0);                                    // complete: all moved, nothing stale (no false completion)
    CHECK (! r.read.empty() && ! r.lockWait.empty());                       // the UI was measured while the apply ran
    CHECK (readMax >= 0 && readMax <= 300);                                 // worst UI read of the user data
    CHECK (lwMax >= 0 && lwMax <= 300);                                     // worst wait for the user-data connection
    std::error_code ec; fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (timing)");
#endif
}

// deterministic: per-sample percentiles cannot see a rare multi-second freeze (a frozen loop takes one sample per freeze),
// which is why N20B and the test above bound the WORST wait
TEST (ReviewR25, PercentileOnlyStatisticsMissARareMultiSecondFreeze)
{
    std::vector<double> waits (999, 10.0); waits.push_back (5000.0);    // one 5 s freeze among 1000 samples
    const double p95 = pctOf (waits, 0.95), p99 = pctOf (waits, 0.99);
    double over = 0; for (double v : waits) over += v > 300; over = 100.0 * over / (double) waits.size();
    const bool percentileCriterion = p95 <= 100 && p99 <= 150 && over <= 1.0;       // 01932e8's statistics
    const bool worstWaitBound = *std::max_element (waits.begin(), waits.end()) <= 300;
    CHECK (percentileCriterion);                                            // the freeze is invisible to the percentiles
    CHECK (! worstWaitBound);                                               // and caught by the bound on the worst wait
}

// R25-03 (measurement; runs only with R25_SCALE=<files>, e.g. 100000): the R20 scenario (K=10 tags) with the apply
// instrumented per batch (work = batch_begin..before_commit, commit = before_commit..after_commit), the UI loop of N20B
// (lockwait attributed to the batch that held the connection), a probe thread fdatasync'ing an unrelated file every 25 ms
// (does a stall hit any fsync at that moment?), and an IDLE control: as many UI commits as the apply made, nothing else
// running. Required (442234a's criterion, the one the design promised): the UI waits at most ~one batch, max <= 300 ms.
TEST (ReviewR25, R20ScaleMeasuredUiWaitStaysWithinOneBatch)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    if (! std::getenv ("R25_SCALE")) { sldt::skip ("measurement: set R25_SCALE=<files> (e.g. 100000)"); return; }
    const int N = std::atoi (std::getenv ("R25_SCALE")), K = std::getenv ("R25_TAGS") ? std::atoi (std::getenv ("R25_TAGS")) : 10;
    const auto base = buildRenameScenario ("r25-scale", N, K);
    fs::RootRegistry reg;
    CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
    store::Index idx; store::UserData ud; store::Db discover;
    CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok); CHECK (scan::ensureIndexInstance (idx).ok);
    CHECK (discover.open (reg, "data", "index.sqlite").ok); discover.exec ("PRAGMA query_only = 1");
    auto factory = [&] (std::string& e) -> std::unique_ptr<store::Index> { auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } x->db().exec ("PRAGMA query_only = 1"); return x; };
    struct Batch { double begin = 0, before = 0, after = 0; long long walBefore = 0, walAfter = 0; };
    std::vector<Batch> batches; std::mutex bmu;
    // probe: an unrelated 4 KiB write + fdatasync every 25 ms (what ANY save would see at that moment)
    std::atomic<bool> probeStop { false }; std::vector<std::pair<double, double>> probe; std::mutex pmu;
    std::thread probeT ([&] {
        const auto pf = s8 (base / "probe.bin"); const int fd = ::open (pf.c_str(), O_WRONLY | O_CREAT, 0644); char blk[4096]; std::memset (blk, 7, sizeof blk); long long i = 0;
        while (! probeStop.load())
        {
            const auto a = Clock::now(); if (::pwrite (fd, blk, sizeof blk, (off_t) ((i++ % 64) * 4096)) > 0) ::fdatasync (fd);
            { std::lock_guard<std::mutex> g (pmu); probe.push_back ({ msOf (a), msSince (a) }); }
            std::this_thread::sleep_for (std::chrono::milliseconds (25));
        }
        ::close (fd); });
    std::error_code ec;
    const auto walPath = base / "Data" / "userdata.sqlite-wal";
    std::vector<std::pair<double, double>> ui;   // (time the wait started, lockwait)
    std::vector<double> uiEdit;
    const auto tA = Clock::now();
    {
        scan::ApplyRunner runner (ud, factory);
        runner.control.at = [&] (const char* p)
        {
            std::lock_guard<std::mutex> g (bmu);
            std::error_code e2; const long long w = (long long) fsys::file_size (walPath, e2);
            if (std::strcmp (p, "batch_begin") == 0) { batches.push_back ({}); batches.back().begin = msOf (Clock::now()); }
            else if (std::strcmp (p, "before_commit") == 0 && ! batches.empty()) { batches.back().before = msOf (Clock::now()); batches.back().walBefore = w; }
            else if (std::strcmp (p, "after_commit") == 0 && ! batches.empty()) { batches.back().after = msOf (Clock::now()); batches.back().walAfter = w; }
        };
        runner.request();
        int uiEdits = 0;
        for (;;)
        {
            std::vector<store::Row> rows;
            discover.query ("SELECT count(*) FROM files WHERE state = 'present' AND rel_path LIKE ?", { std::string ("%f1%") }, rows);
            discover.query ("SELECT id, rel_path FROM files WHERE state = 'present' ORDER BY rel_path LIMIT 50", {}, rows);
            const auto c = Clock::now();
            {
                std::unique_lock<std::recursive_mutex> own (ud.db().ownership());
                ui.push_back ({ msOf (c), msSince (c) });
                ud.db().run ("INSERT INTO tags (name) VALUES (?)", { "owner-" + std::to_string (uiEdits++) });
            }
            uiEdit.push_back (msSince (c));
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
            const auto st = runner.status();
            if (st.runs >= 1 && ! st.running && ! st.pending) break;
        }
        runner.stop();
    }
    const double applyMs = msSince (tA);
    // idle control: as many UI commits as the apply made, nothing else running (same 10 ms pause, no Discover)
    std::vector<double> idleEdit;
    const size_t nIdle = batches.size();
    const double tIdle0 = msOf (Clock::now());
    for (size_t i = 0; i < nIdle; ++i)
    {
        const auto c = Clock::now();
        ud.db().run ("INSERT INTO tags (name) VALUES (?)", { "idle-" + std::to_string (i) });
        idleEdit.push_back (msSince (c));
        std::this_thread::sleep_for (std::chrono::milliseconds (10));
    }
    const double tIdle1 = msOf (Clock::now());
    probeStop.store (true); probeT.join();
    std::vector<double> work, commit; int ckpt = 0;
    for (auto& b : batches) if (b.after > 0) { work.push_back (b.before - b.begin); commit.push_back (b.after - b.before); ckpt += b.walAfter < b.walBefore; }
    std::vector<double> probeApply, probeIdle;
    for (auto& [t, d] : probe) { if (t >= msOf (tA) && t < msOf (tA) + applyMs) probeApply.push_back (d); else if (t >= tIdle0 && t < tIdle1) probeIdle.push_back (d); }
    std::vector<double> lw; for (auto& x : ui) lw.push_back (x.second);
    sldt::note ("apply", std::to_string ((long long) applyMs) + " ms, " + std::to_string (batches.size()) + " batches; work [" + stats (work) + "] commit [" + stats (commit) + "]; commits that shrank the WAL (checkpoint/restart) " + std::to_string (ckpt));
    sldt::note ("ui_during_apply", "lockwait [" + stats (lw) + "] edit [" + stats (uiEdit) + "]");
    sldt::note ("idle_control", std::to_string (nIdle) + " UI commits, nothing else running: [" + stats (idleEdit) + "]; over 300 ms: " + std::to_string (std::count_if (idleEdit.begin(), idleEdit.end(), [] (double v) { return v > 300; })));
    sldt::note ("probe_fdatasync", "during the apply [" + stats (probeApply) + "]; during the idle control [" + stats (probeIdle) + "]");
    // every UI wait over 300 ms: the batch that held the connection, and the probe's syncs meanwhile
    std::string slow;
    for (auto& [t, w] : ui)
        if (w > 300)
        {
            slow += "wait " + std::to_string ((long long) w) + " ms at +" + std::to_string ((long long) (t - msOf (tA))) + ":";
            for (size_t i = 0; i < batches.size(); ++i)
                if (batches[i].after >= t && batches[i].begin <= t + w)
                    slow += " batch#" + std::to_string (i) + " work " + std::to_string ((long long) (batches[i].before - batches[i].begin)) + " commit " + std::to_string ((long long) (batches[i].after - batches[i].before))
                          + " wal " + std::to_string (batches[i].walBefore >> 10) + "->" + std::to_string (batches[i].walAfter >> 10) + "K";
            double pm = 0; for (auto& [pt, pd] : probe) if (pt + pd >= t && pt <= t + w) pm = std::max (pm, pd);
            slow += "; probe max fdatasync meanwhile " + std::to_string ((long long) pm) + " ms | ";
        }
    for (size_t i = 0; i < batches.size(); ++i)
        if (batches[i].after - batches[i].before > 300)
            slow += "commit>300 batch#" + std::to_string (i) + " at +" + std::to_string ((long long) (batches[i].before - msOf (tA))) + " commit " + std::to_string ((long long) (batches[i].after - batches[i].before)) + " | ";
    sldt::note ("slow", slow.empty() ? "none" : slow);
    const double lwMax = lw.empty() ? 0 : *std::max_element (lw.begin(), lw.end());
    discover.close(); idx.db().close(); ud.db().close();
    {   // and the library after the R20 apply: its next start
        const auto mb = (long long) (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20);
        std::string err; bool opened = false;
        { app::AppModel m; opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err); }
        sldt::note ("next_start_after_the_apply", "userdata " + std::to_string (mb) + " MiB: " + (opened ? std::string ("opened") : "REFUSED: " + err));
        CHECK (opened);
    }
    CHECK (lwMax <= 300);
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (timing)");
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// R25-04 (R24-01 fix, direction a): the "all-zero salts and checksums" shape now needs a page number and a frame of this
// generation after the last commit - but it still ignores the COMMIT FIELD and where the zeroes come from. A zeroed,
// 4 KiB-aligned block of the WAL (R24-01's lost-write / remapped-sector shape) that starts exactly 8 bytes into the last
// commit frame's header keeps its page number and commit field and zeroes its salts, checksums and most of its page:
// the walk stops there (salt mismatch), the frame reads "zero shape, page != 0, a this-generation frame before it" -
// accepted as an unfinished write. SQLite's recovery drops that committed (fsynced) index transaction; diagnose says
// healthy / interrupted_write. For 4 KiB pages a 4 KiB boundary falls 8 bytes into a frame header once every 512 frames
// (frame 169, 681, ...; with 512-byte sectors once every 64). Required (R21-04 / R22-02 / R24-01's rule): damage that
// loses a committed index transaction is never reported as an interrupted write / healthy.
TEST (ReviewR25, DiagnoseDoesNotCallAnAlignedZeroBlockInsideTheLastCommitFrameAnInterruptedWrite)
{
    const auto base = fsys::path (sldt::tempDir ("r25-04"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    std::error_code ec;
    auto bytesOf = [] (const fsys::path& p) { std::ifstream in (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (in)), {}); };
    auto be32At = [] (const std::string& b, std::uint64_t at) { auto u = [&] (std::uint64_t i) { return (std::uint32_t) (unsigned char) b[(size_t) i]; }; return u (at) << 24 | u (at + 1) << 16 | u (at + 2) << 8 | u (at + 3); };
    std::uint64_t frames = 0, frameSize = 0, target = 0;
    {
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        auto& d = idx.db();
        const std::string pad (3000, 'p');
        CHECK (d.exec ("BEGIN").ok);
        for (int i = 0; i < 40; ++i) CHECK (d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r25-" + std::to_string (i), pad }).ok);   // one leaf page each
        CHECK (d.exec ("COMMIT").ok);
        d.checkpoint();                                                                    // the next write starts a new WAL
        auto walFrames = [&] { std::error_code e; const auto s = (std::uint64_t) fsys::file_size (base / "Data" / "index.sqlite-wal", e); return e || s < 32 || frameSize == 0 ? 0 : (s - 32) / frameSize; };
        CHECK (d.run ("UPDATE meta SET value = ? WHERE key = 'r25-0'", { std::string (3000, 'a') }).ok);
        { const auto w = bytesOf (base / "Data" / "index.sqlite-wal"); CHECK (w.size() >= 32); if (w.size() >= 32) frameSize = 24 + (std::uint64_t) be32At (w, 8); }
        // the frame whose header + 8 is 4 KiB-aligned: 32 + k * frameSize + 8 = 0 (mod 4096)
        for (std::uint64_t k = 1; k < 4096 && frameSize; ++k) if ((32 + k * frameSize + 8) % 4096 == 0) { target = k; break; }
        CHECK (target > 2);
        // one-frame transactions (an in-place update of one leaf) up to frame target-2, then a TWO-frame transaction: its
        // non-commit frame is frame target-1, its commit frame is frame target
        int i = 1;
        while (frameSize && walFrames() < target - 1 && i < 100000)
        {   CHECK (d.run ("UPDATE meta SET value = ? WHERE key = ?", { std::string (3000, (char) ('a' + i % 20)), "r25-" + std::to_string (i % 38) }).ok); ++i; }
        CHECK (walFrames() == target - 1);
        CHECK (d.exec ("BEGIN").ok);
        CHECK (d.run ("UPDATE meta SET value = ? WHERE key = 'r25-38'", { std::string (3000, 'Z') }).ok);
        CHECK (d.run ("UPDATE meta SET value = ? WHERE key = 'r25-39'", { std::string (3000, 'Z') }).ok);
        CHECK (d.exec ("COMMIT").ok);
        frames = walFrames();
        fsys::create_directories (base / "Copy");
        for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal", "userdata.sqlite-intent", "index.sqlite", "index.sqlite-wal" })
            if (fsys::exists (base / "Data" / f)) fsys::copy_file (base / "Data" / f, base / "Copy" / f, fsys::copy_options::overwrite_existing, ec);
        d.close();
    }
    const auto wal0 = bytesOf (base / "Copy" / "index.sqlite-wal");
    const std::uint64_t last = 32 + target * frameSize, prev = last - frameSize;
    CHECK (frames == target + 1 && wal0.size() == last + frameSize);
    if (wal0.size() != last + frameSize) { fsys::remove_all (base, ec); return; }
    CHECK (be32At (wal0, last + 4) != 0 && be32At (wal0, prev + 4) == 0);                   // last = commit frame, prev = same transaction
    const std::uint64_t block = last + 8;
    CHECK (block % 4096 == 0 && block + 4096 <= last + frameSize);
    {
        std::fstream f (base / "Copy" / "index.sqlite-wal", std::ios::binary | std::ios::in | std::ios::out);
        const std::string z (4096, '\0'); f.seekp ((std::streamoff) block); f.write (z.data(), (std::streamsize) z.size());
    }
    // what SQLite's own recovery keeps (on a copy)
    auto sqliteCount = [&] (const std::string& sql)
    {
        const auto tmp = base / "Sql"; fsys::remove_all (tmp, ec); fsys::copy (base / "Copy", tmp, fsys::copy_options::recursive, ec);
        std::int64_t n = -1; sqlite3* db = nullptr;
        if (sqlite3_open_v2 (s8 (tmp / "index.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
        { sqlite3_stmt* st = nullptr; if (sqlite3_prepare_v2 (db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) n = sqlite3_column_int64 (st, 0); sqlite3_finalize (st); }
        sqlite3_close_v2 (db); fsys::remove_all (tmp, ec); return n;
    };
    const auto keptLast = sqliteCount ("SELECT count(*) FROM meta WHERE key IN ('r25-38', 'r25-39') AND substr (value, 1, 1) = 'Z'");
    const auto dg = app::diagnose (s8 (base / "Copy"), 0);
    const bool interrupted = dg.json.find ("interrupted_write") != std::string::npos;
    sldt::note ("index_wal", std::to_string (wal0.size()) + " bytes, " + std::to_string (frames) + " frames, last commit frame " + std::to_string (target) + " at " + std::to_string (last)
                + ", zeroed block [" + std::to_string (block) + ", " + std::to_string (block + 4096) + ") - page number and commit field kept");
    sldt::note ("verdict", "SQLite keeps " + std::to_string (keptLast) + " of the last committed transaction's 2 rows; diagnose healthy=" + (dg.healthy ? "true" : "false")
                + ", index interrupted_write=" + (interrupted ? "yes" : "no"));
    CHECK (keptLast == 0);                                                  // precondition: a committed transaction IS lost
    CHECK (! dg.healthy);                                                   // REQUIRED
    CHECK (! interrupted);                                                  // REQUIRED
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R25-05 (whole change, scale): the bootstrap reads the saved roots from a strict in-memory image of the WHOLE user-data
// store (N13; budget Db::kBootstrapBudget = 256 MiB) and AppModel::open refuses a store larger than that
// ("store_exceeds_bootstrap_budget"). The R20 scenario this change was built for (100 000 files x 10 location tags + a
// favourite) measures 240 MB before and 264 MB AFTER the bounded apply (N20B.R20Scale's own "userdata_mb_after"). Here:
// an intact user-data store of that shape a little over 256 MiB (synthetic rows; no damage, no kill). Required
// (non-negotiables: all user data preserved; never lock the owner out of an intact library): an intact library opens.
TEST (ReviewR25, AnIntactLibraryOfTheR20ScaleOpensAfterItsUserDataGrewPast256MiB)
{
    const int N = std::getenv ("R25_ROWS") ? std::atoi (std::getenv ("R25_ROWS")) : 95000, K = 10;
    const auto base = fsys::path (sldt::tempDir ("r25-05"));
    std::string backupRel;
    {   // the owner's library while small, with a verified backup of that state (the app's own Backup)
        app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        backupRel = m.backup (err); CHECK (! backupRel.empty());
    }
    std::error_code ec;
    {
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::UserData ud; CHECK (ud.open (reg, "data").ok);
        auto& u = ud.db();
        auto rel = [] (int i) { return "Pack (2026)/d" + std::to_string (i / 100) + "/f" + std::to_string (i) + ".wav"; };   // the R20 locations after the rename
        CHECK (u.exec ("BEGIN").ok);
        for (int t = 1; t <= K; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
        for (int i = 0; i < N; ++i)
        {
            const std::string loc = "src:" + rel (i);
            u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
            for (int t = 1; t <= K; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
            if (i % 20000 == 19999) { CHECK (u.exec ("COMMIT").ok); CHECK (u.exec ("BEGIN").ok); }
        }
        CHECK (u.exec ("COMMIT").ok);
        u.checkpoint();
    }
    const auto mb = (long long) (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20);
    std::string err; bool opened = false;
    { app::AppModel m; opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err); }
    sldt::note ("userdata", std::to_string (mb) + " MiB (" + std::to_string (N) + " tagged locations x " + std::to_string (K) + " tags + favourite)");
    sldt::note ("app_open", opened ? std::string ("opened") : "REFUSED: " + err);
    CHECK (mb > 256);                                                       // precondition: the R20 shape past the image budget
    CHECK (opened);                                                         // REQUIRED: an intact library opens
    const auto d = app::diagnose (s8 (base / "Data"));                     // as the app's --diagnose (backups verified)
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    sldt::note ("diagnose", std::string (d.healthy ? "healthy" : "NOT healthy") + "; advice: " + adv);
    { const auto p = d.json.find ("\"userdata\":"); sldt::note ("diagnose_userdata", p == std::string::npos ? std::string ("?") : d.json.substr (p, 300)); }
    // REQUIRED: an intact store is never answered with "restore the older backup" (that loses every change made since)
    CHECK (adv.find ("--recover") == std::string::npos);
    sldt::note ("backup_of_the_small_library", backupRel);
    fsys::remove_all (base, ec);
}
