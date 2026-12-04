// Review round 28 (fresh-context, adversarial) of 8c38dc5 (N22 SLD-G1b-001): the streamed bootstrap snapshot's logical
// bounds (commit size <= main-file pages + distinct committed WAL pages beyond them + the lock-byte page), the removed
// WAL-size cap, streamed memory. Synthetic data only. A failing CHECK = a defect (see n22/evidence/r28/findings.txt).
#include "T.h"
#include "store/Db.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "store/Stores.h"
#include "fs/SafeWriter.h"
#include "sqlite3.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }

bool sx (sqlite3* db, const std::string& sql, std::string* firstCell = nullptr)
{
    sqlite3_stmt* st = nullptr; const char* tail = sql.c_str(); bool ok = true;
    while (ok && tail && *tail)
    {
        if (sqlite3_prepare_v2 (db, tail, -1, &st, &tail) != SQLITE_OK) { std::fprintf (stderr, "sql error %s: %s\n", sqlite3_errmsg (db), tail); return false; }
        if (! st) break;
        int rc;
        while ((rc = sqlite3_step (st)) == SQLITE_ROW)
            if (firstCell) { std::string row; for (int c = 0; c < sqlite3_column_count (st); ++c) { const auto* t = sqlite3_column_text (st, c); row += (t ? (const char*) t : "null"); row += c + 1 < sqlite3_column_count (st) ? "|" : ""; } *firstCell = row; }
        ok = rc == SQLITE_DONE;
        if (! ok) std::fprintf (stderr, "step error %s\n", sqlite3_errmsg (db));
        sqlite3_finalize (st); st = nullptr;
    }
    return ok;
}

