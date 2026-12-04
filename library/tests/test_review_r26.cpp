// Adversarial review R26 of 3ea48be (R25 fixes: deferred-sync batches, streamed bootstrap snapshot, zero-salt commit
// frames) on 01932e8 / 7ddf821 / 5440e2d / c77eb8f / 2f9b7f1 / 442234a, base 7ed01db. Synthetic data only (temp dirs,
// removed). Each test asserts REQUIRED behaviour: a failure is a defect.
//
//  * R26-01: an explicit checkpoint (Db::checkpoint / checkpointBounded - AppModel::addRoot calls it after its commit)
//    truncates the WAL over pages that a deferred checkpoint copied into the database file but has not yet synced
//    (ckptUnsynced is honoured only by armIfWriting): a power loss then loses committed (acknowledged) data
//  * R26-02: a deferred Tx that ends without a commit releases the connection (Tx::rollback unlocks) BEFORE it restores
//    synchronous=FULL / deferNext: a save in that moment commits unsynced (treated as a deferred batch), and a UI
//    transaction open when ~Tx restores makes "PRAGMA synchronous=FULL" fail -> writes disabled for the session
//  * R26-03: the record of a background batch is still armed (written + fdatasync'ed) UNDER the connection whenever a UI
//    write invalidated the prearm - the UI waits for a storage stall of the background batch
//  * R26-04 / R26-06: what held up (streamed snapshot = image for truncating/growing WALs; kills under concurrent UI saves
//    and deferred batches never lock out); R26-05: a verified streamed snapshot later serves unverified bytes (POSIX)
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "sqlite3.h"
#include "FaultVfs.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
using Clock = std::chrono::steady_clock;
double msSince (Clock::time_point a) { return std::chrono::duration<double, std::milli> (Clock::now() - a).count(); }

// ---- a SQLite VFS shim (default VFS while installed) that models what is DURABLE: the database file's content as of its
// last xSync, whether the WAL has writes not yet synced through SQLite, and any WAL truncation / restart made while the
// database file still has unsynced (checkpoint) writes. It can hold the database file's xSync on one thread (a storage
// stall in the background thread's sync, which runs WITHOUT the connection).
namespace r26vfs
{
struct ShimFile { sqlite3_file base; sqlite3_file* real; int kind; };     // kind: 1 main db, 2 wal, 0 other
sqlite3_vfs* realVfs = nullptr;
sqlite3_vfs shimVfs {};
sqlite3_io_methods shimMethods {};
std::atomic<bool> track { false }, mainDirty { false }, walDirty { false };
std::atomic<int> violations { 0 }, walSyncs { 0 }, mainSyncs { 0 };
std::mutex mu; std::string firstViolation, durableMain;
std::condition_variable cv; bool gateArmed = false, inGate = false, gateOpen = false; std::thread::id gateThread;
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real; }
void captureDurable (sqlite3_file* real)
{
    sqlite3_int64 sz = 0; if (real->pMethods->xFileSize (real, &sz) != SQLITE_OK) return;
    std::string b ((size_t) sz, '\0');
    if (sz > 0 && real->pMethods->xRead (real, b.data(), (int) sz, 0) != SQLITE_OK) return;
    std::lock_guard<std::mutex> g (mu); durableMain = std::move (b);
}
void violation (const std::string& what) { std::lock_guard<std::mutex> g (mu); if (violations++ == 0) firstViolation = what; }
int xClose (sqlite3_file* f) { auto* r = R (f); const int rc = r->pMethods ? r->pMethods->xClose (r) : SQLITE_OK; f->pMethods = nullptr; return rc; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    auto* s = (ShimFile*) f;
    if (s->kind == 1) mainDirty = true;
    if (s->kind == 2)
    {
        walDirty = true;
        if (track && o == 0 && mainDirty) violation ("the WAL was restarted (header rewritten) while the database file had unsynced checkpoint writes");
    }
    return R (f)->pMethods->xWrite (R (f), b, n, o);
}
int xTruncate (sqlite3_file* f, sqlite3_int64 sz)
{
    auto* s = (ShimFile*) f;
    if (s->kind == 2 && track && mainDirty) violation ("the WAL was truncated to " + std::to_string (sz) + " bytes while the database file had unsynced checkpoint writes");
    if (s->kind == 1) mainDirty = true;
    return R (f)->pMethods->xTruncate (R (f), sz);
}
int xSync (sqlite3_file* f, int fl)
{
    auto* s = (ShimFile*) f;
    if (s->kind == 1)
    {
        std::unique_lock<std::mutex> g (mu);
        if (gateArmed && std::this_thread::get_id() == gateThread)
        {
            gateArmed = false; inGate = true; cv.notify_all();
            cv.wait_for (g, std::chrono::seconds (20), [] { return gateOpen; });
            inGate = false;
        }
    }
    const int rc = R (f)->pMethods->xSync (R (f), fl);
    if (rc == SQLITE_OK && s->kind == 1) { ++mainSyncs; mainDirty = false; captureDurable (R (f)); }
    if (rc == SQLITE_OK && s->kind == 2) { ++walSyncs; walDirty = false; }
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
            realVfs = sqlite3_vfs_find (nullptr);
            if (! realVfs) return;
            shimVfs.iVersion = 2; shimVfs.szOsFile = (int) sizeof (ShimFile) + realVfs->szOsFile; shimVfs.mxPathname = realVfs->mxPathname;
            shimVfs.zName = "sld-r26-durable";
            shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
            shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
            shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
            shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        track = false; mainDirty = false; walDirty = false; violations = 0; walSyncs = 0; mainSyncs = 0;
        { std::lock_guard<std::mutex> g (mu); firstViolation.clear(); durableMain.clear(); gateArmed = inGate = gateOpen = false; }
        ok = sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
    }
    ~Installed()
    {
        { std::lock_guard<std::mutex> g (mu); gateArmed = false; gateOpen = true; } cv.notify_all();
        track = false;
        if (realVfs) sqlite3_vfs_register (realVfs, 1);
    }
};
} // namespace r26vfs

