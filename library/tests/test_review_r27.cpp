// Adversarial review R27 of b22a32d (R26 fixes: syncUnsyncedCheckpoint before every WAL truncation, synchronous restored
// before the connection is released, deferred Tx re-arms without the connection, per-read identity check of the streamed
// snapshot, diagnose's post-check) on 3ea48be / 01932e8 / 7ddf821 / 5440e2d / c77eb8f / 2f9b7f1 / 442234a, base 7ed01db.
// Synthetic data only (temp dirs, removed). Each test asserts REQUIRED behaviour: a failure is a defect.
//
//  * R27-01: a library changed by a running session while --diagnose reads it (POSIX: nothing stops the read) is reported
//    "unreadable" - since R26-05 on the streamed path as "snapshot_corrupt" (damage) - and the advice is a lossy
//    --recover from a backup; R26-05's "changed_during_check" is reached only when the change comes after the open
//  * R27-02: after a FAILED database sync of a deferred checkpoint (writes disabled, "every completed save is intact"),
//    Db::close() still lets SQLite's closing checkpoint truncate the WAL - the only durable copy of the pages whose sync
//    failed (persistent failure, and the POSIX "a retried fsync reports success" case)
#include "ScanFixtures.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "util/MiniJson.h"
#include "sqlite3.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string bytesOf27 (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void putBytes27 (const fsys::path& p, const std::string& b) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary | std::ios::trunc) << b; }

// ---- a SQLite VFS shim (default VFS while installed) that models what is DURABLE in the database file: its content as of
// its last SUCCESSFUL sync. A sync of the database file can be made to fail (once, or from then on). After a failed sync
// the model follows POSIX writeback-error semantics (Linux >= 4.13, "fsyncgate"): the pages that failed are not written
// again - a later sync may report success, but the durable content stays what it was before the failure (no further page
// writes happen in these tests after the failure, so this is exact for them). Records every WAL truncation/restart made
// while the database file holds writes that are not durable.
namespace r27vfs
{
struct ShimFile { sqlite3_file base; sqlite3_file* real; int kind; };     // kind: 1 main db, 2 wal, 0 other
sqlite3_vfs* realVfs = nullptr;
sqlite3_vfs shimVfs {};
sqlite3_io_methods shimMethods {};
std::atomic<bool> track { false }, mainDirty { false }, poisoned { false }, failForever { false };
std::atomic<int> violations { 0 }, failNext { 0 }, failedSyncs { 0 };
std::mutex mu; std::string firstViolation, durableMain;
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real; }
void captureDurable (sqlite3_file* real)
{
    sqlite3_int64 sz = 0; if (real->pMethods->xFileSize (real, &sz) != SQLITE_OK) return;
    std::string b ((size_t) sz, '\0');
    if (sz > 0 && real->pMethods->xRead (real, b.data(), (int) sz, 0) != SQLITE_OK) return;
    std::lock_guard<std::mutex> g (mu); durableMain = std::move (b);
}
void violation (const std::string& what) { std::lock_guard<std::mutex> g (mu); if (violations++ == 0) firstViolation = what; }
bool notDurable() { return mainDirty.load() || poisoned.load(); }
int xClose (sqlite3_file* f) { auto* r = R (f); const int rc = r->pMethods ? r->pMethods->xClose (r) : SQLITE_OK; f->pMethods = nullptr; return rc; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    auto* s = (ShimFile*) f;
    if (s->kind == 1) mainDirty = true;
    if (s->kind == 2 && track && o == 0 && notDurable()) violation ("the WAL was restarted (header rewritten) while the database file held pages that are not durable");
    return R (f)->pMethods->xWrite (R (f), b, n, o);
}
int xTruncate (sqlite3_file* f, sqlite3_int64 sz)
{
    auto* s = (ShimFile*) f;
    if (s->kind == 2 && track && notDurable()) violation ("the WAL was truncated to " + std::to_string (sz) + " bytes while the database file held pages that are not durable");
    if (s->kind == 1) mainDirty = true;
    return R (f)->pMethods->xTruncate (R (f), sz);
}
int xSync (sqlite3_file* f, int fl)
{
    auto* s = (ShimFile*) f;
    if (s->kind == 1)
    {
        int a = failNext.load();
        while (a > 0 && ! failNext.compare_exchange_weak (a, a - 1)) {}
        if (a > 0 || failForever.load()) { ++failedSyncs; poisoned = true; return SQLITE_IOERR_FSYNC; }
    }
    const int rc = R (f)->pMethods->xSync (R (f), fl);
    if (rc == SQLITE_OK && s->kind == 1)
    {
        if (! poisoned.load()) { mainDirty = false; captureDurable (R (f)); }    // after a failure: nothing becomes durable
    }
    return rc;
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
    s->kind = (flags & SQLITE_OPEN_MAIN_DB) ? 1 : (flags & SQLITE_OPEN_WAL) ? 2 : 0;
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
    if (s->kind == 1) captureDurable (s->real);                 // what is on disk when the store opens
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
struct Installed
{
    bool ok = false;
    Installed()
    {
        sqlite3_initialize();
        if (! realVfs)
        {
            realVfs = sqlite3_vfs_find ("unix");
            if (! realVfs) realVfs = sqlite3_vfs_find (nullptr);
            if (! realVfs) return;
            shimVfs.iVersion = 2; shimVfs.szOsFile = (int) sizeof (ShimFile) + realVfs->szOsFile; shimVfs.mxPathname = realVfs->mxPathname;
            shimVfs.zName = "sld-r27-durable";
            shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
            shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
            shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
            shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        track = false; mainDirty = false; poisoned = false; failForever = false; violations = 0; failNext = 0; failedSyncs = 0;
        { std::lock_guard<std::mutex> g (mu); firstViolation.clear(); durableMain.clear(); }
        ok = sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
    }
    ~Installed()
    {
        track = false; failForever = false; failNext = 0;
        if (realVfs) sqlite3_vfs_register (realVfs, 1);
    }
};
} // namespace r27vfs

// the rows of a data folder as the BOOTSTRAP reads them (read only); -1 = refused
std::int64_t bootCount27 (const fsys::path& data, const std::string& who, std::string* info = nullptr)
{
    fs::RootRegistry reg; if (! reg.add ("data", s8 (data), fs::RootKind::Data).ok) return -1;
    store::Db s; std::string wi;
    const auto r = s.openSnapshot (reg, "data", "u.sqlite", &wi);
    if (info) *info = r.ok ? wi : r.message;
    if (! r.ok) return -1;
    return s.scalarInt ("SELECT count(*) FROM t WHERE who = ?", { who }).value_or (-2);
}
} // namespace

