// Review R30 (independent, adversarial) of 8d0e367 + bc81357 (on 778910a): Db::openGeneration - a deferred batch never
// starts a WAL generation; a content-neutral opener does, on a WAL made DURABLY EMPTY first (PASSIVE -> main fsync without
// the connection -> TRUNCATE -> WAL fsync without the connection -> record armed ahead -> opener at synchronous=OFF ->
// syncDeferred) - and the snapshot rule R29-02 (record names an empty WAL, header does not verify -> WAL ignored).
//
// Technique (Linux only; the product's target is Windows/NTFS, so the model below is NTFS-shaped):
//   - a VFS shim mirrors every write / truncation of the live main file and WAL into an in-memory model, and
//   - fsync/fdatasync are interposed (this test binary only) so that EVERY sync - SQLite's, Db's own path-based syncWal /
//     syncPath, and the record's fdatasync - is seen with the file it syncs. At each sync of a live file, before it is
//     applied, every power-loss state of the three files is built: per file, the durable image plus prefixes of the
//     unsynced operations, each one alone, each one lost (an extending write may keep its new end of file with zero
//     data - NTFS), crossed with the main file's states and the record's durable/current content - and opened as the app
//     opens it (Db::openSnapshot) and as SQLite does. Every acknowledged save must be there, nothing never attempted.
//   - background syncs are made to wait while a UI action (a save, an explicit checkpoint, a read) runs on another thread:
//     if it completes, the sync ran without the connection AND the interleaving at that exact step is exercised; if it
//     cannot complete, the sync ran under the connection (requirement: never, for background work).
// Synthetic data only.
#include "T.h"
#include "store/Db.h"
#include "fs/SafeWriter.h"
#include "sqlite3.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#ifndef _WIN32
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

#ifndef _WIN32
namespace r30sync { std::atomic<void (*) (int)> hook { nullptr }; }
// interposed for this test binary (SQLite's unix VFS - fdatasync is fsync there, HAVE_FDATASYNC unset - and Db's
// syncWal/syncPath): forwards to the kernel; observes only while a test installs the hook
extern "C" int fsync (int fd) { if (auto h = r30sync::hook.load()) h (fd); return (int) ::syscall (SYS_fsync, fd); }
// (fdatasync is already interposed by test_review_r26.cpp and only the record uses it: the record's unsynced write - the
// clear in syncDeferred - is modelled instead: when the record reads cleared, the last armed record is tried as well)
#endif

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string slurp (const std::string& p) { std::ifstream f (p, std::ios::binary); std::string b ((std::istreambuf_iterator<char> (f)), std::istreambuf_iterator<char>()); return b; }
void put (const fsys::path& p, const std::string& b) { std::ofstream f (p, std::ios::binary | std::ios::trunc); f.write (b.data(), (std::streamsize) b.size()); }
std::uint32_t be32 (const std::string& b, size_t o) { return o + 4 <= b.size() ? (std::uint32_t) (std::uint8_t) b[o] << 24 | (std::uint32_t) (std::uint8_t) b[o + 1] << 16 | (std::uint32_t) (std::uint8_t) b[o + 2] << 8 | (std::uint8_t) b[o + 3] : 0; }

