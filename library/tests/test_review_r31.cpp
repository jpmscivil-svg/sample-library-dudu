// Review R31 (independent, adversarial) of 6a330fe (on bc81357): R30-01 (a failed TRUNCATE in Db::openGeneration is no
// longer retried: genOpen cleared, the next write restarts over the old bytes with SQLite's own header sync, salt1 + 1)
// and R30-02 (rule R29-02 narrowed to one opener frame and to headers SQLite ignores).
//
// SQLite restarts the WAL IN MEMORY (walRestartHdr: salt1 + 1, mxFrame 0, nBackfill 0) BEFORE a TRUNCATE checkpoint's
// xTruncate. Every TRUNCATE attempt on such a WAL restarts it again (mxFrame == nBackfill == 0 still passes the "fully
// backfilled" test). The fix stops openGeneration's own retries, but two other TRUNCATE sites still compound with it:
// Db::checkpoint() (the UI's explicit checkpoint, AppModel.cpp:235/283) and - because its afterCheckpoint -> resync()
// sets genOpen again whatever the checkpoint returned - the next batch's openGeneration. Two consecutive failed
// truncations, with no commit between, are enough; the next write's header is then the record's salt1 + 2, and a crash
// (kill or power loss) right after that header's sync leaves an intact store the snapshot refuses. On 778910a (no
// openGeneration) the same two sequences restart only once (salt1 + 1) and the store opens.
//
// Technique: a VFS shim (no fsync interposition) fails the WAL's truncation to 0 bytes N times and, at the xSync of the
// WAL that follows a new 32-byte header write at offset 0 (SQLite's ff5be73dee header sync), copies the three files as
// they are (every write so far kept: a valid kill / power-loss state; the header is being made durable). The image is
// opened as the app opens it (Db::openSnapshot) and as SQLite does. Synthetic data only. Linux only.
#include "T.h"
#include "store/Db.h"
#include "fs/SafeWriter.h"
#include "sqlite3.h"
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string slurp (const std::string& p) { std::ifstream f (p, std::ios::binary); std::string b ((std::istreambuf_iterator<char> (f)), std::istreambuf_iterator<char>()); return b; }
void put (const fsys::path& p, const std::string& b) { std::ofstream f (p, std::ios::binary | std::ios::trunc); f.write (b.data(), (std::streamsize) b.size()); }
std::uint32_t be32 (const std::string& b, size_t o) { return o + 4 <= b.size() ? (std::uint32_t) (std::uint8_t) b[o] << 24 | (std::uint32_t) (std::uint8_t) b[o + 1] << 16 | (std::uint32_t) (std::uint8_t) b[o + 2] << 8 | (std::uint8_t) b[o + 3] : 0; }
std::string hex8 (std::uint32_t v) { char b[16]; std::snprintf (b, sizeof b, "%08x", v); return b; }
std::string recText (const std::string& r)
{
    if (r.size() < 64 || std::memcmp (r.data(), "SLDINT", 6) != 0) return "cleared";
    return std::string ("walEnd ") + std::to_string ((std::uint64_t) be32 (r, 16) << 32 | be32 (r, 20)) + ((be32 (r, 12) & 1) ? " hdr salt1 " + hex8 (be32 (r, 24)) : std::string (" no-hdr"));
}

namespace v31
{
sqlite3_vfs* realVfs = nullptr;
sqlite3_vfs shim {};
sqlite3_io_methods methods {};
std::string liveMain, liveWal, liveIntent;
std::atomic<int> failTruncToZero { 0 }, failTruncNonZero { 0 }, truncFailed { 0 };
struct Img { std::string where, main, wal, rec; };
std::vector<Img> kills;                               // live files at every sync while armed (kill states)
std::mutex mu;
bool headerPending = false, imageTaken = false, armed = false;
std::string imgMain, imgWal, imgRec;
struct Hdr { std::uint32_t salt1; std::string rec; };
std::vector<Hdr> headers;

struct ShimFile { sqlite3_file base; int kind; sqlite3_file* real() { return (sqlite3_file*) (this + 1); } };
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real(); }
int kindOf (sqlite3_file* f) { return ((ShimFile*) f)->kind; }