// R27-01. R26-05 added diagnose's post-check ("changed_during_check": "is the app running? close the app and run it again")
// but only on the path where the snapshot OPENED. A change by a running session DURING the snapshot's own reads ends earlier:
//  - streamed snapshot (stores above 256 MiB; forced here): the new per-read identity check (SnapSource::unchanged) makes
//    quick_check's reads fail -> openSnapshot refuses SQLITE_CORRUPT "snapshot_corrupt" (before R26: the store's change was
//    reported as store_changed_during_snapshot);
//  - image snapshot: checkUnchanged refuses "store_changed_during_snapshot".
// Diagnose maps every refusal except "store_in_use" to state "unreadable" -> "user_data_needs_attention" and advises
// --recover from the newest verified backup (which loses every change made since). POSIX only (Windows: share modes give
// "in_use"); on Linux diagnose has no running-session check (the StoreLock flock is not tested).
// The running session is simulated in-process: an AppModel saves one owner edit between diagnose's reads (the snapshot's
// test hook), exactly as a session of the app would commit at that moment.
// Required: a store that changes while it is checked is reported as changing/in use - never as damage, never with restore advice.
TEST (ReviewR27, DiagnoseOfALibraryChangedByARunningSessionNeverReportsDamageOrAdvisesARestore)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r27-01"));
    const auto data = base / "Data";
    app::AppModel m; std::string e;
    CHECK (m.open (s8 (data), SLD_TEST_WORKER_EXE, e));
    auto& db = m.userData().db();
    {   // a library with some content (a few MB) and a verified backup
        store::Db::Tx tx (db); CHECK (tx.active());
        for (int i = 0; i < 20000; ++i) db.run ("INSERT INTO tags (name) VALUES (?)", { "seed-" + std::to_string (i) + std::string (120, 'x') });
        CHECK (tx.commit().ok);
    }
    std::string be; const auto bk = m.backup (be);
    CHECK (! bk.empty());
    int edits = 0;
    for (const bool streamed : { true, false })
    {
        int calls = 0;
        store::Db::testBetweenSnapshotReads = [&]
        {   // the running session saves an owner edit while diagnose reads the user data (its first snapshot)
            if (calls++ == 0) CHECK (db.run ("INSERT INTO tags (name) VALUES (?)", { "live-edit-" + std::to_string (edits++) }).ok);
        };
        store::Db::testForceStreamedSnapshot = streamed;
        const auto d = app::diagnose (s8 (data), 3);
        store::Db::testForceStreamedSnapshot = false;
        store::Db::testBetweenSnapshotReads = nullptr;
        mj::Value rep; std::string pe; CHECK (mj::parse (d.json, rep, pe));
        const auto& ud = rep.get ("userdata");
        const std::string state = ud.get ("state").type == mj::Type::String ? ud.get ("state").s : "?";
        const std::string detail = ud.get ("detail").type == mj::Type::String ? ud.get ("detail").s : "";
        std::string adv; bool restoreAdvised = false;
        for (auto& a : d.advice) { adv += a + " || "; restoreAdvised |= a.find ("--recover") != std::string::npos; }
        const std::string tag = streamed ? "streamed" : "image";
        sldt::note (tag + "_userdata", "state " + state + (detail.empty() ? "" : " (" + detail + ")") + "; report state " + (rep.get ("state").type == mj::Type::String ? rep.get ("state").s : "?"));
        sldt::note (tag + "_advice", adv);
        CHECK (calls >= 1);                                                       // precondition: the session saved during the check
        CHECK (state == "changed_during_check" || state == "in_use");            // required: reported as changing / in use
        CHECK (detail.find ("corrupt") == std::string::npos);                     // never as damage
        CHECK (! restoreAdvised);                                                 // never a lossy restore of an intact library
        CHECK (! d.healthy);
    }
    {   // the same with the session saving continuously (an edit every ~2 ms) while the streamed snapshot is checked: the
        // change lands inside quick_check's reads (the R26-05 per-read check) - reported as damage ("snapshot_corrupt")
        std::atomic<bool> stop { false }; std::atomic<int> saved { 0 };
        std::thread w ([&] { while (! stop.load()) { if (db.run ("INSERT INTO tags (name) VALUES (?)", { "live-loop-" + std::to_string (saved.load()) }).ok) ++saved; std::this_thread::sleep_for (std::chrono::milliseconds (2)); } });
        std::this_thread::sleep_for (std::chrono::milliseconds (30));
        store::Db::testForceStreamedSnapshot = true;
        const auto d = app::diagnose (s8 (data), 3);
        store::Db::testForceStreamedSnapshot = false;
        stop = true; w.join();
        mj::Value rep; std::string pe; CHECK (mj::parse (d.json, rep, pe));
        const auto& ud = rep.get ("userdata");
        const std::string state = ud.get ("state").type == mj::Type::String ? ud.get ("state").s : "?";
        const std::string detail = ud.get ("detail").type == mj::Type::String ? ud.get ("detail").s : "";
        bool restoreAdvised = false; for (auto& a : d.advice) restoreAdvised |= a.find ("--recover") != std::string::npos;
        sldt::note ("streamed_continuous_userdata", "state " + state + (detail.empty() ? "" : " (" + detail + ")") + "; session saves during the check " + std::to_string (saved.load()) + "; restore advised: " + (restoreAdvised ? "yes" : "no"));
        CHECK (saved.load() > 0);
        CHECK (state == "changed_during_check" || state == "in_use");
        CHECK (detail.find ("corrupt") == std::string::npos);
        CHECK (! restoreAdvised);
    }
    std::error_code ec; fsys::remove_all (base, ec);