// ---- the product's own record syncs (Intent::writeRecord: ::fdatasync on the "-intent" file) are not SQLite I/O: they are
// observed by interposing fdatasync (pass-through unless a test arms it for one thread)
namespace r26sync
{
std::atomic<int> stallMs { 0 }, stallsLeft { 0 }, injected { 0 }, inBatchSyncs { 0 }, outsideSyncs { 0 };
std::atomic<bool> onlyInBatch { false }, counting { false };
std::atomic<std::thread::id> onThread {};
thread_local bool inBatch = false;
std::recursive_mutex* probeMu = nullptr;           // set: inBatch is decided by probing whether the connection is held
std::atomic<bool> uiHolding { false };
bool connectionHeldByCaller()
{
    if (! probeMu) return inBatch;
    bool held = false;
    std::thread p ([&] { if (probeMu->try_lock()) probeMu->unlock(); else held = ! uiHolding.load(); });
    p.join();
    return held;
}
#ifndef _WIN32
bool isIntent (int fd)
{
    char p[64]; std::snprintf (p, sizeof p, "/proc/self/fd/%d", fd);
    char t[2048]; const ssize_t n = ::readlink (p, t, sizeof t - 1);
    if (n <= 7) return false;
    t[n] = 0; return std::strcmp (t + n - 7, "-intent") == 0;
}
#endif
void reset() { probeMu = nullptr; uiHolding = false; stallMs = 0; stallsLeft = 0; injected = 0; inBatchSyncs = 0; outsideSyncs = 0; onlyInBatch = false; counting = false; onThread.store (std::thread::id()); }
} // namespace r26sync

std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void putBytes (const fsys::path& p, const std::string& b) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary | std::ios::trunc) << b; }

// a live store with the commit-intent record, like UserData (table t instead of the user-data schema)
struct LiveStore
{
    fsys::path base; fs::RootRegistry reg; store::Db db;
    explicit LiveStore (const std::string& tag, int autockpt = 0)
    {
        base = fsys::path (sldt::tempDir (tag)); fsys::create_directories (base / "Data");
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        CHECK (db.open (reg, "data", "u.sqlite").ok);
        if (autockpt > 0) CHECK (db.exec ("PRAGMA wal_autocheckpoint=" + std::to_string (autockpt)).ok);
        CHECK (db.exec ("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB)").ok);
        CHECK (db.enableCommitIntent().ok);
    }
    std::int64_t count (const std::string& who) { return db.scalarInt ("SELECT count(*) FROM t WHERE who = ?", { who }).value_or (-1); }
};

// the rows of a data folder as the BOOTSTRAP reads them (read only); -1 = refused
std::int64_t bootstrapCount (const fsys::path& data, const std::string& rel, const std::string& who, std::string* err = nullptr)
{
    fs::RootRegistry reg; if (! reg.add ("data", s8 (data), fs::RootKind::Data).ok) return -1;
    store::Db s; std::string wi;
    const auto r = s.openSnapshot (reg, "data", rel, &wi);
    if (! r.ok) { if (err) *err = r.message; return -1; }
    if (err) *err = wi;
    return s.scalarInt ("SELECT count(*) FROM t WHERE who = ?", { who }).value_or (-2);
}
} // namespace

#ifndef _WIN32
// interposed for the whole test executable (the product's Db.o resolves fdatasync here); pass-through unless armed
extern "C" int fdatasync (int fd)
{
    using F = int (*) (int);
    static F real = (F) ::dlsym (RTLD_NEXT, "fdatasync");
    if ((r26sync::counting.load() || r26sync::stallsLeft.load() > 0) && std::this_thread::get_id() == r26sync::onThread.load() && r26sync::isIntent (fd))
    {
        const bool under = r26sync::connectionHeldByCaller();
        if (r26sync::counting.load()) { if (under) ++r26sync::inBatchSyncs; else ++r26sync::outsideSyncs; }
        if (! r26sync::onlyInBatch.load() || under)
        {
            int a = r26sync::stallsLeft.load();
            while (a > 0 && ! r26sync::stallsLeft.compare_exchange_weak (a, a - 1)) {}
            if (a > 0) { ++r26sync::injected; std::this_thread::sleep_for (std::chrono::milliseconds (r26sync::stallMs.load())); }
        }
    }
    return real ? real (fd) : -1;
}
#endif