int xClose (sqlite3_file* f) { return R (f)->pMethods ? R (f)->pMethods->xClose (R (f)) : SQLITE_OK; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    const int rc = R (f)->pMethods->xWrite (R (f), b, n, o);
    if (rc == SQLITE_OK && kindOf (f) == 2 && o == 0 && n == 32 && armed)
    {
        std::lock_guard<std::mutex> g (mu);
        headers.push_back ({ be32 (std::string ((const char*) b, 32), 16), recText (slurp (liveIntent)) });
        headerPending = true;
    }
    return rc;
}
int xTruncate (sqlite3_file* f, sqlite3_int64 s)
{
    if (kindOf (f) == 2 && s == 0 && failTruncToZero.load() > 0) { --failTruncToZero; ++truncFailed; return SQLITE_IOERR_TRUNCATE; }
    if (kindOf (f) == 2 && s != 0 && failTruncNonZero.load() > 0) { --failTruncNonZero; ++truncFailed; return SQLITE_IOERR_TRUNCATE; }
    return R (f)->pMethods->xTruncate (R (f), s);
}
int xSync (sqlite3_file* f, int fl)
{
    if (kindOf (f) && armed && kills.size() < 40) { std::lock_guard<std::mutex> g (mu); kills.push_back ({ kindOf (f) == 1 ? "main sync" : "WAL sync", slurp (liveMain), slurp (liveWal), slurp (liveIntent) }); }
    if (kindOf (f) == 2 && armed)
    {
        std::lock_guard<std::mutex> g (mu);
        if (headerPending && ! imageTaken) { imgMain = slurp (liveMain); imgWal = slurp (liveWal); imgRec = slurp (liveIntent); imageTaken = true; }
        headerPending = false;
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
    auto* s = (ShimFile*) f; s->base.pMethods = nullptr; s->kind = 0;
    if (name) { const std::string n (name); if (n == liveMain && (flags & SQLITE_OPEN_MAIN_DB)) s->kind = 1; else if (n == liveWal && (flags & SQLITE_OPEN_WAL)) s->kind = 2; }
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
    explicit Installed (const fsys::path& dataDir)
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
            shim.iVersion = 2; shim.szOsFile = (int) sizeof (ShimFile) + realVfs->szOsFile; shim.mxPathname = realVfs->mxPathname;
            shim.zName = "sld-r31-shim";
            shim.xOpen = xOpen; shim.xDelete = xDelete; shim.xAccess = xAccess; shim.xFullPathname = xFullPathname;
            shim.xDlOpen = xDlOpen; shim.xDlError = xDlError; shim.xDlSym = xDlSym; shim.xDlClose = xDlClose;
            shim.xRandomness = xRandomness; shim.xSleep = xSleep; shim.xCurrentTime = xCurrentTime; shim.xGetLastError = xGetLastError;
            shim.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        const auto d = fsys::canonical (dataDir);
        liveMain = s8 (d / "s.sqlite"); liveWal = liveMain + "-wal"; liveIntent = liveMain + "-intent";
        failTruncToZero = 0; failTruncNonZero = 0; truncFailed = 0; kills.clear(); headerPending = imageTaken = armed = false; headers.clear();
        imgMain.clear(); imgWal.clear(); imgRec.clear();
        ok = sqlite3_vfs_register (&shim, 1) == SQLITE_OK;
    }
    void stop() { armed = false; failTruncToZero = 0; failTruncNonZero = 0; if (realVfs) sqlite3_vfs_register (realVfs, 1); }
    ~Installed() { stop(); }
};
} // namespace v31