#else
    sldt::skip ("POSIX (no share-mode protection)");
#endif
}

// R27-02. R26-01's invariant: "database pages a deferred checkpoint copied without syncs are made durable before ANY
// truncation or restart of the WAL (explicit checkpoints, truncateNow, close) - the WAL holds their only durable copy until
// then". When that sync FAILS (syncDeferred: writes disabled, "database_sync_failed (disk full or I/O error)", whose refusal
// text tells the owner "restart the app (every completed save is intact)"), Db::close() runs flushDeferred() ->
// syncUnsyncedCheckpoint(), ignores its result, and sqlite3_close_v2's closing checkpoint finds every frame backfilled
// (nothing copied, so no database sync) and truncates the WAL (PERSIST_WAL + journal_size_limit=0). The pages whose sync
// failed now have no durable copy anywhere. Two variants: (a) the sync keeps failing; (b) it fails once and a retry reports
// success (POSIX writeback-error semantics: the failed pages are not written again) - then even ckptUnsynced is cleared.
// A power loss after the close (the "restart" the app asked for) loses acknowledged rows: an owner edit committed with
// synchronous=FULL and a background batch whose WAL sync had completed.
// Required: after a failed database sync the WAL is never truncated or restarted (also not at close); after a power loss
// every committed row is there.
TEST (ReviewR27, AFailedDatabaseSyncNeverLetsTheCloseTruncateTheWalThatHoldsTheOnlyDurableCopy)
{
#ifndef _WIN32
    for (const bool persistent : { true, false })
    {
        const std::string tag = persistent ? "persistent_failure" : "failure_then_retry_reports_success";
        r27vfs::Installed shim; CHECK (shim.ok); if (! shim.ok) return;
        const auto base = fsys::path (sldt::tempDir ("r27-02"));
        fsys::create_directories (base / "Data");
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Db db;
        CHECK (db.open (reg, "data", "u.sqlite").ok);
        CHECK (db.exec ("PRAGMA wal_autocheckpoint=20").ok);
        CHECK (db.exec ("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB)").ok);
        CHECK (db.enableCommitIntent().ok);
        {   // an acknowledged owner edit (synchronous=FULL)
            store::Db::Tx tx (db); CHECK (tx.active());
            CHECK (db.run ("INSERT INTO t (who, pad) VALUES ('owner', zeroblob (200))", {}).ok);
            CHECK (tx.commit().ok);
        }
        {   // a background batch exactly as Follow.cpp runs it, large enough that its checkpoint is due
            db.prearm();
            store::Db::Tx tx (db, store::Db::Tx::Sync::Deferred); CHECK (tx.active());
            for (int i = 0; i < 40; ++i) CHECK (db.run ("INSERT INTO t (who, pad) VALUES ('batch', zeroblob (3000))", {}).ok);
            CHECK (tx.commit().ok);
        }
        // the background thread's syncDeferred: WAL synced, checkpoint copied (syncs off), the database file's sync FAILS
        if (persistent) r27vfs::failForever = true; else r27vfs::failNext = 1;
        store::DbResult bg;
        std::thread t ([&] { bg = db.syncDeferred(); });
        t.join();
        const std::string disabled = db.writesDisabled();
        std::string durable; { std::lock_guard<std::mutex> g (r27vfs::mu); durable = r27vfs::durableMain; }
        r27vfs::track = true;
        // the owner restarts the app as told: the session closes the store
        db.close();
        std::error_code ec;
        const auto walAfterClose = fsys::file_size (base / "Data" / "u.sqlite-wal", ec);
        // a power loss after the close: the database file as last durably written, the WAL and record as they are
        const auto lost = base / "PowerLoss";
        putBytes27 (lost / "u.sqlite", durable);
        putBytes27 (lost / "u.sqlite-wal", bytesOf27 (base / "Data" / "u.sqlite-wal"));
        putBytes27 (lost / "u.sqlite-intent", bytesOf27 (base / "Data" / "u.sqlite-intent"));
        std::string info;
        const auto owner = bootCount27 (lost, "owner", &info), batch = bootCount27 (lost, "batch");
        sldt::note (tag + "_sync", std::string ("syncDeferred ") + (bg.ok ? "ok" : bg.message) + "; writes disabled: " + (disabled.empty() ? "no" : disabled) + "; failed database syncs " + std::to_string (r27vfs::failedSyncs.load()));
        sldt::note (tag + "_close", "WAL after close " + std::to_string ((long long) walAfterClose) + " B; violation: " + (r27vfs::violations.load() ? r27vfs::firstViolation : std::string ("none")));
        sldt::note (tag + "_after_power_loss", "owner rows " + std::to_string (owner) + " (committed 1), batch rows " + std::to_string (batch) + " (committed 40); bootstrap: " + info);
        CHECK (! bg.ok && ! disabled.empty());                                    // precondition: the failure was reported
        CHECK (r27vfs::violations.load() == 0);                                   // required: the WAL is not truncated over them
        CHECK (owner == 1);                                                       // required: no acknowledged edit lost
        CHECK (batch == 40);
        r27vfs::track = false;
        fsys::remove_all (base, ec);
    }
#else
    sldt::skip ("POSIX (durable-state model)");
#endif
}