// R26-01. Design "R25 changes": "the WAL is never restarted over frames whose pages are not durable in the database file".
// Db::syncDeferred copies a due checkpoint with synchronous=OFF and syncs the database file WITHOUT the connection; until
// that sync completes only armIfWriting (a WRITE) honours ckptUnsynced. Db::checkpoint()/checkpointBounded() do not: a
// TRUNCATE checkpoint finds every frame already backfilled (no copy, so SQLite does not sync the database file) and
// truncates the WAL; resync() then syncs the truncation. A power loss in that moment leaves the database file without the
// copied pages (or torn) and an empty WAL: committed data - here an owner edit committed with synchronous=FULL - is lost.
// App path: AppModel::addRoot commits, releases the connection, then calls checkpoint() (AppModel.cpp:283); a background
// batch that commits and reaches its database sync in between (a storage stall keeps that sync long) is this sequence.
// Required: no WAL truncation/restart while copied pages are not durable; after a power loss every committed row is there.
TEST (ReviewR26, ExplicitCheckpointNeverTruncatesTheWalOverPagesNotYetDurableInTheDatabaseFile)
{
#ifndef _WIN32
    r26vfs::Installed shim; CHECK (shim.ok); if (! shim.ok) return;
    LiveStore S ("r26-01", 20);
    {   // an acknowledged owner edit (synchronous=FULL: durable in the WAL when commit() returns)
        store::Db::Tx tx (S.db); CHECK (tx.active());
        CHECK (S.db.run ("INSERT INTO t (who, pad) VALUES ('owner', zeroblob (200))", {}).ok);
        CHECK (tx.commit().ok);
    }
    {   // a background batch (as Follow.cpp runs it): deferred sync, large enough that its checkpoint is due
        S.db.prearm();
        store::Db::Tx tx (S.db, store::Db::Tx::Sync::Deferred); CHECK (tx.active());
        for (int i = 0; i < 40; ++i) CHECK (S.db.run ("INSERT INTO t (who, pad) VALUES ('batch', zeroblob (3000))", {}).ok);
        CHECK (tx.commit().ok);
    }
    r26vfs::track = true;
    // the background thread's syncDeferred: WAL sync, checkpoint copied (syncs off), then the database file's sync - which
    // meets a storage stall (held here) while the connection is free
    store::DbResult bgResult;
    std::thread bg ([&]
    {
        { std::lock_guard<std::mutex> g (r26vfs::mu); r26vfs::gateThread = std::this_thread::get_id(); r26vfs::gateArmed = true; }
        bgResult = S.db.syncDeferred();
    });
    bool stalled = false;
    { std::unique_lock<std::mutex> g (r26vfs::mu); stalled = r26vfs::cv.wait_for (g, std::chrono::seconds (10), [] { return r26vfs::inGate; }); }
    CHECK (stalled);
    const bool copiedNotDurable = r26vfs::mainDirty.load();
    // the UI thread: an explicit checkpoint (AppModel::addRoot after its commit)
    const auto c = S.db.checkpoint();
    const auto walNow = fsys::file_size (S.base / "Data" / "u.sqlite-wal");
    // a power loss NOW: the database file as last synced, the WAL as it is (its truncation was synced by Db::resync)
    std::string durable; { std::lock_guard<std::mutex> g (r26vfs::mu); durable = r26vfs::durableMain; }
    const auto lost = S.base / "PowerLoss";
    putBytes (lost / "u.sqlite", durable);
    putBytes (lost / "u.sqlite-wal", walNow == 0 ? std::string() : bytesOf (S.base / "Data" / "u.sqlite-wal"));
    putBytes (lost / "u.sqlite-intent", bytesOf (S.base / "Data" / "u.sqlite-intent"));
    { std::lock_guard<std::mutex> g (r26vfs::mu); r26vfs::gateOpen = true; } r26vfs::cv.notify_all();
    bg.join();
    std::string why;
    const auto owner = bootstrapCount (lost, "u.sqlite", "owner", &why), batch = bootstrapCount (lost, "u.sqlite", "batch");
    sldt::note ("sequence", std::string ("checkpoint copied by syncDeferred, database sync stalled: ") + (copiedNotDurable ? "pages NOT durable" : "durable")
                + "; Db::checkpoint rc " + std::to_string (c.rc) + " frames " + std::to_string (c.logFrames) + "/" + std::to_string (c.checkpointed) + "; WAL now " + std::to_string (walNow) + " B");
    sldt::note ("violation", r26vfs::violations.load() ? r26vfs::firstViolation : "none");
    sldt::note ("after_power_loss", "owner rows " + std::to_string (owner) + " (committed 1), batch rows " + std::to_string (batch) + " (committed 40); bootstrap: " + why);
    sldt::note ("live_store", "owner " + std::to_string (S.count ("owner")) + ", batch " + std::to_string (S.count ("batch")) + "; syncDeferred " + (bgResult.ok ? "ok" : bgResult.message));
    CHECK (copiedNotDurable);                                   // precondition: the deferred checkpoint's pages were not yet durable
    CHECK (r26vfs::violations.load() == 0);                     // required: the WAL is not truncated over them
    CHECK (owner == 1);                                         // required: a power loss loses no acknowledged edit
    CHECK (batch == 40);                                        // (the batch's WAL sync had completed: durable)
    std::error_code ec; fsys::remove_all (S.base, ec);
#else
    sldt::skip ("POSIX (durable-state model)");
#endif
}

