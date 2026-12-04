// N22 (GPT N21 s.4, R25 replacement): the positive responsiveness test failed once in the full Release run of the
// integrated candidate (UI read 2505.9 ms against a 2500 ms injected stall) - the stalled commit was the FIRST commit of a
// WAL generation: SQLite writes and SYNCS the new WAL header inside that commit (sqlite3WalFrames, ticket ff5be73dee),
// and the onWal hook synced the restart's truncation - both under the shared connection (the R26 disclosure). This is the
// deterministic form: every deferred batch's commit is watched, and no WAL sync may happen inside it - including the
// batches that follow a complete checkpoint (each starts a new generation). Synthetic data only.
#include "T.h"
#include "store/Db.h"
#include "fs/SafeWriter.h"
#include "sqlite3.h"
#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }

namespace watch
{
thread_local bool inCommit = false;
std::atomic<int> walSyncsInCommit { 0 }, walSyncs { 0 }, headersInCommit { 0 }, headers { 0 };
sqlite3_vfs* realVfs = nullptr; sqlite3_vfs shimVfs {};
struct ShimFile { sqlite3_file base; bool wal; sqlite3_file* real() { return (sqlite3_file*) (this + 1); } };
sqlite3_io_methods methods {};
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real(); }
int xClose (sqlite3_file* f) { return R (f)->pMethods ? R (f)->pMethods->xClose (R (f)) : SQLITE_OK; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    if (((ShimFile*) f)->wal && o == 0 && n == 32) { ++headers; if (inCommit) ++headersInCommit; }   // a WAL header: a new generation
    return R (f)->pMethods->xWrite (R (f), b, n, o);
}
int xTruncate (sqlite3_file* f, sqlite3_int64 s) { return R (f)->pMethods->xTruncate (R (f), s); }
int xSync (sqlite3_file* f, int fl)
{
    if (((ShimFile*) f)->wal) { ++walSyncs; if (inCommit) ++walSyncsInCommit; }
    return R (f)->pMethods->xSync (R (f), fl);
}
int xFileSize (sqlite3_file* f, sqlite3_int64* s) { return R (f)->pMethods->xFileSize (R (f), s); }
int xLock (sqlite3_file* f, int l) { return R (f)->pMethods->xLock (R (f), l); }
int xUnlock (sqlite3_file* f, int l) { return R (f)->pMethods->xUnlock (R (f), l); }
int xCheckReserved (sqlite3_file* f, int* o) { return R (f)->pMethods->xCheckReservedLock (R (f), o); }
int xFileControl (sqlite3_file* f, int op, void* a) { return R (f)->pMethods->xFileControl (R (f), op, a); }
int xSectorSize (sqlite3_file* f) { return R (f)->pMethods->xSectorSize (R (f)); }
int xDevChar (sqlite3_file* f) { return R (f)->pMethods->xDeviceCharacteristics (R (f)); }
int xShmMap (sqlite3_file* f, int i, int s, int e, void volatile** p) { return R (f)->pMethods->xShmMap (R (f), i, s, e, p); }
int xShmLock (sqlite3_file* f, int o, int n, int fl) { return R (f)->pMethods->xShmLock (R (f), o, n, fl); }
void xShmBarrier (sqlite3_file* f) { R (f)->pMethods->xShmBarrier (R (f)); }
int xShmUnmap (sqlite3_file* f, int d) { return R (f)->pMethods->xShmUnmap (R (f), d); }
int xOpen (sqlite3_vfs*, sqlite3_filename name, sqlite3_file* f, int flags, int* out)
{
    auto* s = (ShimFile*) f;
    s->base.pMethods = nullptr;
    s->wal = (flags & SQLITE_OPEN_WAL) != 0;
    const int rc = realVfs->xOpen (realVfs, name, s->real(), flags, out);
    if (rc == SQLITE_OK && s->real()->pMethods) s->base.pMethods = &methods;
    return rc;
}
int xDelete (sqlite3_vfs*, const char* n, int d) { return realVfs->xDelete (realVfs, n, d); }
int xAccess (sqlite3_vfs*, const char* n, int fl, int* o) { return realVfs->xAccess (realVfs, n, fl, o); }
int xFullPathname (sqlite3_vfs*, const char* n, int k, char* o) { return realVfs->xFullPathname (realVfs, n, k, o); }
void* xDlOpen (sqlite3_vfs*, const char* n) { return realVfs->xDlOpen (realVfs, n); }
void xDlError (sqlite3_vfs*, int k, char* o) { realVfs->xDlError (realVfs, k, o); }
void (*xDlSym (sqlite3_vfs*, void* h, const char* s)) (void) { return realVfs->xDlSym (realVfs, h, s); }
void xDlClose (sqlite3_vfs*, void* h) { realVfs->xDlClose (realVfs, h); }
int xRandomness (sqlite3_vfs*, int n, char* o) { return realVfs->xRandomness (realVfs, n, o); }
int xSleep (sqlite3_vfs*, int us) { return realVfs->xSleep (realVfs, us); }
int xCurrentTime (sqlite3_vfs*, double* o) { return realVfs->xCurrentTime (realVfs, o); }
int xGetLastError (sqlite3_vfs*, int n, char* o) { return realVfs->xGetLastError (realVfs, n, o); }
int xCurrentTimeInt64 (sqlite3_vfs*, sqlite3_int64* o) { return realVfs->xCurrentTimeInt64 (realVfs, o); }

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
            methods.iVersion = 2; methods.xClose = xClose; methods.xRead = xRead; methods.xWrite = xWrite; methods.xTruncate = xTruncate;
            methods.xSync = xSync; methods.xFileSize = xFileSize; methods.xLock = xLock; methods.xUnlock = xUnlock;
            methods.xCheckReservedLock = xCheckReserved; methods.xFileControl = xFileControl; methods.xSectorSize = xSectorSize;
            methods.xDeviceCharacteristics = xDevChar; methods.xShmMap = xShmMap; methods.xShmLock = xShmLock;
            methods.xShmBarrier = xShmBarrier; methods.xShmUnmap = xShmUnmap;
            shimVfs.iVersion = 2; shimVfs.szOsFile = (int) sizeof (ShimFile) + realVfs->szOsFile; shimVfs.mxPathname = realVfs->mxPathname;
            shimVfs.zName = "sld-n22-commit-watch";
            shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
            shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
            shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
            shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        ok = sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
        walSyncsInCommit = 0; walSyncs = 0; headersInCommit = 0; headers = 0;
    }
    ~Installed() { if (realVfs) sqlite3_vfs_register (realVfs, 1); }
};
} // namespace watch
} // namespace

