#pragma once
// N20 bounded saves (tests only): a SQLite VFS shim that counts writes to "-wal" files and, at the k-th one, either
// ends the process at once (_exit - a kill as seen by the files: what was written stays, nothing else) or fails the
// write with SQLITE_FULL (disk full). Installed as the default VFS in a child process only.
#include <atomic>
#include <cstdint>

namespace sldt::faultvfs
{
struct Config
{
    std::atomic<std::int64_t> walWrites { 0 };        // WAL writes seen so far
    std::atomic<std::int64_t> exitAtWalWrite { 0 };   // >0: _exit(exitCode) at this WAL write, BEFORE it is performed
    std::atomic<std::int64_t> exitAfterBytes { -1 };  // with exitAtWalWrite: >=0 writes only this many bytes of that write first (a torn write)
    std::atomic<std::int64_t> fullAtWalWrite { 0 };   // >0: this WAL write and every later one fail with SQLITE_FULL...
    std::atomic<bool> fullSticky { true };           // ...until cleared (false: only that one write fails)
    int exitCode = 9;
};
Config& config();
// registers the shim as the default VFS (idempotent); returns false if SQLite refused
bool install();
} // namespace sldt::faultvfs
