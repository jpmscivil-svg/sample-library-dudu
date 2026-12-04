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
#include <cstdio>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }

namespace watch
{
thread_local bool inCommit = false;
std::atomic<int> walSyncsInCommit { 0 }, walSyncs { 0 }, headersInCommit { 0 }, headers { 0 };
// N22 R29-01 (durably empty WAL): the WAL's length at its last sync, and the generations started without a synced header
std::int64_t walSyncedSize = -1;                   // -1: unknown (no sync seen yet on this file)
bool headerUnsynced = false, genOnEmpty = false;
int unsyncedHeadersOnNonEmptyWal = 0, unsyncedHeaders = 0;   // generations whose frame / truncation preceded the header's sync
struct Capture { std::string main, intent, walNow; bool taken = false; } cap;   // the files right before the opener's WAL sync
std::string mainPath;                              // "" = no capture
bool frameAfterHeader = false;                     // a frame written before the header's sync, not yet synced
sqlite3_vfs* realVfs = nullptr; sqlite3_vfs shimVfs {};
struct ShimFile { sqlite3_file base; bool wal; sqlite3_file* real() { return (sqlite3_file*) (this + 1); } };
sqlite3_io_methods methods {};
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real(); }
int xClose (sqlite3_file* f) { return R (f)->pMethods ? R (f)->pMethods->xClose (R (f)) : SQLITE_OK; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
std::string slurp (const std::string& p) { std::FILE* f = std::fopen (p.c_str(), "rb"); std::string b; if (! f) return b; char buf[65536]; size_t n; while ((n = std::fread (buf, 1, sizeof buf, f)) > 0) b.append (buf, n); std::fclose (f); return b; }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    if (((ShimFile*) f)->wal && o == 0 && n == 32)
    {   // a WAL header: a new generation
        ++headers; if (inCommit) ++headersInCommit;
        if (! headerUnsynced) genOnEmpty = walSyncedSize == 0;
        headerUnsynced = true;
    }
    else if (((ShimFile*) f)->wal && headerUnsynced && o >= 32)
    {   // a frame before the header was synced (only the opener does this)
        ++unsyncedHeaders; if (! genOnEmpty) ++unsyncedHeadersOnNonEmptyWal;
        headerUnsynced = false; frameAfterHeader = true;
    }
    return R (f)->pMethods->xWrite (R (f), b, n, o);
}
int xTruncate (sqlite3_file* f, sqlite3_int64 s)
{
    if (((ShimFile*) f)->wal && (headerUnsynced || frameAfterHeader) && ! genOnEmpty) ++unsyncedHeadersOnNonEmptyWal;   // old bytes cut before the header is durable
    return R (f)->pMethods->xTruncate (R (f), s);
}
int xSync (sqlite3_file* f, int fl)
{
    if (((ShimFile*) f)->wal)
    {
        ++walSyncs; if (inCommit) ++walSyncsInCommit;
        if (frameAfterHeader && ! cap.taken && ! mainPath.empty() && genOnEmpty)
        {   // the opener's state right before its sync: everything after the durable 0-byte WAL may be lost
            cap.main = slurp (mainPath); cap.intent = slurp (mainPath + "-intent"); cap.walNow = slurp (mainPath + "-wal"); cap.taken = true;
        }
        headerUnsynced = false; frameAfterHeader = false;
        const int rc = R (f)->pMethods->xSync (R (f), fl);
        sqlite3_int64 sz = -1; R (f)->pMethods->xFileSize (R (f), &sz); walSyncedSize = sz;
        return rc;
    }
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
        walSyncedSize = -1; headerUnsynced = false; genOnEmpty = false; frameAfterHeader = false; unsyncedHeadersOnNonEmptyWal = 0; unsyncedHeaders = 0; cap = Capture {}; mainPath.clear();
    }
    void stop() { if (realVfs) sqlite3_vfs_register (realVfs, 1); }
    ~Installed() { stop(); }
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