// the bounded apply's pattern (Tx Deferred, commit, then syncDeferred without the connection) over many WAL generations:
// a low auto-checkpoint threshold makes the deferred checkpoints complete often, so many batches come right after one
TEST (N22R, ADeferredBatchNeverSyncsTheWalInsideItsCommitWhenTheWalStartsANewGeneration)
{
    watch::Installed shim; CHECK (shim.ok);
    const auto base = fsys::path (sldt::tempDir ("n22-restart"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=16").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB)").ok);
    const int batches = 120, rowsPer = 4;
    int committed = 0;
    for (int i = 0; i < batches; ++i)
    {
        store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
        CHECK (tx.active());
        if (! tx.active()) { sldt::note ("begin_failed", tx.beginResult().message); break; }
        for (int k = 0; k < rowsPer; ++k) CHECK (d.run ("INSERT INTO t (b) VALUES (randomblob (?))", { (std::int64_t) 3000 }).ok);
        watch::inCommit = true;
        const auto r = tx.commit();
        watch::inCommit = false;
        CHECK (r.ok);
        if (r.ok) ++committed;
        CHECK (d.syncDeferred().ok);
    }
    sldt::note ("run", std::to_string (committed) + " deferred batches; WAL headers written " + std::to_string (watch::headers.load())
                + " (inside a batch's commit " + std::to_string (watch::headersInCommit.load()) + "); WAL syncs " + std::to_string (watch::walSyncs.load())
                + " (inside a batch's commit " + std::to_string (watch::walSyncsInCommit.load()) + ")");
    CHECK (committed == batches);
    CHECK (watch::headers.load() >= 3);                  // the case is exercised: the WAL started new generations during the run
    CHECK (watch::headersInCommit.load() == 0);          // ... never inside a batch's commit
    CHECK (watch::walSyncsInCommit.load() == 0);         // no WAL sync while a batch's commit holds the connection
    CHECK (d.scalarInt ("SELECT count(*) FROM t").value_or (-1) == batches * rowsPer);
    std::vector<store::Row> rows; CHECK (d.query ("PRAGMA integrity_check", {}, rows).ok);
    CHECK (rows.size() == 1 && ! rows[0].empty() && std::get<std::string> (rows[0][0]) == "ok");
    d.close();
    fsys::remove_all (base, ec);
}