// R26-02 (a). Db::Tx::rollback() releases the connection (its Release guard unlocks hold_) but synchronous=NORMAL and the
// intent's deferNext are restored only later, in ~Tx (restoreSync) - also on ~Tx's own path (`if (active_) rollback();
// restoreSync();`: every batch that ends without a commit - an error, a CAS replan, an exception, writes disabled).
// A save made by another owner of the connection in between is committed with synchronous=NORMAL AND treated as a
// deferred batch (no sync, record left armed, syncPending): an owner edit that returned OK is not durable.
// Required: once a Tx has released the connection, the connection's safety level is FULL and a save made then is durable.
TEST (ReviewR26, DeferredTxReleasesTheConnectionOnlyWithFullSyncRestored)
{
#ifndef _WIN32
    r26vfs::Installed shim; CHECK (shim.ok); if (! shim.ok) return;
    LiveStore S ("r26-02a");
    std::int64_t level = -1; bool ownerDurable = false; store::DbResult saved;
    {
        store::Db::Tx b (S.db, store::Db::Tx::Sync::Deferred); CHECK (b.active());
        CHECK (S.db.run ("INSERT INTO t (who, pad) VALUES ('batch', zeroblob (100))", {}).ok);
        CHECK (b.rollback().ok);                                 // the batch is abandoned; the connection is free again
        // a save in that moment (here on the same thread - in the app, the UI thread that was waiting for the lock)
        level = S.db.scalarInt ("PRAGMA synchronous").value_or (-1);
        saved = S.db.run ("INSERT INTO t (who, pad) VALUES ('owner', zeroblob (100))", {});
        ownerDurable = ! r26vfs::walDirty.load();
    }
    sldt::note ("released_connection", "synchronous " + std::to_string (level) + " (2 = FULL); owner save " + (saved.ok ? "OK" : saved.message)
                + ", its WAL frames " + (ownerDurable ? "synced at commit" : "NOT synced at commit"));
    CHECK (saved.ok);
    CHECK (level == 2);
    CHECK (ownerDurable);
    std::error_code ec; fsys::remove_all (S.base, ec);
#else
    sldt::skip ("POSIX");
#endif
}

// R26-02 (b). The same release-before-restore, with the UI thread inside its own transaction when the background thread's
// ~Tx restores: SQLite refuses "PRAGMA synchronous=FULL" inside a transaction ("Safety level may not be changed inside a
// transaction") -> restoreSync disables writes for the whole session ("synchronous_not_restored"); deferNext was already
// cleared, so the UI's commit (still synchronous=NORMAL) CLEARS the record while its frames are not synced: after a power
// loss, a WAL tail no record names (the lock-out shape). Required: writes stay enabled, and a cleared record never
// precedes the sync of the frames it stops naming.
TEST (ReviewR26, UiTransactionDuringADeferredTxTeardownKeepsWritesEnabledAndItsCommitDurable)
{
#ifndef _WIN32
    r26vfs::Installed shim; CHECK (shim.ok); if (! shim.ok) return;
    LiveStore S ("r26-02b");
    std::mutex m; std::condition_variable cv; int stage = 0;
    auto waitFor = [&] (int s) { std::unique_lock<std::mutex> g (m); return cv.wait_for (g, std::chrono::seconds (10), [&] { return stage >= s; }); };
    auto go = [&] (int s) { { std::lock_guard<std::mutex> g (m); stage = s; } cv.notify_all(); };
    std::thread bg ([&]
    {
        store::Db::Tx b (S.db, store::Db::Tx::Sync::Deferred);
        S.db.run ("INSERT INTO t (who, pad) VALUES ('batch', zeroblob (100))", {});
        b.rollback();                                            // e.g. a statement of the batch failed
        go (1);
        waitFor (2);
    });                                                          // ~Tx: restoreSync() without the connection
    CHECK (waitFor (1));
    bool recordClearedWhileUnsynced = false; store::DbResult uiCommit;
    {
        store::Db::Tx ui (S.db); CHECK (ui.active());            // the UI's save (e.g. addRoot / an owner edit)
        CHECK (S.db.run ("INSERT INTO t (who, pad) VALUES ('owner', zeroblob (100))", {}).ok);
        go (2);
        std::this_thread::sleep_for (std::chrono::milliseconds (300));   // the background thread leaves its scope meanwhile
        uiCommit = ui.commit();
        const auto rec = bytesOf (S.base / "Data" / "u.sqlite-intent");
        store::Db::IntentRecord r; const bool valid = rec.size() >= 64 && store::Db::parseIntent ((const std::uint8_t*) rec.data(), 64, r);
        recordClearedWhileUnsynced = ! valid && r26vfs::walDirty.load();
    }
    bg.join();
    const std::string disabled = S.db.writesDisabled();
    const auto later = S.db.run ("INSERT INTO t (who, pad) VALUES ('owner-later', zeroblob (10))", {});
    sldt::note ("ui_commit", (uiCommit.ok ? std::string ("OK") : uiCommit.message) + "; record " + (recordClearedWhileUnsynced ? "CLEARED while the commit's frames are not synced" : "consistent"));
    sldt::note ("writes_disabled", disabled.empty() ? "no" : disabled);
    sldt::note ("later_owner_save", later.ok ? "OK" : later.message);
    CHECK (uiCommit.ok);
    CHECK (disabled.empty());
    CHECK (later.ok);
    CHECK (! recordClearedWhileUnsynced);
    std::error_code ec; fsys::remove_all (S.base, ec);
#else
    sldt::skip ("POSIX");
#endif
}