// plain SQLite's own view of a COPY of the files (its own WAL recovery)
std::string sqliteView (const fsys::path& dir, const std::string& name, const std::string& query)
{
    const auto copy = dir.parent_path() / (dir.filename().string() + "-view");
    std::error_code ec; fsys::remove_all (copy, ec); fsys::create_directories (copy, ec);
    for (const std::string f : { name, name + "-wal" }) if (fsys::exists (dir / f)) fsys::copy_file (dir / f, copy / f, ec);
    sqlite3* db = nullptr; std::string out = "open_failed", ic;
    if (sqlite3_open_v2 (s8 (copy / name).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
    { out.clear(); sx (db, "PRAGMA integrity_check", &ic); sx (db, query, &out); out = "integrity " + ic + "; " + out; }
    sqlite3_close (db);
    fsys::remove_all (copy, ec);
    return out;
}

struct SnapOut { std::string refusal, info, view; double ms = 0; long long sqliteHeapPeak = 0; };
SnapOut snapshot (const fsys::path& dir, const std::string& name, std::uint64_t budget, const std::string& query)
{
    SnapOut o;
    fs::RootRegistry reg; reg.add ("data", s8 (dir), fs::RootKind::Data);
    store::Db db;
    sqlite3_memory_highwater (1);
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = db.openSnapshot (reg, "data", name, &o.info, budget);
    o.ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
    o.sqliteHeapPeak = (long long) sqlite3_memory_highwater (1);
    if (! r.ok) { o.refusal = r.message; return o; }
    std::vector<store::Row> rows; db.query (query, {}, rows);
    for (auto& row : rows) { for (size_t c = 0; c < row.size(); ++c) { auto& v = row[c]; o.view += std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::holds_alternative<std::int64_t> (v) ? std::to_string (std::get<std::int64_t> (v)) : std::string ("null"); o.view += c + 1 < row.size() ? "|" : ""; } }
    o.view = "integrity ok; " + o.view;
    return o;
}

// copies main + -wal while the writer's connection is still open = the state a kill at this point leaves
void copyLikeAKill (const fsys::path& from, const fsys::path& to, const std::string& name)
{
    std::error_code ec; fsys::remove_all (to, ec); fsys::create_directories (to, ec);
    for (const std::string f : { name, name + "-wal" }) if (fsys::exists (from / f)) fsys::copy_file (from / f, to / f, ec);
}

// ---- a checksum-valid WAL writer (big-endian checksums), for hostile and for large-but-valid WALs
void putBe (std::uint8_t* p, std::uint32_t v) { p[0] = (std::uint8_t) (v >> 24); p[1] = (std::uint8_t) (v >> 16); p[2] = (std::uint8_t) (v >> 8); p[3] = (std::uint8_t) v; }
std::uint32_t getBe (const std::uint8_t* p) { return (std::uint32_t) p[0] << 24 | (std::uint32_t) p[1] << 16 | (std::uint32_t) p[2] << 8 | p[3]; }
void sum (const std::uint8_t* d, size_t n, std::uint32_t& s0, std::uint32_t& s1)
{ for (size_t i = 0; i + 8 <= n; i += 8) { s0 += getBe (d + i) + s1; s1 += getBe (d + i + 4) + s0; } }
struct WalWriter
{
    std::ofstream f; std::uint32_t ps, s0 = 0, s1 = 0, salt1 = 0x11223344u, salt2 = 0x55667788u; std::vector<std::uint8_t> buf;
    WalWriter (const fsys::path& p, std::uint32_t pageSize) : f (p, std::ios::binary | std::ios::trunc), ps (pageSize)
    {
        std::uint8_t h[32] {}; putBe (h, 0x377f0683u); putBe (h + 4, 3007000u); putBe (h + 8, ps); putBe (h + 12, 0); putBe (h + 16, salt1); putBe (h + 20, salt2);
        sum (h, 24, s0, s1); putBe (h + 24, s0); putBe (h + 28, s1);
        f.write ((const char*) h, 32);
        buf.resize (24 + ps);
    }
    void frame (std::uint32_t pgno, std::uint32_t commit, const std::uint8_t* page)
    {
        std::uint8_t* h = buf.data(); std::memset (h, 0, 24);
        putBe (h, pgno); putBe (h + 4, commit); putBe (h + 8, salt1); putBe (h + 12, salt2);
        std::memcpy (h + 24, page, ps);
        sum (h, 8, s0, s1); sum (h + 24, ps, s0, s1); putBe (h + 16, s0); putBe (h + 20, s1);
        f.write ((const char*) h, (std::streamsize) buf.size());
    }
};
std::vector<std::uint8_t> readPage (const fsys::path& main, std::uint32_t pgno, std::uint32_t ps)
{
    std::vector<std::uint8_t> p (ps); std::ifstream f (main, std::ios::binary); f.seekg ((std::streamoff) (pgno - 1) * ps); f.read ((char*) p.data(), ps); return p;
}

long long vmField (const char* key)
{
    long long v = -1;
#ifdef __linux__
    if (std::FILE* f = std::fopen ("/proc/self/status", "r")) { char l[256]; while (std::fgets (l, sizeof l, f)) if (! std::strncmp (l, key, std::strlen (key))) v = std::atoll (l + std::strlen (key)); std::fclose (f); }
#endif
    return v;
}
void resetHwm()
{
#ifdef __linux__
    if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
#endif
}
} // namespace

// R28-01 (attack 1a): the plausibility bound is applied to EVERY commit in the WAL against the CURRENT main-file size.
// A valid SQLite database whose WAL still holds an EARLIER commit larger than the main file is now - because a later
// commit shrank the database (VACUUM, or auto_vacuum=FULL) and a complete PASSIVE checkpoint (auto-checkpoint) then
// truncated the main file, with no write since (the WAL is restarted only by the next writer) - is refused, although
// SQLite reads it (integrity ok) and nothing is ever allocated for the superseded commit's size. On c590224 these were
// accepted (bound: budget / page size = 65 536 pages): a regression of 8c38dc5, at any store size.
// Required: a valid store opens; the snapshot equals SQLite's view.
TEST (ReviewR28, AShrunkStoreWhoseWalStillHoldsAnEarlierLargerCommitOpens)
{
    const auto base = fsys::path (sldt::tempDir ("r28-shrink"));
    struct Variant { const char* name; const char* setup; const char* shrink; };
    const Variant vs[] = {
        { "vacuum", "PRAGMA page_size=4096; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;",
          "DELETE FROM t WHERE id > 10; VACUUM;" },
        { "auto_vacuum_full", "PRAGMA page_size=4096; PRAGMA auto_vacuum=FULL; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;",
          "DELETE FROM t WHERE id > 10;" },
    };
    for (const auto& v : vs)
    {
        const auto w = base / (std::string ("w-") + v.name), d = base / (std::string ("Data-") + v.name);
        fsys::create_directories (w);
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (w / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        CHECK (sx (db, v.setup));
        CHECK (sx (db, "CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB); WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200) INSERT INTO t (b) SELECT randomblob (3000) FROM c;"));
        CHECK (sx (db, "PRAGMA wal_checkpoint(TRUNCATE);"));
        CHECK (sx (db, "UPDATE t SET b = randomblob (3000) WHERE id = 1;"));     // commit A: the full (old) size
        CHECK (sx (db, v.shrink));                                                 // commit(s) B: the database shrinks
        std::string ck; CHECK (sx (db, "PRAGMA wal_checkpoint(PASSIVE);", &ck));    // complete: the main file is truncated
        copyLikeAKill (w, d, "s.sqlite");                                          // killed before the next write
        sqlite3_close (db);
        std::error_code ec;
        const auto mainB = fsys::file_size (d / "s.sqlite", ec), walB = fsys::file_size (d / "s.sqlite-wal", ec);
        const std::string q = "SELECT count(*), sum(length(b)) FROM t";
        const auto theirs = sqliteView (d, "s.sqlite", q);
        const auto mine = snapshot (d, "s.sqlite", store::Db::kBootstrapBudget, q);
        sldt::note (v.name, "checkpoint " + ck + "; main " + std::to_string (mainB / 4096) + " pages, wal " + std::to_string (walB) + " B; sqlite: " + theirs
                    + "; snapshot: " + (mine.refusal.empty() ? mine.view : "REFUSED " + mine.refusal));
        CHECK (theirs.rfind ("integrity ok; 10|30000", 0) == 0);                // a valid database for SQLite
        CHECK (mine.refusal.empty());                                              // required: it opens
        CHECK (mine.view == theirs);
    }
    std::error_code ec; fsys::remove_all (base, ec);
}

// attack 1a (held up?): growth across SQLite's lock-byte page (1 GiB) in a WAL commit - 64 KiB pages, so ~1 GiB on disk.
// The commit's new pages skip page 16385, which is never written; the bound adds it. Release / Linux only.
TEST (ReviewR28, AWalCommitThatGrowsTheStoreAcrossTheLockBytePageOpens)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const auto base = fsys::path (sldt::tempDir ("r28-lockbyte"));
    const auto d = base / "Data"; fsys::create_directories (d);
    const auto p = s8 (d / "s.sqlite");
    {
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (p.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        CHECK (sx (db, "PRAGMA page_size=65536; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB);"));
        for (int round = 0; round < 8; ++round)
        {
            CHECK (sx (db, "WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 2047) INSERT INTO t (b) SELECT zeroblob (60000) FROM c;"));
            CHECK (sx (db, "PRAGMA wal_checkpoint(TRUNCATE);"));
        }
        sqlite3_close (db);
    }
    std::error_code ec;
    const auto mainPages = fsys::file_size (d / "s.sqlite", ec) / 65536;
    sldt::note ("main_pages_before", std::to_string (mainPages) + " (lock-byte page 16385)");
    CHECK (mainPages < 16385);
    const pid_t pid = ::fork();
    if (pid == 0)
    {   // one acknowledged commit that crosses page 16385, then gone without a checkpoint
        sqlite3* db = nullptr;
        if (sqlite3_open_v2 (p.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) ::_exit (3);
        sx (db, "PRAGMA wal_autocheckpoint=0;");
        const bool ok = sx (db, "WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 40) INSERT INTO t (b) SELECT randomblob (60000) FROM c;");
        ::_exit (ok ? 0 : 4);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);
    const std::string q = "SELECT count(*), sum(length(b)), max(id) FROM t";
    const auto mine = snapshot (d, "s.sqlite", store::Db::kBootstrapBudget, q);
    const auto theirs = sqliteView (d, "s.sqlite", q);
    sldt::note ("wal_bytes", std::to_string (fsys::file_size (d / "s.sqlite-wal", ec)));
    sldt::note ("snapshot", (mine.refusal.empty() ? mine.info + " -> " + mine.view : "REFUSED " + mine.refusal) + " in " + std::to_string ((int) mine.ms) + " ms, sqlite heap peak "
                + std::to_string (mine.sqliteHeapPeak >> 10) + " KiB");
    sldt::note ("sqlite", theirs);
    CHECK (mine.refusal.empty());
    CHECK (mine.view == theirs);
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (1 GiB)");
#endif
}

// attack 2 (measurement + bound): the WAL size is no longer capped. A VALID 1 GiB WAL (262 144 commits of page 2, as a
// long-running writer whose checkpoints never complete leaves): memory must stay bounded (frame index of one page),
// time is linear in the WAL (reported; compared with SQLite's own recovery of the same files).
TEST (ReviewR28, AOneGiBValidWalIsWalkedInBoundedMemory)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const auto base = fsys::path (sldt::tempDir ("r28-bigwal"));
    const auto d = base / "Data"; fsys::create_directories (d);
    {
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (d / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        CHECK (sx (db, "PRAGMA page_size=4096; PRAGMA journal_mode=WAL; CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t (v) VALUES ('x');"));
        sqlite3_close (db);
    }
    std::error_code ec;
    const auto mainPages = (std::uint32_t) (fsys::file_size (d / "s.sqlite", ec) / 4096);
    const auto page2 = readPage (d / "s.sqlite", 2, 4096);
    const std::uint32_t n = std::getenv ("R28_WAL_FRAMES") ? (std::uint32_t) std::atoll (std::getenv ("R28_WAL_FRAMES")) : 262144;
    { WalWriter w (d / "s.sqlite-wal", 4096); for (std::uint32_t i = 0; i < n; ++i) w.frame (2, mainPages, page2.data()); }
    const auto walB = fsys::file_size (d / "s.sqlite-wal", ec);
    resetHwm(); const long long rss0 = vmField ("VmRSS:");
    const auto mine = snapshot (d, "s.sqlite", store::Db::kBootstrapBudget, "SELECT count(*), max(v) FROM t");
    const long long hwm = vmField ("VmHWM:");
    const auto t1 = std::chrono::steady_clock::now();
    const auto theirs = sqliteView (d, "s.sqlite", "SELECT count(*), max(v) FROM t");
    const double sqliteMs = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t1).count();
    sldt::note ("wal", std::to_string (walB >> 20) + " MiB, " + std::to_string (n) + " commits");
    sldt::note ("snapshot", (mine.refusal.empty() ? mine.info + " -> " + mine.view : "REFUSED " + mine.refusal) + " in " + std::to_string ((int) mine.ms)
                + " ms; sqlite heap peak " + std::to_string (mine.sqliteHeapPeak >> 10) + " KiB; RSS " + std::to_string (rss0 >> 10) + " -> peak " + std::to_string (hwm >> 10) + " MiB");
    sldt::note ("sqlite_own_recovery_incl_copy", theirs + " in " + std::to_string ((int) sqliteMs) + " ms");
    CHECK (mine.refusal.empty() && mine.view == theirs);
    CHECK (mine.sqliteHeapPeak < (long long) (16 << 20));
    CHECK (hwm >= 0 && hwm - rss0 < 64 * 1024);                                 // KiB: no growth with the WAL
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (1 GiB)");
#endif
}

// attack 1b (hostile, checksum-valid): frames whose page numbers are far above the commit's size inflate "the files hold";
// a commit that declares exactly that many pages passes the walk. Required: refused promptly, OR read exactly as SQLite
// reads it (SQLite's own checkpoint bound - main + 64 KiB + frames - accepts this size too) with nothing allocated beyond
// the budget. Observed: accepted - an 80 MiB image of zero pages is allocated (within the budget); SQLite uses the
// header's page count, so the view equals SQLite's. HELD UP (an accepted-but-equal case, not a defect).
TEST (ReviewR28, HostileFramesAboveTheCommitSizeCannotBuyAnUnboundedImage)
{
    const auto base = fsys::path (sldt::tempDir ("r28-hostile"));
    const auto d = base / "Data"; fsys::create_directories (d);
    {
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (d / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        CHECK (sx (db, "PRAGMA page_size=4096; PRAGMA journal_mode=WAL; CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t (v) VALUES ('x');"));
        sqlite3_close (db);
    }
    std::error_code ec;
    const auto mainPages = (std::uint32_t) (fsys::file_size (d / "s.sqlite", ec) / 4096);
    const auto page2 = readPage (d / "s.sqlite", 2, 4096);
    const std::uint32_t k = 20000;                                               // 80 MiB of frames
    {   // k frames for pages 4 000 000 000 + i (never part of the database), then a commit that declares main + k pages
        WalWriter w (d / "s.sqlite-wal", 4096);
        for (std::uint32_t i = 0; i < k; ++i) w.frame (4000000000u + i, 0, page2.data());
        w.frame (2, mainPages + k, page2.data());
    }
    const auto mine = snapshot (d, "s.sqlite", store::Db::kBootstrapBudget, "SELECT count(*) FROM t");
    sldt::note ("result", (mine.refusal.empty() ? "ACCEPTED " + mine.view : mine.refusal) + " in " + std::to_string ((int) mine.ms) + " ms, sqlite heap peak "
                + std::to_string (mine.sqliteHeapPeak >> 10) + " KiB");
    const auto theirs = sqliteView (d, "s.sqlite", "SELECT count(*) FROM t");
    sldt::note ("sqlite", theirs);
    CHECK (! mine.refusal.empty() || mine.view == theirs);
    CHECK (mine.sqliteHeapPeak < (long long) store::Db::kBootstrapBudget);
    CHECK (mine.ms < 5000);
    fsys::remove_all (base, ec);
}

// attack 2/3 (pre-existing since R25-05, not introduced by 8c38dc5): a sparse main file of 2^32 - 2 pages of 512 B (2 TiB,
// no disk used) with a valid header. The streamed path runs quick_check, whose page bitmap (nPage / 8 bytes = 512 MiB) is
// allocated by SQLite outside the bootstrap budget. Required (N21: resource usage validated; budget not increased):
// SQLite's heap peak during the snapshot stays within the 256 MiB budget.
TEST (ReviewR28, ASparseMainFileCannotMakeTheSnapshotAllocateBeyondTheBudget)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const auto base = fsys::path (sldt::tempDir ("r28-sparse"));
    const auto d = base / "Data"; fsys::create_directories (d);
    {
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (d / "s.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        CHECK (sx (db, "PRAGMA page_size=512; PRAGMA journal_mode=WAL; CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t (v) VALUES ('x');"));
        sqlite3_close (db);
    }
    std::error_code ec;
    fsys::resize_file (d / "s.sqlite", 4294967294ull * 512, ec);
    CHECK (! ec);
    {   // the in-header size is made invalid (version-valid-for != change counter): SQLite then uses the file's size
        std::fstream f (d / "s.sqlite", std::ios::binary | std::ios::in | std::ios::out); f.seekp (92); const char x[4] = { 0x7f, 0x7f, 0x7f, 0x7f }; f.write (x, 4);
    }
    resetHwm(); const long long rss0 = vmField ("VmRSS:");
    const auto mine = snapshot (d, "s.sqlite", store::Db::kBootstrapBudget, "SELECT count(*) FROM t");
    const long long hwm = vmField ("VmHWM:");
    sldt::note ("result", (mine.refusal.empty() ? "ACCEPTED " + mine.view : mine.refusal) + " in " + std::to_string ((int) mine.ms) + " ms; sqlite heap peak "
                + std::to_string (mine.sqliteHeapPeak >> 20) + " MiB; RSS " + std::to_string (rss0 >> 10) + " -> peak " + std::to_string (hwm >> 10) + " MiB");
    CHECK (mine.sqliteHeapPeak <= (long long) store::Db::kBootstrapBudget);
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux (sparse file)");
#endif
}

// R28-01 at app level: the app's own data folder; an EXTERNAL tool (e.g. the sqlite3 shell's VACUUM, "compact database"
// in a DB browser) compacts the user data and is killed after its (auto-)checkpoint, before it closes. The user data is
// valid for SQLite; the app must start, and diagnose must not call it damaged.
TEST (ReviewR28, TheAppStartsOnUserDataCompactedByAnExternalToolThatWasKilled)
{
    const auto base = fsys::path (sldt::tempDir ("r28-appshrink"));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    sqlite3* db = nullptr;
    CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    CHECK (sx (db, "CREATE TABLE r28_pad (b BLOB); WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 600) INSERT INTO r28_pad SELECT randomblob (3000) FROM c; PRAGMA wal_checkpoint(TRUNCATE);"));
    CHECK (sx (db, "INSERT INTO tags (name) VALUES ('r28-kept');"));           // an ordinary commit at the full size
    CHECK (sx (db, "DROP TABLE r28_pad; VACUUM;"));                             // the external compaction
    std::string ck; CHECK (sx (db, "PRAGMA wal_checkpoint(PASSIVE);", &ck));     // what its auto-checkpoint does
    std::error_code ec;
    fsys::copy (base / "Data", base / "Killed", fsys::copy_options::recursive, ec);   // killed before it closed
    sqlite3_close (db);
    fsys::remove (base / "Killed" / "userdata.sqlite-shm", ec);
    const auto theirs = sqliteView (base / "Killed", "userdata.sqlite", "SELECT count(*) FROM tags WHERE name = 'r28-kept'");
    const auto d = app::diagnose (s8 (base / "Killed"));
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    app::AppModel m; std::string e;
    const bool opened = m.open (s8 (base / "Killed"), SLD_TEST_WORKER_EXE, e);
    sldt::note ("checkpoint", ck);
    sldt::note ("sqlite", theirs);
    sldt::note ("app_open", opened ? std::string ("ok") : e);
    sldt::note ("diagnose", std::string (d.healthy ? "healthy: " : "NOT healthy: ") + adv);
    CHECK (theirs == "integrity ok; 1");
    CHECK (opened);
    CHECK (d.healthy);
    fsys::remove_all (base, ec);
}

// ---- attack 6: the app's start-up peak memory measured in a FRESH process (exec, not fork: nothing inherited) -------
namespace
{
int (*prevR28Child) (int, char**) = nullptr;
int r28Child (int argc, char** argv)
{
    if (argc >= 4 && std::string (argv[2]) == "r28-startup")
    {
        app::AppModel m; std::string e;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = m.open (argv[3], SLD_TEST_WORKER_EXE, e);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
        std::printf ("ok=%d ms=%lld hwm_mb=%lld rss_mb=%lld error=%s\n", ok ? 1 : 0, (long long) ms, vmField ("VmHWM:") / 1024, vmField ("VmRSS:") / 1024, e.empty() ? "none" : e.c_str());
        std::fflush (stdout);
        _exit (0);
    }
    if (argc >= 4 && std::string (argv[2]) == "r28-edit")
    {   // one acknowledged owner edit, then gone (no checkpoint, no close)
        fs::RootRegistry reg; if (! reg.add ("data", argv[3], fs::RootKind::Data).ok) return 71;
        store::UserData ud; if (! ud.open (reg, "data").ok) return 72;
        const bool ok = ud.db().run ("INSERT INTO tags (name) VALUES ('r28-edit')", {}).ok;
        _exit (ok ? 0 : 5);
    }
    return prevR28Child ? prevR28Child (argc, argv) : 64;
}
struct InstallR28Child { InstallR28Child() { prevR28Child = sldt::childEntry; sldt::childEntry = &r28Child; } } installR28Child;

fsys::path makeAppStore (const std::string& tag, std::uint64_t bytes)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::UserData ud; CHECK (ud.open (reg, "data").ok);
    auto& u = ud.db();
    CHECK (u.exec ("CREATE TABLE IF NOT EXISTS r28_pad (id INTEGER PRIMARY KEY, payload BLOB)").ok);
    std::error_code ec;
    for (int i = 0; fsys::file_size (base / "Data" / "userdata.sqlite", ec) < bytes && i < 100000; ++i)
    {
        CHECK (u.exec ("BEGIN").ok);
        for (int k = 0; k < 4; ++k) u.run ("INSERT INTO r28_pad (payload) VALUES (randomblob (?))", { (std::int64_t) (64 * 1024) });
        CHECK (u.exec ("COMMIT").ok);
        u.checkpoint();
    }
    u.checkpoint();
    return base;
}
std::string runOut (const std::string& args)
{
    const std::string cmd = "\"" + sldt::selfExe + "\" --child " + args + " 2>/dev/null";
    std::string out;
#ifdef _WIN32 // build portability only (N22 CI): MSVC names them _popen/_pclose; the test using this is Linux-only
    if (std::FILE* p = ::_popen (cmd.c_str(), "r")) { char b[512]; while (std::fgets (b, sizeof b, p)) out += b; ::_pclose (p); }
#else
    if (std::FILE* p = ::popen (cmd.c_str(), "r")) { char b[512]; while (std::fgets (b, sizeof b, p)) out += b; ::pclose (p); }
#endif
    while (! out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}
} // namespace

// streamed (260 MiB, above the budget) vs image (240 MiB, below it): each with one committed edit in its WAL; the start-up
// peak of a fresh process. Required (owner budget): <= 800 MB; reported against the 256 MiB snapshot budget.
TEST (ReviewR28, StartUpPeakMemoryOfAFreshProcessStreamedAndImage)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    for (const std::uint64_t mib : { 260ull, 240ull })
    {
        const auto base = makeAppStore ("r28-mem-" + std::to_string (mib), mib << 20);
        const auto data = s8 (base / "Data");
        CHECK (runOut ("r28-edit \"" + data + "\"").empty());
        std::error_code ec;
        const auto walB = fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec);
        const auto l = runOut ("r28-startup \"" + data + "\"");
        sldt::note ("store_" + std::to_string (mib) + "mib", "main " + std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20) + " MiB, wal "
                    + std::to_string (walB) + " B -> " + l);
        CHECK (l.find ("ok=1") != std::string::npos);
        long long hwm = 0; if (auto p = l.find ("hwm_mb="); p != std::string::npos) hwm = std::atoll (l.c_str() + p + 7);
        CHECK (hwm > 0 && hwm <= 800);
        fsys::remove_all (base, ec);
    }
#else
    sldt::skip ("Release Linux");
#endif
}
