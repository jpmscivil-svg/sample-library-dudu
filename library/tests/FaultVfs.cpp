// N20 bounded saves (tests only): see FaultVfs.h
#include "FaultVfs.h"
#include "sqlite3.h"
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace sldt::faultvfs
{
namespace
{
struct ShimFile { sqlite3_file base; sqlite3_file* real; bool wal; };
sqlite3_vfs* realVfs = nullptr;
sqlite3_vfs shimVfs {};
sqlite3_io_methods shimMethods {};

sqlite3_file* R (sqlite3_file* f) { return ((ShimFile*) f)->real; }

int xClose (sqlite3_file* f) { auto* r = R (f); const int rc = r->pMethods ? r->pMethods->xClose (r) : SQLITE_OK; f->pMethods = nullptr; return rc; }
int xRead (sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return R (f)->pMethods->xRead (R (f), b, n, o); }
int xWrite (sqlite3_file* f, const void* b, int n, sqlite3_int64 o)
{
    auto* s = (ShimFile*) f;
    if (s->wal)
    {
        auto& c = config();
        const auto k = ++c.walWrites;
        if (c.exitAtWalWrite.load() > 0 && k == c.exitAtWalWrite.load())
        {
            if (const auto part = c.exitAfterBytes.load(); part >= 0 && part < n) s->real->pMethods->xWrite (s->real, b, (int) part, o);
            _exit (c.exitCode);                                               // a kill: no cleanup, nothing flushed by us
        }
        if (const auto f0 = c.fullAtWalWrite.load(); f0 > 0 && (k == f0 || (c.fullSticky.load() && k > f0))) return SQLITE_FULL;
    }
    return s->real->pMethods->xWrite (s->real, b, n, o);
}
int xTruncate (sqlite3_file* f, sqlite3_int64 sz) { return R (f)->pMethods->xTruncate (R (f), sz); }
int xSync (sqlite3_file* f, int fl) { return R (f)->pMethods->xSync (R (f), fl); }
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
} // namespace

Config& config() { static Config c; return c; }

bool install()
{
    if (realVfs) return true;
    sqlite3_initialize();
    realVfs = sqlite3_vfs_find (nullptr);
    if (! realVfs) return false;
    shimVfs.iVersion = 2;
    shimVfs.szOsFile = (int) sizeof (ShimFile) + realVfs->szOsFile;
    shimVfs.mxPathname = realVfs->mxPathname;
    shimVfs.zName = "sld-fault";
    shimVfs.xOpen = xOpen; shimVfs.xDelete = xDelete; shimVfs.xAccess = xAccess; shimVfs.xFullPathname = xFullPathname;
    shimVfs.xDlOpen = xDlOpen; shimVfs.xDlError = xDlError; shimVfs.xDlSym = xDlSym; shimVfs.xDlClose = xDlClose;
    shimVfs.xRandomness = xRandomness; shimVfs.xSleep = xSleep; shimVfs.xCurrentTime = xCurrentTime; shimVfs.xGetLastError = xGetLastError;
    shimVfs.xCurrentTimeInt64 = xCurrentTimeInt64;
    return sqlite3_vfs_register (&shimVfs, 1) == SQLITE_OK;
}
} // namespace sldt::faultvfs