// opens one image as the app does and as SQLite does; "" if it holds every acknowledged save (and nothing never attempted)
std::string evalImage (const fsys::path& dir, const std::string& mainB, const std::string& walB, const std::string& recB, long lo, long hi, std::string& info)
{
    std::error_code ec; fsys::remove_all (dir, ec); fsys::create_directories (dir, ec);
    put (dir / "s.sqlite", mainB); put (dir / "s.sqlite-wal", walB); put (dir / "s.sqlite-intent", recB);
    fs::RootRegistry r; r.add ("data", s8 (dir), fs::RootKind::Data);
    std::string res; std::int64_t sn = -1;
    {
        store::Db s;
        const auto o = s.openSnapshot (r, "data", "s.sqlite", &info);
        if (! o.ok) { info = "REFUSED " + o.message; res = "snapshot refused: " + o.message; }
        else
        {
            sn = s.scalarInt ("SELECT count(*) FROM t").value_or (-1);
            if (sn < lo || sn > hi) res = "snapshot rows " + std::to_string (sn) + " outside [" + std::to_string (lo) + ", " + std::to_string (hi) + "]";
        }
    }
    sqlite3* db = nullptr; std::int64_t qn = -1;
    if (sqlite3_open_v2 (s8 (dir / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
    { sqlite3_stmt* st = nullptr; if (sqlite3_prepare_v2 (db, "SELECT count(*) FROM t", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) qn = sqlite3_column_int64 (st, 0); sqlite3_finalize (st); }
    sqlite3_close (db);
    info += " | sqlite reads " + std::to_string (qn) + " rows";
    if (res.empty() && qn != sn) res = "sqlite reads " + std::to_string (qn) + ", the snapshot " + std::to_string (sn);
    return res;
}

void batch (store::Db& d, const std::string& who)
{   // the bounded apply's pattern: prearm without the connection, one deferred batch, its sync without it
    d.prearm();
    store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
    CHECK (tx.active());
    if (! tx.active()) { sldt::note ("begin_failed", tx.beginResult().message); return; }
    CHECK (d.run ("INSERT INTO t (who, pad) VALUES (?, randomblob (300))", { who }).ok);
    CHECK (tx.commit().ok);
    CHECK (d.syncDeferred().ok);
}

// order: 0 = UI checkpoint fails, then a batch (its opener's TRUNCATE fails);
//        1 = the batch's prearm (opener TRUNCATE fails), then a UI checkpoint fails, then a UI save;
//        2 = control: only the opener's TRUNCATE fails once, then the batch (the case 6a330fe fixed)
//        3 = control: only the UI checkpoint fails once, then a batch
void scenario (int order, int failures, const std::string& tag, int failNonZero = 0, bool informational = false)
{
#ifdef _WIN32
    (void) order; (void) failures; (void) failNonZero; (void) informational; sldt::skip ("Linux-only shim");
#else
    const auto base = fsys::path (sldt::tempDir ("r31-" + tag));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    v31::Installed sh (base / "Data"); CHECK (sh.ok);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=3").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;").ok);   // as the app
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB)").ok);
    for (int i = 0; i < 3; ++i) batch (d, "warm");
    // UI saves until the hook's checkpoint completes: the WAL holds a complete, checkpointed generation (genOpen)
    for (int i = 0; i < 3; ++i) CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui', randomblob (200))", {}).ok);
    CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui', randomblob (20000))", {}).ok);
    const long saved = d.scalarInt ("SELECT count(*) FROM t").value_or (-1);
    const std::string walBefore = slurp (v31::liveWal);
    sldt::note ("wal_before", std::to_string (walBefore.size()) + " bytes, salt1 " + hex8 (be32 (walBefore, 16)));
    v31::armed = true;
    v31::failTruncToZero = failures; v31::failTruncNonZero = failNonZero;
    std::string steps;
    if (order == 0)
    {
        const auto c = d.checkpoint(); steps += "UI checkpoint rc " + std::to_string (c.rc) + "; ";
        batch (d, "after"); steps += "batch; ";
    }
    else if (order == 1)
    {
        d.prearm(); steps += "prearm (opener); ";
        const auto c = d.checkpoint(); steps += "UI checkpoint rc " + std::to_string (c.rc) + "; ";
        CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui-after', randomblob (200))", {}).ok); steps += "UI save; ";
    }
    else if (order == 2) { batch (d, "after"); steps += "batch; "; }
    else if (order == 4)
    {   // two UI checkpoints (TRUNCATE) fail with no commit between, then a UI save - possible on 778910a too
        for (int k = 0; k < 2; ++k) { const auto c = d.checkpoint(); steps += "UI checkpoint rc " + std::to_string (c.rc) + "; "; }
        CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui-after', randomblob (200))", {}).ok); steps += "UI save; ";
    }
    else
    {
        const auto c = d.checkpoint(); steps += "UI checkpoint rc " + std::to_string (c.rc) + "; ";
        batch (d, "after"); steps += "batch; ";
    }
    v31::armed = false;
    sldt::note ("steps", steps + "truncations failed " + std::to_string (v31::truncFailed.load()) + "; writes disabled: '" + d.writesDisabled() + "'");
    bool saltSkip = false;
    for (auto& h : v31::headers)
    {
        sldt::note ("header", "salt1 " + hex8 (h.salt1) + ", record " + h.rec);
        if (h.rec != "cleared" && h.rec.find (" hdr salt1 ") != std::string::npos && h.salt1 != (std::uint32_t) std::stoul (h.rec.substr (h.rec.size() - 8), nullptr, 16) + 1u) saltSkip = true;
    }
    const long live = d.scalarInt ("SELECT count(*) FROM t").value_or (-1);
    d.close();
    sh.stop();
    // every kill state at a sync during the scenario, and the files the session leaves after close
    int killFailed = 0;
    for (size_t i = 0; i < v31::kills.size(); ++i)
    {
        std::string ki; const auto kr = evalImage (base / "Kill", v31::kills[i].main, v31::kills[i].wal, v31::kills[i].rec, saved, saved + 1, ki);
        if (! kr.empty()) { ++killFailed; if (killFailed <= 3) sldt::note ("kill_failure_" + std::to_string (i), v31::kills[i].where + ", WAL " + std::to_string (v31::kills[i].wal.size()) + " bytes, record " + recText (v31::kills[i].rec) + ": " + kr); }
    }
    std::string fi; const auto fr = evalImage (base / "Final", slurp (v31::liveMain), slurp (v31::liveWal), slurp (v31::liveIntent), live, live, fi);
    sldt::note ("kill_states", std::to_string (v31::kills.size()) + " opened, " + std::to_string (killFailed) + " refused/wrong; after close (" + std::to_string (live) + " rows live): " + (fr.empty() ? "opens" : fr));
    if (informational) { sldt::note ("informational", "not checked"); fsys::remove_all (base, ec); return; }
    CHECK (killFailed == 0);
    CHECK (fr.empty());
    if (! v31::imageTaken) { sldt::note ("crash_image", "none: no new header was synced"); CHECK (! saltSkip); fsys::remove_all (base, ec); return; }
    std::string info;
    const auto res = evalImage (base / "Img", v31::imgMain, v31::imgWal, v31::imgRec, saved, saved + 1, info);
    sldt::note ("crash_image", "kill/power loss right after the write's header sync: WAL " + std::to_string (v31::imgWal.size()) + " bytes (header salt1 "
                + hex8 (be32 (v31::imgWal, 16)) + "), record " + recText (v31::imgRec) + " -> " + info);
    if (! res.empty()) sldt::note ("crash_result", res);
    CHECK (res.empty());
    CHECK (! saltSkip);
    fsys::remove_all (base, ec);
#endif
}
} // namespace