#ifndef _WIN32
namespace m   // the model
{
struct Op { bool trunc = false; std::int64_t off = 0; std::string data; std::int64_t size = 0; };
struct File { std::string cur, dur; std::vector<Op> pend; };
std::mutex mu;
File mainF, walF;
std::string recDur;                                   // the record as last seen armed (see fdatasync note above)
std::string recLastArmed;
void noteRecord (const std::string& r) { if (r.size() >= 64 && std::memcmp (r.data(), "SLDINT", 6) == 0) recLastArmed = r; }
std::string liveMain, liveWal, liveIntent;            // canonical paths
std::atomic<bool> active { false };
thread_local bool inEval = false;
thread_local bool isBg = false;
std::atomic<long> acked { 0 }, attempted { 0 };
std::string phase = "setup";
// results
int evalPoints = 0, statesTried = 0, statesFailed = 0, combosCapped = 0;
std::vector<std::string> failures;
std::unordered_set<std::size_t> seen;
fsys::path evalDir;
sqlite3_vfs* realVfs = nullptr;
// faults on the background thread: the Nth sync of a live file fails (I/O error, nothing synced), the Nth WAL write is
// refused (disk full)
std::atomic<int> failBgSyncAt { 0 }, fullAtBgWalWrite { 0 }, bgSyncN { 0 }, bgWalWriteN { 0 }, faultsInjected { 0 };
std::string faultWhere;
// fault: fail the next N truncations of the WAL to zero bytes (I/O error)
std::atomic<int> failWalTruncToZero { 0 }; std::atomic<int> walTruncFailed { 0 };
// WAL headers written: salt1 of each, with the record's salt1 / headerPresent / walEnd at that moment
struct Hdr { std::uint32_t salt1; bool recValid; bool recHdr; std::uint32_t recSalt1; std::uint64_t recWalEnd; bool walWasEmpty; std::string phase; };
std::vector<Hdr> headers;
// one crash image to evaluate later (truncation-failure test)
bool wantImageAtHeaderSync = false; bool imageTaken = false; std::string imgMain, imgWal, imgRec; std::string imgNote;
bool headerPendingSync = false;

void applyOp (const Op& o, std::string& s, bool zeroData = false)
{
    if (o.trunc) { s.resize ((size_t) o.size); return; }
    const size_t end = (size_t) o.off + o.data.size();
    if (end > s.size()) s.resize (end, '\0');
    if (! zeroData) std::memcpy (&s[(size_t) o.off], o.data.data(), o.data.size());
}
bool extends (const Op& o, const std::string& before) { return ! o.trunc && (size_t) o.off + o.data.size() > before.size(); }

// every power-loss image of one file: durable, prefixes (each with its last op's data possibly zero if it extended the
// file), each op alone on top of the durable image, each op lost (an extending op may keep its size with zeros)
std::vector<std::string> variants (const File& f)
{
    std::vector<std::string> v; v.push_back (f.dur);
    const size_t n = f.pend.size();
    std::string acc = f.dur;
    for (size_t k = 0; k < n; ++k)
    {
        if (extends (f.pend[k], acc)) { auto z = acc; applyOp (f.pend[k], z, true); v.push_back (z); }
        applyOp (f.pend[k], acc); v.push_back (acc);
    }
    for (size_t k = 0; k < n && n > 1; ++k)
    {
        std::string a = f.dur, z = f.dur; bool zUsed = false;
        for (size_t j = 0; j < n; ++j)
        {
            if (j == k) { if (extends (f.pend[j], z)) { applyOp (f.pend[j], z, true); zUsed = true; } continue; }
            applyOp (f.pend[j], a); applyOp (f.pend[j], z);
        }
        v.push_back (a); if (zUsed) v.push_back (z);
        std::string o = f.dur; applyOp (f.pend[k], o); v.push_back (o);
    }
    std::sort (v.begin(), v.end()); v.erase (std::unique (v.begin(), v.end()), v.end());
    return v;
}

std::int64_t countRows (sqlite3* db, std::string& ic)
{
    std::int64_t n = -1; sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2 (db, "SELECT count(*) FROM t", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) n = sqlite3_column_int64 (st, 0);
    sqlite3_finalize (st);
    if (sqlite3_prepare_v2 (db, "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) ic = (const char*) sqlite3_column_text (st, 0);
    sqlite3_finalize (st);
    return n;
}

// opens one image as the app does and as SQLite does; "" if it holds every acknowledged save (and nothing else)
std::string evalImage (const std::string& mainB, const std::string& walB, const std::string& recB, long lo, long hi, std::string* infoOut = nullptr)
{
    inEval = true;
    std::error_code ec; fsys::remove_all (evalDir, ec); fsys::create_directories (evalDir / "d", ec);
    put (evalDir / "d" / "s.sqlite", mainB); put (evalDir / "d" / "s.sqlite-wal", walB); put (evalDir / "d" / "s.sqlite-intent", recB);
    std::string res;
    fs::RootRegistry r; r.add ("data", s8 (evalDir / "d"), fs::RootKind::Data);
    std::int64_t sn = -1;
    {
        store::Db s; std::string info;
        const auto o = s.openSnapshot (r, "data", "s.sqlite", &info);
        if (infoOut) *infoOut = o.ok ? info : "REFUSED " + o.message;
        if (! o.ok) res = "snapshot refused: " + o.message;
        else
        {
            sn = s.scalarInt ("SELECT count(*) FROM t").value_or (-1);
            std::vector<store::Row> rows; s.query ("PRAGMA quick_check", {}, rows);
            const std::string qc = rows.size() == 1 && std::holds_alternative<std::string> (rows[0][0]) ? std::get<std::string> (rows[0][0]) : "<none>";
            if (qc != "ok") res = "snapshot quick_check: " + qc;
            else if (sn < lo || sn > hi) res = "snapshot rows " + std::to_string (sn) + " outside [acked " + std::to_string (lo) + ", attempted " + std::to_string (hi) + "] (" + info + ")";
        }
    }
    sqlite3* db = nullptr; std::string ic = "<none>"; std::int64_t qn = -1;
    if (sqlite3_open_v2 (s8 (evalDir / "d" / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, realVfs ? realVfs->zName : nullptr) == SQLITE_OK) qn = countRows (db, ic);
    sqlite3_close (db);
    if (res.empty())
    {
        if (ic != "ok") res = "sqlite integrity_check: " + ic;
        else if (qn != sn) res = "sqlite reads " + std::to_string (qn) + " rows, the snapshot " + std::to_string (sn);
    }
    inEval = false;
    return res;
}

std::string hex8 (std::uint32_t v) { char b[16]; std::snprintf (b, sizeof b, "%08x", v); return b; }
std::string recText (const std::string& r)
{
    if (r.size() < 64 || std::memcmp (r.data(), "SLDINT", 6) != 0) return "cleared";
    return std::string ("walEnd ") + std::to_string ((std::uint64_t) be32 (r, 16) << 32 | be32 (r, 20)) + ((be32 (r, 12) & 1) ? " hdr salt1 " + hex8 (be32 (r, 24)) : std::string (" no-hdr"));
}

// all power-loss states at this point (called with mu held, before a sync of a live file is applied)
void evalPoint (const std::string& where)
{
    ++evalPoints;
    const long lo = acked.load(), hi = attempted.load();
    const std::string recCur = slurp (liveIntent);
    noteRecord (recCur);
    std::vector<std::string> recs { recCur };
    if (recText (recCur) == "cleared" && ! recLastArmed.empty()) recs.push_back (recLastArmed);   // the clear may not be durable
    const auto mv = variants (mainF), wv = variants (walF);
    const size_t combos = mv.size() * wv.size() * recs.size();
    size_t stride = 1; if (combos > 400) { stride = combos / 400 + 1; ++combosCapped; }
    size_t idx = 0;
    for (size_t a = 0; a < mv.size(); ++a)
        for (size_t b = 0; b < wv.size(); ++b)
            for (size_t c = 0; c < recs.size(); ++c, ++idx)
            {
                if (idx % stride) continue;
                const std::size_t h = std::hash<std::string>() (mv[a]) * 31 + std::hash<std::string>() (wv[b]) * 17 + std::hash<std::string>() (recs[c]) + (std::size_t) lo * 1000003u + (std::size_t) hi;
                if (! seen.insert (h).second) continue;
                ++statesTried;
                const auto res = evalImage (mv[a], wv[b], recs[c], lo, hi);
                if (! res.empty())
                {
                    ++statesFailed;
                    if (failures.size() < 12)
                        failures.push_back ("[" + phase + " / " + where + "] main " + std::to_string (mv[a].size()) + "B (" + (mv[a] == mainF.dur ? "durable" : mv[a] == mainF.cur ? "current" : "partial")
                                            + "), wal " + std::to_string (wv[b].size()) + "B (" + (wv[b] == walF.dur ? "durable" : wv[b] == walF.cur ? "current" : "partial") + ", "
                                            + std::to_string (walF.pend.size()) + " unsynced ops), record " + recText (recs[c]) + ": " + res);
                }
            }
}

void onSync (int fd)
{
    if (! active.load() || inEval) return;
    char lp[64]; std::snprintf (lp, sizeof lp, "/proc/self/fd/%d", fd);
    char buf[4096]; const auto n = ::readlink (lp, buf, sizeof buf - 1); if (n <= 0) return;
    const std::string p (buf, (size_t) n);
    if (p != liveMain && p != liveWal) return;
    std::lock_guard<std::mutex> g (mu);
    const std::string what = p == liveMain ? "main fsync" : "WAL fsync";
    if (p == liveWal && wantImageAtHeaderSync && headerPendingSync && ! imageTaken)
    {   // power loss right after this sync of a new WAL header (nothing written after it yet is durable)
        imgMain = mainF.dur; imgWal = walF.cur; imgRec = slurp (liveIntent); imageTaken = true;
    }
    if (p == liveWal) headerPendingSync = false;
    evalPoint (what + (isBg ? " (background)" : " (ui)"));
    if (p == liveMain) { mainF.dur = mainF.cur; mainF.pend.clear(); }
    else { walF.dur = walF.cur; walF.pend.clear(); }
}

// ---- VFS shim: mirrors writes/truncations of the live files; the UI probe at background syncs
sqlite3_vfs shimVfs {};
struct ShimFile { sqlite3_file base; int kind; sqlite3_file* real() { return (sqlite3_file*) (this + 1); } };   // kind 0 other, 1 main, 2 wal
sqlite3_io_methods methods {};
sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real(); }
File* model (sqlite3_file* f) { const int k = ((ShimFile*) f)->kind; return k == 1 ? &mainF : k == 2 ? &walF : nullptr; }

// the UI side: one action at a time on its own thread
std::mutex uiMu; std::condition_variable uiCv; std::function<void()> uiJob; bool uiBusy = false, uiStop = false;
std::function<void (int)> uiAction;                   // set by the test: action number -> runs it
int probeTimeoutMs = 3000;
std::atomic<int> bgSyncs { 0 }, bgSyncsUnderLock { 0 }, probesRun { 0 }, probesSkipped { 0 };
std::vector<std::string> underLock;
int nextAction = 0;
void uiLoop()
{
    for (;;)
    {
        std::function<void()> j;
        { std::unique_lock<std::mutex> l (uiMu); uiCv.wait (l, [] { return uiStop || (bool) uiJob; }); if (uiStop && ! uiJob) return; j = std::move (uiJob); uiJob = nullptr; }
        j();
        { std::lock_guard<std::mutex> l (uiMu); uiBusy = false; } uiCv.notify_all();
    }
}
// returns false if the UI action could not complete while this background sync waited (connection held)
std::vector<int> actionCycle;                         // which UI actions are injected, in turn
std::atomic<int> bgMainSyncs { 0 }, bgWalSyncs { 0 };
void probe (const std::string& what, bool readOnly)
{
    ++bgSyncs; if (what[0] == 'm') ++bgMainSyncs; else ++bgWalSyncs;
    if (! uiAction || actionCycle.empty()) return;
    {
        std::unique_lock<std::mutex> l (uiMu);
        if (uiBusy) { ++probesSkipped; return; }      // the previous probe is still blocked (reported already)
        const int a = readOnly ? 2 : actionCycle[(size_t) (nextAction++) % actionCycle.size()];
        uiBusy = true; uiJob = [a] { uiAction (a); }; ++probesRun;
    }
    uiCv.notify_all();
    std::unique_lock<std::mutex> l (uiMu);
    if (! uiCv.wait_for (l, std::chrono::milliseconds (probeTimeoutMs), [] { return ! uiBusy; }))
    {
        ++bgSyncsUnderLock;
        if (underLock.size() < 10)
        {   // where: module offsets of the stack (addr2line -f -C -e sld_tests <offsets>)
            void* fr[24]; const int k = ::backtrace (fr, 24); std::string at;
            for (int i = 2; i < k; ++i) { Dl_info di {}; if (::dladdr (fr[i], &di) && di.dli_fbase) { char b[32]; std::snprintf (b, sizeof b, " 0x%lx", (unsigned long) ((char*) fr[i] - (char*) di.dli_fbase)); at += b; } }
            underLock.push_back (phase + ": " + what + " | stack" + at);
        }
    }
}

int xClose (sqlite3_file* f) { return R (f)->pMethods ? R (f)->pMethods->xClose (R (f)) : SQLITE_OK; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    if (isBg && active.load() && ((ShimFile*) f)->kind == 2 && fullAtBgWalWrite.load() > 0 && ++bgWalWriteN == fullAtBgWalWrite.load())
    { ++faultsInjected; faultWhere = phase + ": WAL write at " + std::to_string (o) + " (" + std::to_string (n) + " bytes) disk full"; return SQLITE_FULL; }
    const int rc = R (f)->pMethods->xWrite (R (f), b, n, o);
    if (rc == SQLITE_OK && active.load()) if (auto* md = model (f))
    {
        std::lock_guard<std::mutex> g (mu);
        noteRecord (slurp (liveIntent));
        Op op; op.off = o; op.data.assign ((const char*) b, (size_t) n);
        if (md == &walF && o == 0 && n == 32)
        {
            const std::string rec = slurp (liveIntent);
            const bool v = rec.size() >= 64 && std::memcmp (rec.data(), "SLDINT", 6) == 0;
            headers.push_back ({ be32 (op.data, 16), v, v && (be32 (rec, 12) & 1), be32 (rec, 24), v ? ((std::uint64_t) be32 (rec, 16) << 32 | be32 (rec, 20)) : 0, walF.dur.empty() && walF.cur.empty(), phase });
            headerPendingSync = true;
        }
        applyOp (op, md->cur); md->pend.push_back (std::move (op));
    }
    return rc;
}
int xTruncate (sqlite3_file* f, sqlite3_int64 s)
{
    if (((ShimFile*) f)->kind == 2 && s == 0 && failWalTruncToZero.load() > 0) { --failWalTruncToZero; ++walTruncFailed; return SQLITE_IOERR_TRUNCATE; }
    const int rc = R (f)->pMethods->xTruncate (R (f), s);
    if (rc == SQLITE_OK && active.load()) if (auto* md = model (f))
    {
        std::lock_guard<std::mutex> g (mu);
        noteRecord (slurp (liveIntent));
        Op op; op.trunc = true; op.size = s; applyOp (op, md->cur); md->pend.push_back (std::move (op));
    }
    return rc;
}
int xSync (sqlite3_file* f, int fl)
{
    if (isBg && active.load() && model (f))
    {
        probe (std::string (((ShimFile*) f)->kind == 1 ? "main" : "WAL") + " sync", false);
        if (failBgSyncAt.load() > 0 && ++bgSyncN == failBgSyncAt.load())
        { ++faultsInjected; faultWhere = phase + ": " + (((ShimFile*) f)->kind == 1 ? "main" : "WAL") + " sync failed"; return SQLITE_IOERR_FSYNC; }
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
    s->kind = 0;
    if (name)
    {
        const std::string n (name);
        if (n == liveMain && (flags & SQLITE_OPEN_MAIN_DB)) s->kind = 1;
        else if (n == liveWal && (flags & SQLITE_OPEN_WAL)) s->kind = 2;
    }
    const int rc = realVfs->xOpen (realVfs, name, s->real(), flags, out);
    if (rc == SQLITE_OK && s->real()->pMethods) s->base.pMethods = &methods;
    if (rc == SQLITE_OK && s->kind)
    {   // the model starts from the file as it is (durable: the test starts from a closed, synced store)
        std::lock_guard<std::mutex> g (mu);
        auto& md = s->kind == 1 ? mainF : walF;
        md.cur = md.dur = slurp (std::string (name)); md.pend.clear();
    }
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

void hookFn (int fd) { onSync (fd); }

struct Installed
{
    bool ok = false;
    explicit Installed (const fsys::path& dataDir, const fsys::path& eval)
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
            shimVfs.zName = "sld-r30-model";
            shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
            shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
            shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
            shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
        }
        const auto d = fsys::canonical (dataDir);
        liveMain = s8 (d / "s.sqlite"); liveWal = liveMain + "-wal"; liveIntent = liveMain + "-intent";
        evalDir = eval;
        mainF = {}; walF = {}; recDur.clear(); recLastArmed.clear(); acked = 0; attempted = 0; phase = "setup";
        evalPoints = statesTried = statesFailed = combosCapped = 0; failures.clear(); seen.clear(); headers.clear();
        failWalTruncToZero = 0; walTruncFailed = 0; wantImageAtHeaderSync = false; imageTaken = false; headerPendingSync = false;
        failBgSyncAt = 0; fullAtBgWalWrite = 0; bgSyncN = 0; bgWalWriteN = 0; faultsInjected = 0; faultWhere.clear();
        bgSyncs = 0; bgMainSyncs = 0; bgWalSyncs = 0; actionCycle.clear(); bgSyncsUnderLock = 0; probesRun = 0; probesSkipped = 0; underLock.clear(); nextAction = 0; uiAction = nullptr;
        ok = sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
        r30sync::hook = &hookFn;
    }
    void stop() { active = false; r30sync::hook = nullptr; if (realVfs) sqlite3_vfs_register (realVfs, 1); }
    ~Installed() { stop(); }
};
} // namespace m
#endif

void oneBatch (store::Db& d, int rows, const std::string& who)
{   // the bounded apply's pattern (Follow.cpp): prearm without the connection, one deferred batch, its sync without it
    d.prearm();
    store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
    CHECK (tx.active());
    if (! tx.active()) { sldt::note ("begin_failed", tx.beginResult().message); return; }
#ifndef _WIN32
    m::attempted += rows;
#endif
    for (int k = 0; k < rows; ++k) CHECK (d.run ("INSERT INTO t (who, pad) VALUES (?, randomblob (300))", { who }).ok);
    const auto c = tx.commit(); CHECK (c.ok);
    const auto s = d.syncDeferred(); CHECK (s.ok);
#ifndef _WIN32
    if (c.ok && s.ok) m::acked += rows;
#endif
}
} // namespace

#ifndef _WIN32
namespace
{
// one run: deferred batches over many WAL generations; `cycle` = the UI actions injected inside the background syncs
// (0/3 a UI save, 1 an explicit checkpoint, 2 a UI read; empty = none)
bool tolerantBatch (store::Db& d, int rows)
{
    d.prearm();
    store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
    if (! tx.active()) return false;
    m::attempted += rows;
    for (int k = 0; k < rows; ++k) if (! d.run ("INSERT INTO t (who, pad) VALUES ('bg', randomblob (300))", {}).ok) return false;
    if (! tx.commit().ok) return false;
    if (! d.syncDeferred().ok) return false;
    m::acked += rows;
    return true;
}
void modelRun (const std::string& tag, const std::vector<int>& cycle, int nBatches, int failSyncAt = 0, int fullAt = 0, bool quiet = false)
{
    const auto base = fsys::path (sldt::tempDir ("r30-model-" + tag));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    m::Installed shim (base / "Data", base / "Eval"); CHECK (shim.ok);
    m::actionCycle = cycle;
    const bool faulty = failSyncAt > 0 || fullAt > 0;
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=6").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;").ok);     // as the app (AppModel.cpp:187)
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB)").ok);
    for (int i = 0; i < 3; ++i) CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui0', randomblob (200))", {}).ok);
    std::atomic<int> uiSaves { 0 }, uiCkpts { 0 }, uiReads { 0 }, uiFailures { 0 };
    m::uiAction = [&] (int a)
    {
        if (a == 0 || a == 3)
        {   // a UI save (synchronous=FULL): acknowledged when it returns
            ++m::attempted;
            const auto r = d.run ("INSERT INTO t (who, pad) VALUES ('ui', randomblob (200))", {});
            if (r.ok) { ++m::acked; ++uiSaves; } else { ++uiFailures; }
        }
        else if (a == 1) { d.checkpoint(); ++uiCkpts; }
        else { if (d.scalarInt ("SELECT count(*) FROM t").value_or (-1) < 0) ++uiFailures; ++uiReads; }
    };
    {
        std::lock_guard<std::mutex> g (m::mu);   // (nothing was mirrored before activation: the files as they are, synced by the FULL saves)
        m::mainF.dur = m::mainF.cur = slurp (m::liveMain); m::mainF.pend.clear(); m::walF.dur = m::walF.cur = slurp (m::liveWal); m::walF.pend.clear();
    }
    { long n = d.scalarInt ("SELECT count(*) FROM t").value_or (0); m::acked = n; m::attempted = n; }
    m::active = true;
    m::failBgSyncAt = failSyncAt; m::fullAtBgWalWrite = fullAt;
    std::thread ui (m::uiLoop);
    int batches = 0, batchFailures = 0;
    m::isBg = true;
    for (; batches < nBatches; ++batches)
    {
        { std::lock_guard<std::mutex> g (m::mu); m::phase = tag + " batch " + std::to_string (batches); }
        if (faulty) { if (! tolerantBatch (d, 1 + batches % 3)) ++batchFailures; }
        else oneBatch (d, 1 + batches % 3, "bg");
    }
    m::isBg = false;
    { std::lock_guard<std::mutex> l (m::uiMu); m::uiStop = true; } m::uiCv.notify_all(); ui.join();
    { std::lock_guard<std::mutex> l (m::uiMu); m::uiStop = false; }
    { std::lock_guard<std::mutex> g (m::mu); m::phase = tag + " close"; }
    const long liveRows = d.scalarInt ("SELECT count(*) FROM t").value_or (-1);
    const std::string disabled = d.writesDisabled();
    d.close();
    { std::lock_guard<std::mutex> g (m::mu); m::phase = tag + " after close"; m::evalPoint ("final"); }
    m::active = false;
    shim.stop();
    // the files exactly as the session left them (a clean exit): the app must start with every acknowledged save
    std::string finalInfo;
    const auto finalRes = m::evalImage (slurp (m::liveMain), slurp (m::liveWal), slurp (m::liveIntent), m::acked.load(), m::attempted.load(), &finalInfo);
    if (faulty)
    {
        sldt::note (tag, "fault: " + (m::faultsInjected.load() ? m::faultWhere : std::string ("none reached")) + "; batches failed " + std::to_string (batchFailures)
                    + "; writes disabled: '" + disabled + "'; states " + std::to_string (m::statesTried) + " failed " + std::to_string (m::statesFailed)
                    + "; after close: " + (finalRes.empty() ? "opens (" + finalInfo + ")" : finalRes));
        for (size_t i = 0; i < m::failures.size() && i < 3; ++i) sldt::note (tag + "_failure_" + std::to_string (i), m::failures[i]);
        for (size_t i = 0; i < m::underLock.size(); ++i) sldt::note (tag + "_under_lock_" + std::to_string (i), m::underLock[i]);
        CHECK (m::statesFailed == 0);
        CHECK (finalRes.empty());
        // (not checked here: after a FAILED deferred commit, afterCall -> truncateNow syncs under the connection - an error
        // path that predates 8d0e367; reported as R30-03 in findings.txt)
        fsys::remove_all (base, ec);
        return;
    }
    (void) quiet;
    int onEmpty = 0, overBytes = 0; for (auto& h : m::headers) (h.walWasEmpty ? onEmpty : overBytes)++;
    sldt::note (tag + "_run", std::to_string (batches) + " batches; ui saves " + std::to_string (uiSaves.load()) + ", checkpoints " + std::to_string (uiCkpts.load())
                + ", reads " + std::to_string (uiReads.load()) + ", ui failures " + std::to_string (uiFailures.load()) + "; rows live " + std::to_string (liveRows)
                + " acked " + std::to_string (m::acked.load()) + " attempted " + std::to_string (m::attempted.load()) + "; WAL headers written " + std::to_string (m::headers.size())
                + " (on a durably empty WAL " + std::to_string (onEmpty) + ", over existing bytes " + std::to_string (overBytes) + ")");
    sldt::note (tag + "_model", std::to_string (m::evalPoints) + " sync points; " + std::to_string (m::statesTried) + " distinct power-loss states opened; "
                + std::to_string (m::statesFailed) + " failed; sampled points " + std::to_string (m::combosCapped));
    for (size_t i = 0; i < m::failures.size(); ++i) sldt::note (tag + "_failure_" + std::to_string (i), m::failures[i]);
    sldt::note (tag + "_probe", std::to_string (m::bgSyncs.load()) + " background syncs through SQLite's file objects (main " + std::to_string (m::bgMainSyncs.load()) + ", WAL "
                + std::to_string (m::bgWalSyncs.load()) + "); UI action run inside " + std::to_string (m::probesRun.load()) + "; "
                + std::to_string (m::bgSyncsUnderLock.load()) + " held the UI out (connection held); skipped " + std::to_string (m::probesSkipped.load()));
    for (size_t i = 0; i < m::underLock.size(); ++i) sldt::note (tag + "_under_lock_" + std::to_string (i), m::underLock[i]);
    CHECK (m::statesTried > 100);                     // the model ran
    CHECK (m::statesFailed == 0);
    CHECK (m::bgSyncsUnderLock.load() == 0);
    CHECK (uiFailures.load() == 0);
    CHECK (liveRows == m::acked.load());
    CHECK (finalRes.empty());
    fsys::remove_all (base, ec);
}
} // namespace
#endif