// R29-01 (as fixed): a generation whose header is not synced inside its first commit (the opener) only ever starts on a
// WAL whose zero length is durable - and every state a power loss can leave of that opener (header / frame each written
// or read back as zeros, the extension kept or not) opens, in the strict snapshot and in SQLite, as the last durable state
TEST (N22R, AnOpenerStartsOnlyOnADurablyEmptyWalAndEveryPowerLossStateOfItOpens)
{
    watch::Installed shim; CHECK (shim.ok);
    const auto base = fsys::path (sldt::tempDir ("n22-opener"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=8").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB)").ok);
    for (int i = 0; i < 6; ++i) CHECK (d.run ("INSERT INTO t (b) VALUES (randomblob (?))", { (std::int64_t) 3000 }).ok);   // UI saves
    const std::int64_t rowsBefore = d.scalarInt ("SELECT count(*) FROM t").value_or (-1);
    watch::mainPath = s8 (base / "Data" / "s.sqlite");
    int batches = 0;
    for (; batches < 40; ++batches)
    {
        d.prearm();
        store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
        CHECK (tx.active()); if (! tx.active()) break;
        CHECK (d.run ("INSERT INTO t (b) VALUES (randomblob (?))", { (std::int64_t) 3000 }).ok);
        CHECK (tx.commit().ok);
        CHECK (d.syncDeferred().ok);
    }
    sldt::note ("generations", std::to_string (watch::unsyncedHeaders) + " started with an unsynced header; on a WAL not durably empty: " + std::to_string (watch::unsyncedHeadersOnNonEmptyWal));
    CHECK (watch::unsyncedHeaders >= 2);
    CHECK (watch::unsyncedHeadersOnNonEmptyWal == 0);
    CHECK (watch::cap.taken);
    d.close();
    shim.stop();
    if (! watch::cap.taken) { fsys::remove_all (base, ec); return; }
    // the captured opener: main and record durable (synced before it), the WAL durably 0 bytes, its new bytes possibly lost
    const std::string& w = watch::cap.walNow;
    CHECK (w.size() > 32);
    const std::int64_t rowsAtCapture = [&] {   // the content before the opener (the batches before it are in the main file)
        const auto img = base / "Img0"; fsys::create_directories (img, ec);
        std::FILE* f = std::fopen (s8 (img / "s.sqlite").c_str(), "wb"); std::fwrite (watch::cap.main.data(), 1, watch::cap.main.size(), f); std::fclose (f);
        fs::RootRegistry r; r.add ("data", s8 (img), fs::RootKind::Data);
        store::Db s; if (! s.openSnapshot (r, "data", "s.sqlite").ok) return (std::int64_t) -1;
        return s.scalarInt ("SELECT count(*) FROM t").value_or (-1);
    }();
    CHECK (rowsAtCapture >= rowsBefore);
    struct Variant { const char* name; std::string wal; };
    const std::string zeros32 (32, '\0'), zerosF (w.size() - 32, '\0');
    const std::vector<Variant> vs {
        { "nothing kept (0 bytes)", "" },
        { "extension kept, all zeros", zeros32 + zerosF },
        { "header kept, frame zeros", w.substr (0, 32) + zerosF },
        { "header zeros, frame kept", zeros32 + w.substr (32) },
        { "only the header's length kept, zeros", zeros32 },
        { "only the header kept", w.substr (0, 32) },
        { "everything kept", w } };
    int ok = 0, i = 0;
    for (const auto& v : vs)
    {
        const auto img = base / ("Img" + std::to_string (++i)); fsys::create_directories (img, ec);
        auto put = [&] (const std::string& name, const std::string& b) { std::FILE* f = std::fopen (s8 (img / name).c_str(), "wb"); if (f) { if (! b.empty()) std::fwrite (b.data(), 1, b.size(), f); std::fclose (f); } };
        put ("s.sqlite", watch::cap.main); put ("s.sqlite-intent", watch::cap.intent); put ("s.sqlite-wal", v.wal);
        fs::RootRegistry r; CHECK (r.add ("data", s8 (img), fs::RootKind::Data).ok);
        std::string info, res;
        {
            store::Db s; const auto o = s.openSnapshot (r, "data", "s.sqlite", &info);
            std::int64_t n = -1; std::string ic;
            if (o.ok) { n = s.scalarInt ("SELECT count(*) FROM t").value_or (-1); std::vector<store::Row> rows; s.query ("PRAGMA quick_check", {}, rows); if (rows.size() == 1 && std::holds_alternative<std::string> (rows[0][0])) ic = std::get<std::string> (rows[0][0]); }
            res = o.ok ? "opened (" + info + "), rows " + std::to_string (n) + ", " + ic : "REFUSED " + o.message;
            CHECK (o.ok && n == rowsAtCapture && ic == "ok");
            if (o.ok && n == rowsAtCapture && ic == "ok") ++ok;
        }
        sqlite3* db = nullptr; std::int64_t sn = -1; std::string sic;
        if (sqlite3_open_v2 (s8 (img / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
        {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2 (db, "SELECT count(*) FROM t", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) sn = sqlite3_column_int64 (st, 0);
            sqlite3_finalize (st);
            if (sqlite3_prepare_v2 (db, "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) sic = (const char*) sqlite3_column_text (st, 0);
            sqlite3_finalize (st);
        }
        sqlite3_close (db);
        CHECK (sn == rowsAtCapture && sic == "ok");
        sldt::note (std::string ("state_") + std::to_string (i), std::string (v.name) + ": " + res + "; sqlite rows " + std::to_string (sn) + ", " + sic);
    }
    sldt::note ("states_opened", std::to_string (ok) + " of " + std::to_string (vs.size()));
    fsys::remove_all (base, ec);
}