// R31-01: a failed UI checkpoint (TRUNCATE: in-memory restart, salt1 + 1), then the next batch's opener TRUNCATE fails too
// (resync() re-armed genOpen; restart again: salt1 + 2). The batch's header is the record's + 2.
TEST (ReviewR31, AFailedUiCheckpointThenAFailedOpenerTruncateNeverLeaveAStoreTheAppRefuses) { scenario (0, 2, "ckpt-then-opener"); }

// R31-01: the batch's opener TRUNCATE fails (salt1 + 1, genOpen cleared), a UI checkpoint before the next write fails too
// (salt1 + 2). The next UI save's header is the record's + 2.
TEST (ReviewR31, AFailedOpenerTruncateThenAFailedUiCheckpointNeverLeaveAStoreTheAppRefuses) { scenario (1, 2, "opener-then-ckpt"); }

// controls (expected to pass on 6a330fe): one failed truncation, at either site
TEST (ReviewR31, ControlOneFailedOpenerTruncateThenABatchOpens) { scenario (2, 1, "control-opener"); }
TEST (ReviewR31, ControlOneFailedUiCheckpointThenABatchOpens) { scenario (3, 1, "control-ckpt"); }

// the question "a second failure of the in-commit journal_size_limit truncation": the opener's TRUNCATE fails once, the
// batch restarts over the old bytes (salt1 + 1) and its own truncation to the commit's end fails too; afterCall then
// drops the tail (truncateNow). Expected to hold.
TEST (ReviewR31, OpenerTruncateFailsThenTheBatchsInCommitTruncationFailsToo) { scenario (2, 1, "opener-then-incommit", 1); }

// calibration (informational, not a claim against 6a330fe): two failed UI checkpoints with no commit between compound
// the same way on 778910a - the class predates N22; what N22 adds is a second TRUNCATE site that runs without a commit
// before it (the opener), and resync() re-arming it after a failed checkpoint.
TEST (ReviewR31, InformationalTwoFailedUiCheckpointsThenAUiSave) { scenario (4, 2, "two-ckpts", 0, true); }