// Focus 1 + 3 + 4. Every power-loss state, at every sync of every file, of a run of deferred batches over many WAL
// generations - (a) the apply alone, (b) with explicit checkpoints and reads, (c) with UI saves, checkpoints and reads -
// injected INSIDE each unlocked background sync (so each step of openGeneration meets each UI action) opens with every
// acknowledged save, in the snapshot and in SQLite. And no background sync ever keeps the UI from the connection.
TEST (ReviewR30, EveryPowerLossStateOfOpenGenerationWithUiInterleavingsKeepsEveryAcknowledgedSave)
{
#ifdef _WIN32
    sldt::skip ("Linux-only model (fsync interposition); the states it builds are NTFS-shaped");
#else
    modelRun ("apply_only", {}, 45);
    modelRun ("ckpt_read", { 1, 2 }, 45);
    modelRun ("all", { 0, 2, 1, 3 }, 45);
#endif
}

// Focus 3: a sync that fails, or a WAL write refused for lack of space, at each background position in turn (every step of
// several openGeneration runs and of the batches between them) - every power-loss state still opens with every
// acknowledged save, and so do the files the session leaves behind.
TEST (ReviewR30, ASyncFailureOrDiskFullAtEveryBackgroundStepNeverLosesAnAcknowledgedSave)
{
#ifdef _WIN32
    sldt::skip ("Linux-only model (fsync interposition)");
#else
    for (int k = 1; k <= 14; ++k) modelRun ("sync_fail_" + std::to_string (k), { 2, 1 }, 8, k, 0);
    for (int k = 1; k <= 14; ++k) modelRun ("disk_full_" + std::to_string (k), { 2, 1 }, 8, 0, k);
#endif
}