// R26-03 (a). R25-01's fix arms the NEXT batch's record without the connection (Db::prearm), "used only if nothing was
// armed or committed meanwhile, otherwise the normal arm happens" - and the normal arm writes AND fdatasyncs the record
// while the background batch holds the connection. Any UI write between prearm and the batch's Tx (the UI's edit consumes
// the prearmed record, or bumps seq while prearm syncs) therefore puts a record sync of the background batch under the
// connection, and the UI waits for its storage stall (here: a READ, which needs no I/O at all). Required (R25-01): the UI
// does not wait for a storage stall in the background batch (bound: 300 ms, N20B's restored criterion).
TEST (ReviewR26, UiNeverWaitsForTheRecordSyncOfABackgroundBatch)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    auto run = [&] (bool uiWritesAfterPrearm, int& injected) -> double
    {
        LiveStore S (uiWritesAfterPrearm ? "r26-03a" : "r26-03a-control");
        double bgInsertMs = 0;
        r26sync::reset();
        std::mutex m; std::condition_variable cv; int stage = 0;
        auto waitFor = [&] (int s) { std::unique_lock<std::mutex> g (m); return cv.wait_for (g, std::chrono::seconds (10), [&] { return stage >= s; }); };
        auto go = [&] (int s) { { std::lock_guard<std::mutex> g (m); stage = s; } cv.notify_all(); };
        std::thread bg ([&]
        {
            S.db.prearm();                                       // Follow.cpp: right before the batch's Tx
            go (1); waitFor (2);
            r26sync::onThread.store (std::this_thread::get_id()); r26sync::stallMs = 1200; r26sync::stallsLeft = 1;
            go (3);                                              // (the record is armed by the Tx's BEGIN IMMEDIATE, under the connection)
            store::Db::Tx tx (S.db, store::Db::Tx::Sync::Deferred);
            const auto tb = Clock::now();
            for (int i = 0; i < 20; ++i) S.db.run ("INSERT INTO t (who, pad) VALUES ('batch', zeroblob (500))", {});
            bgInsertMs = msSince (tb);
            tx.commit();
            r26sync::stallsLeft = 0;
            S.db.syncDeferred();
        });
        waitFor (1);
        if (uiWritesAfterPrearm) CHECK (S.db.run ("INSERT INTO t (who, pad) VALUES ('owner', zeroblob (50))", {}).ok);   // an owner edit
        go (2); waitFor (3);
        std::this_thread::sleep_for (std::chrono::milliseconds (150));
        const auto t0 = Clock::now();
        S.db.scalarInt ("SELECT count(*) FROM t");               // a UI read of the user data
        const double w = msSince (t0);
        bg.join();
        injected = r26sync::injected.load();
        sldt::note (uiWritesAfterPrearm ? "bg_batch_statements_ms" : "bg_batch_statements_ms_control", std::to_string ((int) bgInsertMs));
        r26sync::reset();
        std::error_code ec; fsys::remove_all (S.base, ec);
        return w;
    };
    int injC = 0, inj = 0;
    const double control = run (false, injC);
    const double wait = run (true, inj);
    sldt::note ("control_no_ui_write", "record syncs stalled under the batch: " + std::to_string (injC) + "; UI read waited " + std::to_string ((int) control) + " ms");
    sldt::note ("ui_edit_between_prearm_and_tx", "record syncs stalled under the batch: " + std::to_string (inj) + "; UI read waited " + std::to_string ((int) wait) + " ms (stall 1200 ms)");
    CHECK (injC == 0 && control <= 300);
    CHECK (wait <= 300);
#else
    sldt::skip ("Release Linux (interposed fdatasync, timing)");
#endif
}

// R26-03 (b). The same, in the app's shape: the ApplyRunner applies a rename (as N20B / ReviewR25) while the UI loop edits
// every ~10 ms; counted: the runner's record syncs made while it holds the connection (inside a batch); a storage stall
// of 1200 ms is injected into the first such sync. Required: the UI's wait for the connection stays <= 300 ms.
namespace
{
fsys::path renameScenario (const std::string& tag, int n, int k)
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
} // namespace

