// Review R29 (independent, adversarial) of 8d0e367 "N22: a deferred batch is never the first commit of a WAL generation".
// Focus: the content-neutral opener commit (PRAGMA user_version = same, synchronous=OFF) that Db::prearm / Tx(Deferred)
// make as the first commit of each WAL generation. SQLite syncs a new WAL header BEFORE any frame of that generation is
// written and before journal_size_limit truncates the old generation (sqlite3WalFrames: "Otherwise an out-of-order write
// following a WAL restart could result in database corruption", ticket ff5be73dee) - unless synchronous=OFF. The opener
// runs at synchronous=OFF, so nothing orders its header write against its frame write and the truncation.
// These tests watch the WAL through a VFS shim and build the file states a power loss can leave (unsynced writes lost,
// a metadata change - truncation / extension - kept), then open them as the app does (Db::openSnapshot) and as SQLite does.
// Synthetic data only.
//
// v2 (R29 addendum, after bc81357): the invariant test is narrowed to what R29-01 is about. A frame write or truncation
// before a new header is synced is a hazard only when OLD bytes of the WAL can survive a power loss and be misread: a
// generation that starts on a WAL whose ZERO LENGTH WAS DURABLE (an observed xSync of the WAL at 0 bytes, nothing written
// since) has no old bytes, so its unsynced header/frames can only leave an empty or partial new generation (the zero/
// garbage-header shape is R29-02's, checked by the snapshot test below). The crash-image tests are unchanged.
// Limitation: only syncs made through SQLite's file object (xSync) are seen; a WAL made empty and synced through the
// product's own handle (Intent::syncWal) is NOT recognised as durably empty, so the test stays conservative there.
#include "T.h"
#include "store/Db.h"
#include "fs/SafeWriter.h"
#include "sqlite3.h"
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }

void writeAll (const fsys::path& p, const std::vector<char>& b)
{
    std::ofstream f (p, std::ios::binary | std::ios::trunc); f.write (b.data(), (std::streamsize) b.size());
}

namespace pl   // power-loss watch of the -wal file
{
sqlite3_vfs* realVfs = nullptr; sqlite3_vfs shimVfs {};
struct ShimFile { sqlite3_file base; bool wal; sqlite3_file* real() { return (sqlite3_file*) (this + 1); } };
sqlite3_io_methods methods {};
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real(); }

// state
bool headerUnsynced = false;                 // a WAL header was written and no xSync of the WAL followed yet
bool durablyEmpty = false;                   // v2: an xSync of the WAL was observed at 0 bytes and nothing was written since
bool genOnDurablyEmpty = false;              // v2: the unsynced header was written into a durably empty WAL
std::atomic<int> framesOnDurablyEmpty { 0 }; // v2: frame writes before the header sync, allowed (durably empty WAL)
std::atomic<int> framesBeforeHeaderSync { 0 }, truncsBeforeHeaderSync { 0 }, headerWrites { 0 };
std::vector<char> walBeforeHeader;           // the WAL's bytes right before the (unsynced) header write
fsys::path dbFile, crashDir;                 // the live store; where a crash image is built
bool crashBuilt = false; std::string crashKind;
std::int64_t crashWalSize = -1;
enum class Mode { None, TruncationKept, ExtensionKept } mode = Mode::None;
int crashAtTruncation = 1;                   // TruncationKept: the image is built at this unsynced-header truncation

std::vector<char> readFile (sqlite3_file* f)
{
    sqlite3_int64 sz = 0; R (f)->pMethods->xFileSize (R (f), &sz);
    std::vector<char> b ((size_t) sz);
    if (sz > 0) R (f)->pMethods->xRead (R (f), b.data(), (int) sz, 0);
    return b;
}
void buildCrash (const std::vector<char>& wal, const char* kind)
{   // the files as a power loss leaves them: the main file and the record as they are now (both were synced before the
    // opener - the record by prearm, the main file by the checkpoint that allowed the restart), the WAL as given
    if (crashBuilt || crashDir.empty()) return;
    std::error_code ec; fsys::create_directories (crashDir, ec);
    fsys::copy_file (dbFile, crashDir / dbFile.filename(), fsys::copy_options::overwrite_existing, ec);
    fsys::copy_file (fsys::path (s8 (dbFile) + "-intent"), crashDir / (dbFile.filename().string() + "-intent"), fsys::copy_options::overwrite_existing, ec);
    writeAll (crashDir / (dbFile.filename().string() + "-wal"), wal);
    crashBuilt = true; crashKind = kind; crashWalSize = (std::int64_t) wal.size();
}