// Focus 3 (a step that fails PART-way). Step 3 of openGeneration (TRUNCATE checkpoint) fails with an I/O error from the
// truncation. SQLite has ALREADY restarted the WAL in memory (walRestartHdr: salt1 + 1, mxFrame 0) before xTruncate; the
// code treats every non-OK result as "nothing changed" (Db.cpp:1440) and retries - each retry restarts again (salt1 + 1
// again). The batch that follows writes its header over the old, complete generation with salt1 = record's + k (k > 1);
// rules (b)/(c) of the snapshot require + 1. A power loss after that header's sync (the batch's frames and its truncation
// of the old generation not yet durable) leaves a store holding every committed save that the snapshot refuses.
TEST (ReviewR30, AFailedTruncateInOpenGenerationNeverLeavesAStoreTheAppRefuses)
{
#ifdef _WIN32
    sldt::skip ("Linux-only model (fsync interposition)");
#else
    const auto base = fsys::path (sldt::tempDir ("r30-trunc"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    m::Installed shim (base / "Data", base / "Eval"); CHECK (shim.ok);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db d;
    CHECK (d.open (reg, "data", "s.sqlite").ok);
    CHECK (d.exec ("PRAGMA wal_autocheckpoint=3").ok);
    CHECK (d.enableCommitIntent().ok);
    CHECK (d.exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;").ok);
    CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB)").ok);
    for (int i = 0; i < 3; ++i) oneBatch (d, 1, "warm");                      // generations opened normally
    // UI saves until the hook's checkpoint completes (the WAL then holds a complete, checkpointed generation: genOpen)
    for (int i = 0; i < 3; ++i) CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui', randomblob (200))", {}).ok);
    CHECK (d.run ("INSERT INTO t (who, pad) VALUES ('ui', randomblob (20000))", {}).ok);   // >= 3 frames: the hook's checkpoint completes
    const long saved = d.scalarInt ("SELECT count(*) FROM t").value_or (-1);
    const std::string walBefore = slurp (s8 (base / "Data" / "s.sqlite-wal"));
    sldt::note ("wal_before", std::to_string (walBefore.size()) + " bytes, salt1 " + m::hex8 (be32 (walBefore, 16)));
    {
        std::lock_guard<std::mutex> g (m::mu);
        m::acked = saved; m::attempted = saved;
        m::active = true; m::headers.clear(); m::wantImageAtHeaderSync = true; m::imageTaken = false; m::headerPendingSync = false;
        m::mainF.cur = m::mainF.dur = slurp (m::liveMain); m::mainF.pend.clear(); m::walF.cur = m::walF.dur = walBefore; m::walF.pend.clear();
    }
    { std::lock_guard<std::mutex> g (m::mu); m::phase = "the batch after 4 failed WAL truncations"; }
    m::failWalTruncToZero = 4;                        // a short run of I/O errors from ftruncate (prearm x2 + Tx x2)
    oneBatch (d, 1, "after failed truncations");
    m::active = false;
    sldt::note ("model", std::to_string (m::statesTried) + " power-loss states opened around the batch; " + std::to_string (m::statesFailed) + " failed");
    for (size_t i = 0; i < m::failures.size() && i < 4; ++i) sldt::note ("model_failure_" + std::to_string (i), m::failures[i]);
    sldt::note ("truncations_failed", std::to_string (m::walTruncFailed.load()) + "; disabled: '" + d.writesDisabled() + "'");
    for (auto& h : m::headers)
        sldt::note ("header", "salt1 " + m::hex8 (h.salt1) + "; record " + (h.recValid ? (h.recHdr ? "names salt1 " + m::hex8 (h.recSalt1) : std::string ("names an empty WAL")) + ", walEnd " + std::to_string (h.recWalEnd) : std::string ("cleared"))
                    + (h.walWasEmpty ? " (on a durably empty WAL)" : " (over existing WAL bytes)"));
    bool saltSkip = false;
    for (auto& h : m::headers) if (h.recValid && h.recHdr && h.salt1 != h.recSalt1 + 1u) saltSkip = true;
    sldt::note ("salt_rule", saltSkip ? "a restart header's salt1 is NOT the record's + 1 (rules b/c cannot apply)" : "every restart header is the record's salt1 + 1, or on an empty WAL");
    d.close();
    shim.stop();
    if (! m::imageTaken) { sldt::note ("crash_image", "none: no new header was synced over old WAL bytes"); CHECK (! saltSkip); fsys::remove_all (base, ec); return; }
    std::string info;
    const auto res = m::evalImage (m::imgMain, m::imgWal, m::imgRec, saved, saved + 1, &info);
    sldt::note ("crash_image", "power loss right after the batch's header sync: WAL " + std::to_string (m::imgWal.size()) + " bytes (header salt1 " + m::hex8 (be32 (m::imgWal, 16))
                + " over the old generation), record " + m::recText (m::imgRec) + " -> " + info);
    CHECK (res.empty());
    if (! res.empty()) sldt::note ("crash_result", res);
    CHECK (! saltSkip);
    fsys::remove_all (base, ec);
#endif
}

// Focus 2 (informational - NOT a failure): what rule R29-02 accepts. A record naming an empty WAL (walEnd 0, no header)
// next to a WAL whose header does not verify: the WAL is ignored - even when a later frame is a valid, checksummed commit
// of an acknowledged save (only possible with media damage of a synced header plus a record whose clear was lost / failed:
// e.g. onWal's clear failed -> disable). Before R29-02 that store was refused ("wal_unverifiable: header damaged"), now it
// opens without the save. Also: the rule ignores a WAL whose checksummed header names another page size or WAL version,
// which SQLite does NOT ignore (version -> SQLITE_CANTOPEN; page size -> used).
TEST (ReviewR30, RuleR2902AcceptsADamagedHeaderInFrontOfAnAcknowledgedCommitWhenTheRecordNamesAnEmptyWal)
{
    const auto base = fsys::path (sldt::tempDir ("r30-r2902"));
    std::error_code ec; fsys::create_directories (base / "Data", ec);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    std::string rec0, walAfter, mainB;
    {
        store::Db d;
        CHECK (d.open (reg, "data", "s.sqlite").ok);
        CHECK (d.enableCommitIntent().ok);
        CHECK (d.exec ("CREATE TABLE t (id INTEGER PRIMARY KEY, who TEXT, pad BLOB)").ok);
        CHECK (d.checkpoint().rc == SQLITE_OK);                      // WAL 0 bytes, synced
        // the record a first commit into that empty WAL arms: walEnd 0, no header (captured from a real arm)
        CHECK (d.exec ("BEGIN IMMEDIATE").ok);
        rec0 = slurp (s8 (base / "Data" / "s.sqlite-intent"));
        CHECK (d.exec ("INSERT INTO t (who) VALUES ('acknowledged')").ok);
        CHECK (d.exec ("COMMIT").ok);
        walAfter = slurp (s8 (base / "Data" / "s.sqlite-wal"));
        mainB = slurp (s8 (base / "Data" / "s.sqlite"));
        d.close();
    }
    sldt::note ("record_armed", rec0.size() >= 64 && std::memcmp (rec0.data(), "SLDINT", 6) == 0 ? "valid" : "cleared");
    auto open = [&] (const std::string& wal, const std::string& rec, std::string& info) -> long
    {
        const auto img = base / "Img"; fsys::remove_all (img, ec); fsys::create_directories (img, ec);
        put (img / "s.sqlite", mainB); put (img / "s.sqlite-wal", wal); put (img / "s.sqlite-intent", rec);
        fs::RootRegistry r; r.add ("data", s8 (img), fs::RootKind::Data);
        store::Db s; const auto o = s.openSnapshot (r, "data", "s.sqlite", &info);
        if (! o.ok) { info = "REFUSED " + o.message; return -1; }
        return (long) s.scalarInt ("SELECT count(*) FROM t WHERE who = 'acknowledged'").value_or (-1);
    };
    std::string damaged = walAfter; if (damaged.size() > 40) damaged[5] ^= 0x01;    // one flipped bit in the header's version field
    std::string i1, i2, i3;
    const long a = open (walAfter, std::string (64, '\0'), i1);
    const long b = open (damaged, std::string (64, '\0'), i2);
    const long c = open (damaged, rec0, i3);
    sldt::note ("intact_wal_record_cleared", std::to_string (a) + " (" + i1 + ")");
    sldt::note ("damaged_header_record_cleared", std::to_string (b) + " (" + i2 + ")");
    sldt::note ("damaged_header_record_names_empty_wal", std::to_string (c) + " (" + i3 + ")");
    sldt::note ("reading", c == 0 ? "ACCEPTED without the acknowledged save (R29-02 skips the N15 refusal); needs media damage plus a stale record - informational"
                                  : "not accepted without the save");
    fsys::remove_all (base, ec);
}