TEST (ReviewR26, BackgroundApplyNeverArmsItsRecordUnderTheConnectionWhileTheUiEdits)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const int n = std::getenv ("R26_N") ? std::atoi (std::getenv ("R26_N")) : 30000;
    const auto base = renameScenario ("r26-03b", n, 2);
    fs::RootRegistry reg;
    CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
    store::Index idx; store::UserData ud;
    CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok); CHECK (scan::ensureIndexInstance (idx).ok);
    auto factory = [&] (std::string& e) -> std::unique_ptr<store::Index> { auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } x->db().exec ("PRAGMA query_only = 1"); return x; };
    r26sync::reset();
    r26sync::counting = true; r26sync::onlyInBatch = true; r26sync::stallMs = 1200; r26sync::stallsLeft = 1;
    r26sync::probeMu = &ud.db().ownership();
    std::vector<double> lockWait; int batches = 0; std::string error; int uiEdits = 0;
    {
        scan::ApplyRunner runner (ud, factory);
        runner.control.at = [&] (const char* p)
        {
            if (std::strcmp (p, "batch_begin") == 0) r26sync::onThread.store (std::this_thread::get_id());
        };
        runner.request();
        for (;;)
        {
            const auto c = Clock::now();
            {
                std::unique_lock<std::recursive_mutex> own (ud.db().ownership());
                r26sync::uiHolding = true;
                lockWait.push_back (msSince (c));
                ud.db().run ("INSERT INTO tags (name) VALUES (?)", { "owner-" + std::to_string (uiEdits++) });
                r26sync::uiHolding = false;
            }
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
            const auto st = runner.status();
            if (st.runs >= 1 && ! st.running && ! st.pending) { batches = st.last.batches; error = st.error; break; }
        }
        runner.stop();
    }
    const double mx = lockWait.empty() ? 0 : *std::max_element (lockWait.begin(), lockWait.end());
    const auto moved = ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location LIKE 'src:Pack (2026)/%'").value_or (-1);
    sldt::note ("apply", std::to_string (batches) + " batches, moved " + std::to_string (moved) + "/" + std::to_string (n) + (error.empty() ? "" : " error " + error) + "; UI edits " + std::to_string (uiEdits));
    sldt::note ("record_syncs_of_the_runner", "under the connection (the batch's Tx): " + std::to_string (r26sync::inBatchSyncs.load()) + ", without it (prearm): " + std::to_string (r26sync::outsideSyncs.load()));
    sldt::note ("stall_1200ms_injected", std::to_string (r26sync::injected.load()) + "; UI wait for the connection max " + std::to_string ((int) mx) + " ms");
    r26sync::reset();
    CHECK (moved == n && error.empty());
    CHECK (mx <= 300);
    std::error_code ec; fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (interposed fdatasync, timing)");
#endif
}

// R26-04 (held up?). The streamed bootstrap snapshot must hold exactly the image's pages: a WAL whose commit TRUNCATES the
// database (VACUUM: nTruncate < main pages, pages beyond it ignored), a WAL that GROWS it (pages beyond the main file),
// page 1 in the WAL, a later commit after both. Required: identical content, page count and integrity_check.
TEST (ReviewR26, StreamedSnapshotHoldsTheImagesPagesForTruncatingAndGrowingWals)
{
    const auto base = fsys::path (sldt::tempDir ("r26-04"));
    auto build = [&] (const std::string& name, bool vacuum)
    {
        const auto work = base / ("work-" + name); fsys::create_directories (work);
        sqlite3* db = nullptr; sqlite3_open (s8 (work / "s.sqlite").c_str(), &db);
        auto ex = [&] (const std::string& q) { char* e = nullptr; const int rc = sqlite3_exec (db, q.c_str(), nullptr, nullptr, &e); if (e) { sldt::note ("sql", e); sqlite3_free (e); } CHECK (rc == SQLITE_OK); };
        ex ("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB);");
        if (vacuum)
        {
            ex ("BEGIN; WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i < 600) INSERT INTO t (who, pad) SELECT 'v' || i, randomblob (2000) FROM c; COMMIT;");
            ex ("PRAGMA wal_checkpoint(TRUNCATE);");                     // all of it in the main file
            ex ("DELETE FROM t WHERE id % 10 != 0; VACUUM;");              // the WAL now shrinks the database
            ex ("INSERT INTO t (who, pad) VALUES ('after', randomblob (3000));");
        }
        else
        {
            ex ("INSERT INTO t (who, pad) VALUES ('first', randomblob (100)); PRAGMA wal_checkpoint(TRUNCATE);");
            ex ("BEGIN; WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i < 500) INSERT INTO t (who, pad) SELECT 'g' || i, randomblob (2500) FROM c; COMMIT;");
            ex ("UPDATE t SET who = 'first-changed' WHERE who = 'first';");
        }
        const auto data = base / ("Data-" + name); fsys::create_directories (data);
        fsys::copy_file (work / "s.sqlite", data / "userdata.sqlite");
        fsys::copy_file (work / "s.sqlite-wal", data / "userdata.sqlite-wal");
        sqlite3_close (db);
        return data;
    };
    for (const bool vac : { true, false })
    {
        const auto data = build (vac ? "vacuum" : "grow", vac);
        auto dump = [&] (bool streamed, std::string& info) -> std::string
        {
            fs::RootRegistry reg; CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
            store::Db s; store::Db::testForceStreamedSnapshot = streamed;
            const auto r = s.openSnapshot (reg, "data", "userdata.sqlite", &info);
            store::Db::testForceStreamedSnapshot = false;
            if (! r.ok) return "REFUSED " + r.message;
            std::vector<store::Row> rows; s.query ("SELECT id, who, hex (pad) FROM t ORDER BY id", {}, rows);
            std::ostringstream o;
            o << "pages " << s.scalarInt ("PRAGMA page_count").value_or (-1) << " freelist " << s.scalarInt ("PRAGMA freelist_count").value_or (-1) << " rows " << rows.size() << "\n";
            for (auto& r2 : rows) o << std::get<std::int64_t> (r2[0]) << "|" << std::get<std::string> (r2[1]) << "|" << std::get<std::string> (r2[2]) << "\n";
            std::vector<store::Row> ic; s.query ("PRAGMA integrity_check", {}, ic);
            o << "integrity " << (ic.empty() ? std::string ("?") : std::get<std::string> (ic[0][0]));
            return o.str();
        };
        std::string i1, i2;
        const auto img = dump (false, i1), str = dump (true, i2);
        sldt::note (vac ? "vacuum_image" : "grow_image", img.substr (0, img.find ('\n')) + " | " + i1 + " | main " + std::to_string (fsys::file_size (data / "userdata.sqlite")) + " B");
        sldt::note (vac ? "vacuum_streamed" : "grow_streamed", str.substr (0, str.find ('\n')) + " | " + i2);
        CHECK (img.rfind ("REFUSED", 0) != 0);
        CHECK (img == str);
    }
    std::error_code ec; fsys::remove_all (base, ec);
}