int xClose (sqlite3_file* f) { return R (f)->pMethods ? R (f)->pMethods->xClose (R (f)) : SQLITE_OK; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    if (((ShimFile*) f)->wal)
    {
        if (o == 0 && n == 32)
        {
            ++headerWrites;
            if (! headerUnsynced) { walBeforeHeader = readFile (f); genOnDurablyEmpty = durablyEmpty && walBeforeHeader.empty(); }
            headerUnsynced = true;
        }
        else if (o >= 32 && headerUnsynced) { if (genOnDurablyEmpty) ++framesOnDurablyEmpty; else ++framesBeforeHeaderSync; }
        durablyEmpty = false;
    }
    return R (f)->pMethods->xWrite (R (f), b, n, o);
}
int xTruncate (sqlite3_file* f, sqlite3_int64 s)
{
    if (((ShimFile*) f)->wal && headerUnsynced)
    {
        sqlite3_int64 cur = 0; R (f)->pMethods->xFileSize (R (f), &cur);
        if (s < cur && ! genOnDurablyEmpty)
        {
            ++truncsBeforeHeaderSync;
            if (mode == Mode::TruncationKept && truncsBeforeHeaderSync.load() == crashAtTruncation)
            {   // power loss: the truncation (metadata) is durable, the header and frame writes since the last sync are not
                auto w = walBeforeHeader; w.resize ((size_t) std::min<sqlite3_int64> ((sqlite3_int64) w.size(), s));
                buildCrash (w, "old WAL bytes, truncated by the opener (its header and frame writes lost)");
            }
        }
    }
    return R (f)->pMethods->xTruncate (R (f), s);
}
int xSync (sqlite3_file* f, int fl)
{
    if (((ShimFile*) f)->wal && ! headerUnsynced)
    {   // v2: a sync of an empty WAL makes its zero length durable
        sqlite3_int64 cur = -1; R (f)->pMethods->xFileSize (R (f), &cur);
        if (cur == 0) durablyEmpty = true;
    }
    if (((ShimFile*) f)->wal && headerUnsynced)
    {
        if (mode == Mode::ExtensionKept && walBeforeHeader.empty())
        {   // power loss (NTFS: the new end of file logged, the data never written - read back as zeros)
            sqlite3_int64 cur = 0; R (f)->pMethods->xFileSize (R (f), &cur);
            buildCrash (std::vector<char> ((size_t) cur, 0), "empty WAL extended by the opener, its data not written (zeros)");
        }
        headerUnsynced = false;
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
    explicit Installed (Mode m)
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
            shimVfs.zName = "sld-r29-powerloss";
            shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
            shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
            shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
            shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        headerUnsynced = false; durablyEmpty = false; genOnDurablyEmpty = false; framesOnDurablyEmpty = 0; framesBeforeHeaderSync = 0; truncsBeforeHeaderSync = 0; headerWrites = 0;
        walBeforeHeader.clear(); crashBuilt = false; crashAtTruncation = 1; crashKind.clear(); crashWalSize = -1; mode = m;
        ok = sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
    }
    void stop() { mode = Mode::None; if (realVfs) sqlite3_vfs_register (realVfs, 1); }
    ~Installed() { stop(); }
};
} // namespace pl

// the value as SQLite itself recovers the files (a private copy: recovery may write)
std::string sqliteReads (const fsys::path& dir, const std::string& name, std::string& integrity)
{
    const auto cp = dir / "sqlite-view"; std::error_code ec; fsys::remove_all (cp, ec); fsys::create_directories (cp, ec);
    for (auto sfx : { "", "-wal" }) fsys::copy_file (dir / (name + sfx), cp / (name + sfx), ec);
    sqlite3* db = nullptr; std::string v = "<open failed>";
    if (sqlite3_open_v2 (s8 (cp / name).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK || db)
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2 (db, "SELECT v FROM t WHERE id = 1", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW)
            v = (const char*) sqlite3_column_text (st, 0);
        else v = std::string ("<error: ") + sqlite3_errmsg (db) + ">";
        sqlite3_finalize (st);
        if (sqlite3_prepare_v2 (db, "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW)
            integrity = (const char*) sqlite3_column_text (st, 0);
        sqlite3_finalize (st);
    }
    sqlite3_close (db);
    return v;
}

// the bounded apply's pattern: prearm (without the connection), one deferred batch, its sync without the connection
void oneBatch (store::Db& d, const std::string& row)
{
    d.prearm();
    store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
    CHECK (tx.active());
    if (! tx.active()) { sldt::note ("begin_failed", tx.beginResult().message); return; }
    CHECK (d.run ("INSERT INTO log (s) VALUES (?)", { row }).ok);
    CHECK (tx.commit().ok);
    CHECK (d.syncDeferred().ok);
}
} // namespace

// R29-01 (invariant, v2): no frame of a WAL generation is written, and the WAL is never truncated, before that
// generation's header is durable - UNLESS the generation started on a durably empty WAL (no old bytes to revive).
// Fails on 8d0e367 (openers restart over the old generation); passes on 778910a (SQLite syncs every header).
TEST (ReviewR29, AWalGenerationOverOldBytesIsNeverWrittenOrTruncatedBeforeItsHeaderIsSynced)
{
    pl::Installed shim (pl::Mode::None); CHECK (shim.ok);
    const auto base = fsys::path (sldt::tempDir ("r29-inv"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=8").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("CREATE TABLE log (id INTEGER PRIMARY KEY, s TEXT)").ok);
    for (int i = 0; i < 40; ++i) oneBatch (d, "row " + std::to_string (i) + std::string (900, 'x'));
    sldt::note ("wal", "headers written " + std::to_string (pl::headerWrites.load()) + "; frame writes before the header was synced "
                + std::to_string (pl::framesBeforeHeaderSync.load()) + " (allowed, into a durably empty WAL: " + std::to_string (pl::framesOnDurablyEmpty.load())
                + "); truncations before the header was synced " + std::to_string (pl::truncsBeforeHeaderSync.load()));
    CHECK (pl::headerWrites.load() >= 3);                 // the case is exercised
    CHECK (pl::framesBeforeHeaderSync.load() == 0);
    CHECK (pl::truncsBeforeHeaderSync.load() == 0);
    CHECK (d.scalarInt ("SELECT count(*) FROM log").value_or (-1) == 40);
    d.close();
    shim.stop();
    fsys::remove_all (base, ec);
}

// R29-01 (consequence): power loss right after the opener of a restarted WAL - its truncation of the old generation is
// durable (a metadata change), its header and frame writes are not (no sync orders them). The old header then validates
// a PREFIX of the old generation over a main file that already holds every later commit of it: the snapshot and SQLite
// both read the store as it was several acknowledged, durable commits ago (silent corruption: SQLite's recovery then
// checkpoints that stale page into the main file).
TEST (ReviewR29, PowerLossAfterTheOpenersTruncationNeverRevivesAnOlderCommit)
{
    pl::Installed shim (pl::Mode::TruncationKept); CHECK (shim.ok);
    const auto base = fsys::path (sldt::tempDir ("r29-trunc"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    pl::dbFile = base / "Data" / "s.sqlite"; pl::crashDir = base / "Crash";
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=3").ok);
    CHECK (d.enableCommitIntent().ok);
    // UI-style (synchronous=FULL) commits: CREATE (2 frames) + INSERT (1) -> complete checkpoint by the hook (genOpen)
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE TABLE log (id INTEGER PRIMARY KEY, s TEXT)").ok);
    // (CREATE x2 = 4 frames: checkpoint; INSERT restarts: frame 1; two updates: frame 3 - complete checkpoint again)
    CHECK (d.exec ("INSERT INTO t VALUES (1, 'v0')").ok);
    CHECK (d.exec ("UPDATE t SET v = 'p' WHERE id = 1").ok);
    CHECK (d.exec ("UPDATE t SET v = 'q' WHERE id = 1").ok);
    sldt::note ("wal_after_setup", std::to_string (d.walBytes()));
    // a new generation: A is its first commit (frame 1, a commit frame), then B, C - C reaches the threshold: complete
    // checkpoint (main synced by it), so the next commit restarts the WAL
    CHECK (d.exec ("UPDATE t SET v = 'A' WHERE id = 1").ok);
    sldt::note ("wal_after_A", std::to_string (d.walBytes()));   // 32 + 1 frame: A is frame 1 of a new generation
    CHECK (d.exec ("UPDATE t SET v = 'B' WHERE id = 1").ok);
    CHECK (d.exec ("UPDATE t SET v = 'C' WHERE id = 1").ok);
    sldt::note ("wal_before_batch", std::to_string (d.walBytes()));
    oneBatch (d, "batch after a complete checkpoint");
    CHECK (d.scalarInt ("SELECT count(*) FROM log").value_or (-1) == 1);
    d.close();
    shim.stop();
    sldt::note ("truncations_before_header_sync", std::to_string (pl::truncsBeforeHeaderSync.load()));
    if (! pl::crashBuilt) { sldt::note ("crash_image", "none: no truncation happened before the new header was durable"); fsys::remove_all (base, ec); return; }
    sldt::note ("crash_image", pl::crashKind + "; WAL " + std::to_string (pl::crashWalSize) + " bytes");
    // what the app's bootstrap reads (the strict snapshot)
    fs::RootRegistry creg; CHECK (creg.add ("data", s8 (pl::crashDir), fs::RootKind::Data).ok);
    std::string info, snapV = "<refused>";
    {
        store::Db s;
        const auto r = s.openSnapshot (creg, "data", "s.sqlite", &info);
        sldt::note ("snapshot", r.ok ? "accepted (" + info + ")" : "refused: " + r.message);
        if (r.ok) { std::vector<store::Row> rows; s.query ("SELECT v FROM t WHERE id = 1", {}, rows); if (rows.size() == 1 && std::holds_alternative<std::string> (rows[0][0])) snapV = std::get<std::string> (rows[0][0]); }
        CHECK (r.ok);                                     // every completed save is intact: the store must open...
    }
    sldt::note ("snapshot_reads", snapV);
    CHECK (snapV == "C");                                 // ... with the last durable commit (C), never an older one
    std::string integ = "<none>";
    const auto sqlV = sqliteReads (pl::crashDir, "s.sqlite", integ);
    sldt::note ("sqlite_reads", sqlV + " (integrity_check: " + integ + ")");
    CHECK (sqlV == "C");
    fsys::remove_all (base, ec);
}

// R29-02 (PRE-EXISTING - fails on 778910a too, where the same state is a 32-byte WAL during SQLite's own header sync):
// power loss in the first batch of a session (the WAL is empty after the open's truncation): the opener extends
// the empty WAL without syncing its header; on NTFS the new end of file can be durable while the data is not (read back
// as zeros). SQLite treats such a WAL as empty (nothing lost) - the snapshot must open the store too. Before 8d0e367 the
// first commit synced its header (SQLite), so a durable non-empty WAL always started with a valid header.
TEST (ReviewR29, PowerLossInTheFirstBatchOfASessionLeavesAStoreTheAppCanOpen)
{
    pl::Installed shim (pl::Mode::ExtensionKept); CHECK (shim.ok);
    const auto base = fsys::path (sldt::tempDir ("r29-ext"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    pl::dbFile = base / "Data" / "s.sqlite"; pl::crashDir = base / "Crash";
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    {   // an existing store from an earlier session
        store::Db d;
        CHECK (d.open (reg, "data", "s.sqlite").ok);
        CHECK (d.enableCommitIntent().ok);
        CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE TABLE log (id INTEGER PRIMARY KEY, s TEXT); INSERT INTO t VALUES (1, 'saved')").ok);
        d.close();
    }
    pl::walBeforeHeader.clear(); pl::headerUnsynced = false; pl::crashBuilt = false;
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.enableCommitIntent().ok);                   // the WAL truncated to zero bytes and synced (no generation)
    sldt::note ("wal_at_session_start", std::to_string (d.walBytes()));
    oneBatch (d, "the first batch of the session");
    d.close();
    shim.stop();
    if (! pl::crashBuilt) { sldt::note ("crash_image", "none: the header was synced before the WAL was extended"); fsys::remove_all (base, ec); return; }
    sldt::note ("crash_image", pl::crashKind + "; WAL " + std::to_string (pl::crashWalSize) + " bytes");
    fs::RootRegistry creg; CHECK (creg.add ("data", s8 (pl::crashDir), fs::RootKind::Data).ok);
    std::string info;
    {
        store::Db s;
        const auto r = s.openSnapshot (creg, "data", "s.sqlite", &info);
        sldt::note ("snapshot", r.ok ? "accepted (" + info + ")" : "refused: " + r.message);
        CHECK (r.ok);                                     // AppModel: a refusal is "user data unreadable" - the app does not start
        if (r.ok) CHECK (s.scalarInt ("SELECT count(*) FROM t WHERE v = 'saved'").value_or (-1) == 1);
    }
    std::string integ = "<none>";
    sldt::note ("sqlite_reads", sqliteReads (pl::crashDir, "s.sqlite", integ) + " (integrity_check: " + integ + ")");
    fsys::remove_all (base, ec);
}

// R29-01 (consequence, the bounded apply alone): every generation after the first starts with the previous opener's
// frame (page 1, a commit frame). Power loss after a later opener's truncation (durable) without its header/frame writes:
// [old header][old opener's page 1] - a valid commit that replays a STALE page 1 (database size, freelist, schema root)
// over a main file that already holds every later batch.
TEST (ReviewR29, PowerLossAfterAnOpenerInTheApplyNeverCorruptsTheStore)
{
    pl::Installed shim (pl::Mode::TruncationKept); CHECK (shim.ok);
    pl::crashAtTruncation = 3;
    const auto base = fsys::path (sldt::tempDir ("r29-apply"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    pl::dbFile = base / "Data" / "s.sqlite"; pl::crashDir = base / "Crash";
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=8").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE TABLE log (id INTEGER PRIMARY KEY, s TEXT); INSERT INTO t VALUES (1, 'C')").ok);
    int batches = 0;
    for (int i = 0; i < 60 && ! pl::crashBuilt; ++i, ++batches) oneBatch (d, "row " + std::to_string (i) + std::string (3000, 'x'));   // the store grows
    const auto live = d.scalarInt ("SELECT count(*) FROM log").value_or (-1);
    sldt::note ("live", std::to_string (batches) + " batches; rows " + std::to_string (live) + "; unsynced-header truncations " + std::to_string (pl::truncsBeforeHeaderSync.load()));
    d.close();
    shim.stop();
    if (! pl::crashBuilt) { sldt::note ("crash_image", "none: no truncation happened before the new header was durable"); fsys::remove_all (base, ec); return; }
    sldt::note ("crash_image", pl::crashKind + "; WAL " + std::to_string (pl::crashWalSize) + " bytes");
    fs::RootRegistry creg; CHECK (creg.add ("data", s8 (pl::crashDir), fs::RootKind::Data).ok);
    std::string info;
    {
        store::Db s;
        const auto r = s.openSnapshot (creg, "data", "s.sqlite", &info);
        sldt::note ("snapshot", r.ok ? "accepted (" + info + ")" : "refused: " + r.message);
        CHECK (r.ok);
        if (r.ok)
        {
            std::vector<store::Row> rows; s.query ("PRAGMA integrity_check", {}, rows);
            const std::string ic = rows.size() >= 1 && ! rows[0].empty() && std::holds_alternative<std::string> (rows[0][0]) ? std::get<std::string> (rows[0][0]) : "<none>";
            const auto n = s.scalarInt ("SELECT count(*) FROM log");
            sldt::note ("snapshot_reads", "integrity_check: " + ic + "; rows " + (n ? std::to_string (*n) : std::string ("<error>")));
            CHECK (ic == "ok");
        }
    }
    std::string integ = "<none>";
    const auto v = sqliteReads (pl::crashDir, "s.sqlite", integ);
    sldt::note ("sqlite_reads", "t.v = " + v + "; integrity_check: " + integ);
    CHECK (integ == "ok");
    fsys::remove_all (base, ec);
}