// R26-05. The streamed snapshot keeps reading the files AFTER its "unchanged" check (4 MiB cache): on POSIX nothing stops
// another process from writing them meanwhile (Windows: the held handles deny writers). AppModel re-checks the store's
// fingerprint before the writable open, but --diagnose reports roots, quick_check and counts read from the snapshot
// without any later check. Required: a snapshot that opened (verified) serves the verified bytes or fails - never bytes
// written after the check.
TEST (ReviewR26, VerifiedStreamedSnapshotNeverServesBytesWrittenAfterItsCheck)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r26-05"));
    auto build = [&] (const fsys::path& p, char c)
    {
        fsys::create_directories (p.parent_path());
        sqlite3* db = nullptr; sqlite3_open (s8 (p).c_str(), &db);
        const std::string who (8, c);
        const std::string q = "PRAGMA journal_mode=WAL; CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB);"
                              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 6000) INSERT INTO t (who, pad) SELECT '" + who + "', zeroblob (2000) FROM n;"
                              "PRAGMA wal_checkpoint(TRUNCATE);";
        CHECK (sqlite3_exec (db, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close (db);
    };
    build (base / "Data" / "userdata.sqlite", 'a');
    build (base / "Other" / "userdata.sqlite", 'b');                 // same layout, other text
    std::error_code ec; fsys::remove (base / "Data" / "userdata.sqlite-wal", ec);
    CHECK (fsys::file_size (base / "Data" / "userdata.sqlite") == fsys::file_size (base / "Other" / "userdata.sqlite"));
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db s; store::Db::testForceStreamedSnapshot = true;
    const auto r = s.openSnapshot (reg, "data", "userdata.sqlite");
    store::Db::testForceStreamedSnapshot = false;
    CHECK (r.ok);
    {   // another process rewrites the file in place (same inode) after the check
        const auto other = bytesOf (base / "Other" / "userdata.sqlite");
        const int fd = ::open (s8 (base / "Data" / "userdata.sqlite").c_str(), O_WRONLY);
        CHECK (fd >= 0);
        if (fd >= 0) { CHECK (::pwrite (fd, other.data(), other.size(), 0) == (ssize_t) other.size()); ::close (fd); }
    }
    const auto a = s.scalarInt ("SELECT count(*) FROM t WHERE who = 'aaaaaaaa'").value_or (-1);
    const auto b = s.scalarInt ("SELECT count(*) FROM t WHERE who = 'bbbbbbbb'").value_or (-1);
    sldt::note ("after_rewrite", "verified rows 'a' " + std::to_string (a) + ", unverified rows 'b' served " + std::to_string (b));
    CHECK (b <= 0);
    s.close();
    fsys::remove_all (base, ec);
#else
    sldt::skip ("POSIX (no share-mode protection)");
#endif
}

// R26-06 (held up?). Kills at random WAL writes while a UI thread saves (synchronous=FULL, sometimes an explicit TRUNCATE
// checkpoint) and a background thread runs deferred batches exactly as Follow.cpp does (prearm, Tx Deferred, commit,
// syncDeferred) with frequent deferred checkpoints and WAL restarts. Required: the bootstrap never refuses (no lock-out),
// every acknowledged save is present, every batch is all or nothing.
TEST (ReviewR26, KillsDuringConcurrentUiSavesAndDeferredBatchesNeverLockOutOrLoseAcknowledgedSaves)
{
#if defined(__linux__)
    const auto base = fsys::path (sldt::tempDir ("r26-06"));
    std::error_code ec;
    { LiveStore seed ("r26-06-seed"); seed.db.close(); fsys::copy (seed.base / "Data", base / "Seed", fsys::copy_options::recursive, ec); fsys::remove_all (seed.base, ec); }
    auto child = [&] (const fsys::path& data, std::int64_t k, std::int64_t torn) -> int
    {
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            if (! sldt::faultvfs::install()) ::_exit (1);
            auto& f = sldt::faultvfs::config();
            fs::RootRegistry reg; if (! reg.add ("data", s8 (data), fs::RootKind::Data).ok) ::_exit (2);
            store::Db db; if (! db.open (reg, "data", "u.sqlite").ok) ::_exit (3);
            if (! db.exec ("PRAGMA wal_autocheckpoint=30").ok || ! db.enableCommitIntent().ok) ::_exit (4);
            const int ack = ::open (s8 (data / "ack.txt").c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (k > 0) { f.exitAtWalWrite.store (f.walWrites.load() + k); f.exitAfterBytes.store (torn); }
            const auto w0 = f.walWrites.load();
            std::thread bg ([&]
            {
                const std::string pad (1500, 'b');
                for (int i = 0; i < 30; ++i)
                {
                    db.prearm();
                    store::Db::Tx tx (db, store::Db::Tx::Sync::Deferred);
                    if (! tx.active()) continue;
                    for (int j = 0; j < 12; ++j) db.run ("INSERT INTO t (who, pad) VALUES (?, ?)", { "B" + std::to_string (i), pad });
                    if (tx.commit().ok) { const std::string l = "B " + std::to_string (i) + "\n"; if (::write (ack, l.data(), l.size()) < 0) {} }
                    db.syncDeferred();
                }
            });
            const std::string upad (300, 'u');
            for (int u = 0; u < 120; ++u)
            {
                if (db.run ("INSERT INTO t (who, pad) VALUES (?, ?)", { "U" + std::to_string (u), upad }).ok) { const std::string l = "U " + std::to_string (u) + "\n"; if (::write (ack, l.data(), l.size()) < 0) {} }
                if (u % 37 == 36) db.checkpoint();
                std::this_thread::sleep_for (std::chrono::microseconds (300));
            }
            bg.join();
            std::ofstream (data / "writes.txt") << (f.walWrites.load() - w0);
            ::_exit (0);
        }
        int st = 0; ::waitpid (pid, &st, 0);
        return WIFEXITED (st) ? WEXITSTATUS (st) : -1;
    };
    std::int64_t total = 0;
    { const auto dry = base / "Dry"; fsys::copy (base / "Seed", dry, fsys::copy_options::recursive, ec); CHECK_EQ (child (dry, 0, -1), 0); std::ifstream (dry / "writes.txt") >> total; fsys::remove_all (dry, ec); }
    CHECK (total > 50);
    const int runs = std::getenv ("R26_KILLS") ? std::atoi (std::getenv ("R26_KILLS")) : 60;
    int kills = 0, refused = 0, lost = 0, partial = 0; std::string firstBad;
    std::uint64_t rng = 0x2606u;
    for (int t = 0; t < runs; ++t)
    {
        rng = rng * 6364136223846793005ull + 1442695040888963407ull;
        const std::int64_t k = 1 + (std::int64_t) ((rng >> 33) % (std::uint64_t) std::max<std::int64_t> (1, total));
        const std::int64_t torn = (t % 3 == 0) ? (std::int64_t) ((rng >> 17) % 4096) : -1;
        const auto data = base / "K";
        fsys::remove_all (data, ec); fsys::copy (base / "Seed", data, fsys::copy_options::recursive, ec);
        const int rc = child (data, k, torn);
        if (rc != 9) continue;
        ++kills;
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        store::Db s; std::string wi;
        const auto r = s.openSnapshot (reg, "data", "u.sqlite", &wi);
        if (! r.ok) { ++refused; if (firstBad.empty()) firstBad = "k=" + std::to_string (k) + " torn " + std::to_string (torn) + ": REFUSED " + r.message; continue; }
        std::ifstream in (data / "ack.txt"); std::string kind; int idx = 0;
        while (in >> kind >> idx)
        {
            const auto n = s.scalarInt ("SELECT count(*) FROM t WHERE who = ?", { kind + std::to_string (idx) }).value_or (-1);
            if (n != (kind == "B" ? 12 : 1)) { ++lost; if (firstBad.empty()) firstBad = "k=" + std::to_string (k) + ": acknowledged " + kind + std::to_string (idx) + " has " + std::to_string (n) + " rows"; }
        }
        std::vector<store::Row> per; s.query ("SELECT who, count(*) FROM t WHERE who LIKE 'B%' GROUP BY who", {}, per);
        for (auto& p : per) if (std::get<std::int64_t> (p[1]) != 12) { ++partial; if (firstBad.empty()) firstBad = "k=" + std::to_string (k) + ": partial batch " + std::get<std::string> (p[0]); }
    }
    sldt::note ("kills", std::to_string (kills) + " of " + std::to_string (runs) + " runs killed (WAL writes per run ~" + std::to_string (total) + "); refused " + std::to_string (refused)
                + ", acknowledged lost " + std::to_string (lost) + ", partial batches " + std::to_string (partial) + (firstBad.empty() ? "" : "; first: " + firstBad));
    CHECK (kills > runs / 2);
    CHECK (refused == 0);
    CHECK (lost == 0);
    CHECK (partial == 0);
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Linux (fork)");
#endif
}
