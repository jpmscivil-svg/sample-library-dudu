// Adversarial review R24 (of 5440e2d "N20 self-review round 23" on c77eb8f / 2f9b7f1 / 442234a "N20 bounded saves and
// background apply"): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "util/MiniJson.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "sqlite3.h"
#include "FaultVfs.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#ifndef _WIN32
#include <unistd.h>
#include <sys/wait.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string bytesOf (const fsys::path& p) { std::ifstream in (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (in)), {}); }
std::uint32_t be32At (const std::string& b, std::uint64_t at) { auto u = [&] (std::uint64_t i) { return (std::uint32_t) (unsigned char) b[(size_t) i]; }; return u (at) << 24 | u (at + 1) << 16 | u (at + 2) << 8 | u (at + 3); }
// what SQLite's own recovery keeps (a COPY is opened, so the original files stay as they are)
std::int64_t sqliteCount (const fsys::path& dir, const fsys::path& tmp, const std::string& file, const std::string& sql)
{
    std::error_code ec; fsys::remove_all (tmp, ec); fsys::copy (dir, tmp, fsys::copy_options::recursive, ec);
    std::int64_t n = -1; sqlite3* db = nullptr;
    if (sqlite3_open_v2 (s8 (tmp / file).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2 (db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) n = sqlite3_column_int64 (st, 0);
        sqlite3_finalize (st);
    }
    sqlite3_close_v2 (db);
    fsys::remove_all (tmp, ec);
    return n;
}
struct IndexVerdict { bool healthy = false; std::string state, detail; };
IndexVerdict diagnoseIndex (const fsys::path& data)
{
    const auto dg = app::diagnose (s8 (data), 0);
    mj::Value rep; std::string pe; mj::parse (dg.json, rep, pe);
    IndexVerdict v; v.healthy = dg.healthy;
    v.state = rep.get ("index").get ("state").type == mj::Type::String ? rep.get ("index").get ("state").s : std::string ("?");
    v.detail = rep.get ("index").get ("detail").type == mj::Type::String ? rep.get ("index").get ("detail").s : std::string ();
    return v;
}
} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// R24-01 (R23-01 fix, direction a): the "[tail: uncommitted frames only]" shapes are accepted at ANY position and
// whatever the frame's other fields say:
//   * "all-zero salts and checksums" is accepted for a frame whose page number is 0 too (SQLite never writes page 0 -
//     walEncodeFrame always stores the page number), i.e. for a frame header that was simply ZEROED;
//   * "previous generation" (salt1 - 1) is accepted for the LAST complete frame of a WAL that has no older frame at all.
// Damage that leaves exactly such a shape over the LAST commit frame hides a committed index transaction. Shapes here:
//   (Z) one zeroed, 4 KiB-aligned block of the WAL (the classic lost-write / remapped-sector shape) that covers the end of
//       the last transaction's second-to-last frame and the whole header of its commit frame: the walk stops at the
//       damaged non-commit frame ("this generation, commit 0, stale checksum" - accepted, it is not the last frame), the
//       commit frame now reads as "all zero" - accepted;
//   (P) the last commit frame's salt-1 reads salt1 - 1 (for an odd salt1, a single flipped low bit).
// SQLite's recovery then DROPS that committed (synchronous=FULL, fsynced) index transaction, and diagnose says
// "interrupted_write", healthy. Not covered by the disclosed residual (a WAL CUT inside its last commit frame).
// Required (R21-04 / R22-02's rule): damage that loses a committed index transaction is never reported as an
// interrupted write / healthy.
TEST (ReviewR24, DiagnoseDoesNotCallAZeroedOrMisSaltedLastCommitFrameAnInterruptedWrite)
{
    const auto base = fsys::path (sldt::tempDir ("r24-01"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    std::error_code ec;
    {   // committed index transactions, captured while the WAL holds them (copied before the close)
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        const std::string pad (3000, 'p');
        for (int t = 0; t < 4; ++t)
        {   // each transaction: 3 one-page rows -> several frames (the commit frame is not the only frame)
            CHECK (idx.db().exec ("BEGIN").ok);
            for (int i = 0; i < 3; ++i) CHECK (idx.db().run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r24-t" + std::to_string (t) + "-" + std::to_string (i), pad }).ok);
            CHECK (idx.db().exec ("COMMIT").ok);
        }
        fsys::create_directories (base / "Copy");
        for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal", "userdata.sqlite-intent", "index.sqlite", "index.sqlite-wal" })
            if (fsys::exists (base / "Data" / f)) fsys::copy_file (base / "Data" / f, base / "Copy" / f, fsys::copy_options::overwrite_existing, ec);
        idx.db().close();
    }
    const auto wal0 = bytesOf (base / "Copy" / "index.sqlite-wal");
    CHECK (wal0.size() >= 32);
    if (wal0.size() < 32) return;
    const std::uint32_t pageSize = be32At (wal0, 8), salt1 = be32At (wal0, 16);
    const std::uint64_t frame = 24 + (std::uint64_t) pageSize, n = (wal0.size() - 32) / frame;
    const std::uint64_t last = 32 + (n - 1) * frame, prev = last - frame;
    CHECK ((wal0.size() - 32) % frame == 0 && n >= 4);
    CHECK (be32At (wal0, last + 4) != 0 && be32At (wal0, prev + 4) == 0);   // precondition: last = commit frame, prev = a frame of the same transaction
    const std::uint64_t block = last / 4096 * 4096;
    CHECK (block > prev + 24 && last + 24 <= block + 4096);                // precondition: the block holds the commit frame's header, not prev's
    sldt::note ("index_wal", std::to_string (wal0.size()) + " bytes, page " + std::to_string (pageSize) + ", " + std::to_string (n) + " frames, last commit frame at "
                + std::to_string (last) + ", zeroed block [" + std::to_string (block) + ", " + std::to_string (block + 4096) + "), salt1 " + (salt1 & 1 ? "odd" : "even"));
    struct Case { const char* name; int kind; };
    const Case cases[] = { { "zeroed_4k_block_over_the_last_commit_frame_header", 0 }, { "last_commit_frame_salt1_reads_salt1_minus_1", 1 } };
    int misreported = 0;
    for (const auto& c : cases)
    {
        const auto dir = base / (std::string ("Case-") + c.name);
        fsys::remove_all (dir, ec); fsys::copy (base / "Copy", dir, fsys::copy_options::recursive, ec);
        {
            std::fstream f (dir / "index.sqlite-wal", std::ios::binary | std::ios::in | std::ios::out);
            if (c.kind == 0) { const std::string z (4096, '\0'); f.seekp ((std::streamoff) block); f.write (z.data(), (std::streamsize) z.size()); }
            else
            {
                const std::uint32_t v = salt1 - 1u; const char b[4] = { (char) (v >> 24), (char) (v >> 16), (char) (v >> 8), (char) v };
                f.seekp ((std::streamoff) (last + 8)); f.write (b, 4);
            }
        }
        const auto keptAll = sqliteCount (dir, base / "Sql", "index.sqlite", "SELECT count(*) FROM meta WHERE key LIKE 'r24-t%'");
        const auto keptLast = sqliteCount (dir, base / "Sql", "index.sqlite", "SELECT count(*) FROM meta WHERE key LIKE 'r24-t3-%'");
        const auto v = diagnoseIndex (dir);
        sldt::note (c.name, std::string ("SQLite keeps ") + std::to_string (keptAll) + " of 12 committed rows (" + std::to_string (keptLast) + " of the last transaction's 3); diagnose healthy="
                            + (v.healthy ? "true" : "false") + ", index state=" + v.state + ", detail=" + v.detail.substr (0, 200));
        CHECK (keptLast == 0);                                              // precondition: a committed transaction IS lost
        if (v.healthy || v.state == "interrupted_write") ++misreported;
    }
    CHECK_EQ (misreported, 0);                                              // REQUIRED
    fsys::remove_all (base, ec);
}

#ifndef _WIN32
// ---------------------------------------------------------------------------------------------------------------------
// R24-02 (R23-01 fix, direction b): genuine interrupted index writes that are still reported as "committed data may be
// lost". Kill (FaultVfs _exit) at EVERY WAL write of one index transaction, for three transaction shapes:
//   restart_commit        a small commit on a restarted WAL (first write after a complete checkpoint);
//   spill_commit          a large transaction that spills (cache_size 10, pages re-spilled in place) and commits;
//   spill_commit_restart  the same on a restarted WAL.
// After each kill SQLite's own recovery keeps every committed row and none of the interrupted transaction (checked), so
// the index is intact and the write was interrupted.
// Expected weak spot (by reading Db.cpp:398-406): SQLite writes a frame's 24-byte header and its page as TWO writes
// (wal.c walWriteOneFrame); on a restarted WAL a kill between them leaves a COMPLETE-sized frame (the old generation's
// page beneath a new header) with a stale checksum. For the commit frame that header carries the commit mark, so the
// rule "no frame claiming a commit" reports it as possible damage. Also a page re-spilled in place into the LAST frame.
// Required (design 4.4; N20B.DiagnoseReportsAnInterruptedIndexSaveAsSuch): every such kill is reported as an
// interrupted index write.
TEST (ReviewR24, DiagnoseCallsAKillAtEveryWalWriteOfAnIndexTransactionAnInterruptedWrite)
{
    const auto base = fsys::path (sldt::tempDir ("r24-02"));
    std::error_code ec;
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Seed"), SLD_TEST_WORKER_EXE, err)); }
    const char* cases[] = { "restart_commit", "spill_commit", "spill_commit_restart" };
    int misreportedTotal = 0, killsTotal = 0;
    for (const std::string c : cases)
    {
        const bool restart = c.find ("restart") != std::string::npos, spill = c.rfind ("spill", 0) == 0;
        const int rowsFinal = spill ? 120 : 12;
        // child: k > 0 -> killed at the k-th WAL write of the final transaction; k == 0 -> runs it and reports its writes
        auto child = [&] (const fsys::path& data, std::int64_t k) -> int
        {
            const pid_t pid = ::fork();
            if (pid == 0)
            {
                if (! sldt::faultvfs::install()) ::_exit (1);
                fs::RootRegistry reg; if (! reg.add ("data", s8 (data), fs::RootKind::Data).ok) ::_exit (2);
                store::Index idx; if (! idx.open (reg, "data").ok) ::_exit (3);
                auto& d = idx.db();
                const std::string pad (900, 'c');
                for (int t = 0; t < 8; ++t)
                {
                    if (! d.exec ("BEGIN").ok) ::_exit (4);
                    for (int i = 0; i < 10; ++i) d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r24-c-" + std::to_string (t) + "-" + std::to_string (i), pad });
                    if (! d.exec ("COMMIT").ok) ::_exit (5);
                }
                if (restart)
                {
                    int lf = -1, ck = -1;
                    if (sqlite3_wal_checkpoint_v2 (d.raw(), "main", SQLITE_CHECKPOINT_PASSIVE, &lf, &ck) != SQLITE_OK || lf != ck || lf <= 0) ::_exit (6);
                }
                if (spill && ! d.exec ("PRAGMA cache_size=10").ok) ::_exit (7);
                auto& f = sldt::faultvfs::config();
                const auto before = f.walWrites.load();
                if (k > 0) f.exitAtWalWrite.store (before + k);
                const std::string upad (900, 'u');
                if (! d.exec ("BEGIN").ok) ::_exit (8);
                for (int i = 0; i < rowsFinal; ++i) d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r24-u-" + std::to_string ((i * 37) % rowsFinal), upad + std::to_string (i) });
                if (! d.exec ("COMMIT").ok) ::_exit (10);
                std::ofstream (data / "writes.txt") << (f.walWrites.load() - before);
                ::_exit (0);
            }
            int st = 0; ::waitpid (pid, &st, 0);
            return WIFEXITED (st) ? WEXITSTATUS (st) : -1;
        };
        const auto dry = base / "Dry";
        fsys::remove_all (dry, ec); fsys::copy (base / "Seed", dry, fsys::copy_options::recursive, ec);
        CHECK_EQ (child (dry, 0), 0);
        std::int64_t writes = 0; { std::ifstream in (dry / "writes.txt"); in >> writes; }
        fsys::remove_all (dry, ec);
        CHECK (writes > 2);
        int misreported = 0, kills = 0, skipped = 0;
        std::string firstBad, badKs;
        for (std::int64_t k = 1; k <= writes; ++k)
        {
            const auto data = base / "K";
            fsys::remove_all (data, ec); fsys::copy (base / "Seed", data, fsys::copy_options::recursive, ec);
            const int rc = child (data, k);
            if (rc != 9) { ++skipped; continue; }
            const auto kept = sqliteCount (data, base / "Sql", "index.sqlite", "SELECT count(*) FROM meta WHERE key LIKE 'r24-c-%'");
            const auto lost = sqliteCount (data, base / "Sql", "index.sqlite", "SELECT count(*) FROM meta WHERE key LIKE 'r24-u-%'");
            if (kept != 80 || lost != 0) { ++skipped; continue; }                 // not an intact index + interrupted write
            ++kills;
            const auto v = diagnoseIndex (data);
            // nothing of the transaction reached the WAL yet (a kill at its first write): "ok" is right too
            if (! v.healthy || (v.state != "interrupted_write" && v.state != "ok"))
            {
                ++misreported;
                badKs += (badKs.empty() ? "" : ",") + std::to_string (k);
                if (firstBad.empty())
                {   // the shape the kill left
                    const auto wal = bytesOf (data / "index.sqlite-wal");
                    std::string shape;
                    if (wal.size() >= 32)
                    {
                        const std::uint32_t ps = be32At (wal, 8), s1 = be32At (wal, 16), s2 = be32At (wal, 20);
                        const std::uint64_t fs = 24 + (std::uint64_t) ps, nf = (wal.size() - 32) / fs;
                        shape = std::to_string (wal.size()) + " bytes, " + std::to_string (nf) + " complete frames + " + std::to_string ((wal.size() - 32) % fs) + " partial bytes; ";
                        int cur = 0, zero = 0, old = 0;
                        for (std::uint64_t at = 32; at + fs <= wal.size(); at += fs) { const auto a = be32At (wal, at + 8), b = be32At (wal, at + 12); (a == s1 && b == s2 ? cur : a == 0 && b == 0 ? zero : old)++; }
                        shape += "this generation " + std::to_string (cur) + ", zero salts " + std::to_string (zero) + ", older " + std::to_string (old);
                    }
                    firstBad = "k=" + std::to_string (k) + " of " + std::to_string (writes) + ": " + shape + "; diagnose healthy=" + (v.healthy ? "true" : "false") + ", state=" + v.state + ", detail=" + v.detail.substr (0, 200);
                }
            }
        }
        sldt::note (c, std::to_string (writes) + " WAL writes; " + std::to_string (kills) + " kills left an intact index + interrupted write (" + std::to_string (skipped) + " other); misreported "
                       + std::to_string (misreported) + (badKs.empty() ? std::string() : " at k=" + badKs));
        if (! firstBad.empty()) sldt::note (c + "_first_misreport", firstBad);
        misreportedTotal += misreported; killsTotal += kills;
    }
    CHECK (killsTotal > 0);
    CHECK_EQ (misreportedTotal, 0);                                         // REQUIRED
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R23-02 re-check (expected to HOLD): with writes disabled, no disguised write reaches the WAL and every statement the
// product needs in a read-only session (reads, deferred/immediate transactions, savepoints, connection pragmas) runs.
TEST (ReviewR24, DisabledWritesRefuseEveryDisguisedWriteAndAllowWhatAReadOnlySessionNeeds)
{
    const auto base = fsys::path (sldt::tempDir ("r24-03"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    std::error_code ec;
    int allowedWrites = 0, refusedNeeded = 0;
    {
        store::UserData ud; CHECK (ud.open (reg, "data").ok);
        auto& u = ud.db();
        (void) u.exec ("PRAGMA wal_autocheckpoint=500");                   // writes disabled (hook replaced), as R23's test
        CHECK (! u.writesDisabled().empty());
        const auto tags0 = u.scalarInt ("SELECT count(*) FROM tags").value_or (-1);
        const auto uv0 = u.scalarInt ("PRAGMA user_version").value_or (-1);
        const auto walBefore = bytesOf (base / "Data" / "userdata.sqlite-wal"), recBefore = bytesOf (base / "Data" / "userdata.sqlite-intent");
        const char* writes[] = {
            "INSERT INTO tags (name) VALUES ('w1')", "REPLACE INTO tags (name) VALUES ('w2')", "WITH x AS (SELECT 1) INSERT INTO tags (name) SELECT 'w3' FROM x",
            "INSERT INTO tags (name) VALUES ('w4') RETURNING id", "PRAGMA user_version=77", "PRAGMA main.user_version=78", "PRAGMA user_version = 79",
            "PRAGMA cache_spill=ON; INSERT INTO tags (name) VALUES ('w5')", "BEGIN; INSERT INTO tags (name) VALUES ('w6'); COMMIT;", "BEGIN IMMEDIATE; INSERT INTO tags (name) VALUES ('w7'); END",
            "SAVEPOINT s1; INSERT INTO tags (name) VALUES ('w8'); RELEASE s1;", "PRAGMA journal_mode=DELETE", "VACUUM", "ANALYZE", "REINDEX", "PRAGMA optimize",
            "PRAGMA incremental_vacuum", "PRAGMA wal_checkpoint(TRUNCATE)", "CREATE TABLE IF NOT EXISTS w9 (x)", "DELETE FROM tags", "UPDATE tags SET name = name || 'x'",
            "COMMIT TRANSACTION w10", "BEGIN /**/ IMMEDIATE", "PRAGMA foreign_keys=ON/* */;INSERT INTO tags (name) VALUES ('w11')", "PRAGMA locking_mode=EXCLUSIVE\n;\nINSERT INTO tags (name) VALUES ('w12')" };
        std::string allowedList;
        for (const char* s : writes)
        {
            const auto r = u.exec (s);
            if (r.ok) { ++allowedWrites; allowedList += std::string (" [") + s + "]"; }
            if (u.inTransaction()) (void) u.exec ("ROLLBACK");
        }
        { const auto r = u.run ("/**/INSERT INTO tags (name) VALUES (?)", { std::string ("w13") }); if (r.ok) { ++allowedWrites; allowedList += " [run w13]"; } }
        sldt::note ("disguised_writes_allowed", std::to_string (allowedWrites) + allowedList);
        const auto tags1 = u.scalarInt ("SELECT count(*) FROM tags").value_or (-1);
        const auto uv1 = u.scalarInt ("PRAGMA user_version").value_or (-1);
        CHECK_EQ (tags1, tags0); CHECK_EQ (uv1, uv0);
        CHECK (bytesOf (base / "Data" / "userdata.sqlite-wal") == walBefore);
        CHECK (bytesOf (base / "Data" / "userdata.sqlite-intent") == recBefore);
        // what a read-only session needs
        const char* needed[] = { "SELECT count(*) FROM tags", "BEGIN", "COMMIT", "BEGIN IMMEDIATE", "SELECT 1", "COMMIT", "BEGIN DEFERRED TRANSACTION", "END TRANSACTION",
                                 "SAVEPOINT a", "RELEASE a", "SAVEPOINT b", "ROLLBACK TO b", "RELEASE SAVEPOINT b", "PRAGMA foreign_keys=ON", "PRAGMA cache_spill=OFF",
                                 "PRAGMA defer_foreign_keys=OFF", "PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;" };
        std::string refusedList;
        for (const char* s : needed) { const auto r = u.exec (s); if (! r.ok) { ++refusedNeeded; refusedList += std::string (" [") + s + ": " + r.message.substr (0, 50) + "]"; } }
        if (u.inTransaction()) (void) u.exec ("ROLLBACK");
        { store::Db::Tx tx (u); if (! tx.active()) { ++refusedNeeded; refusedList += " [Db::Tx]"; } else { std::vector<store::Row> rows; if (! u.query ("SELECT name FROM tags", {}, rows).ok) ++refusedNeeded; (void) tx.commit(); } }
        { store::Db::ReadTx tx (u); if (! tx.beginResult().ok) { ++refusedNeeded; refusedList += " [ReadTx]"; } }
        sldt::note ("needed_refused", std::to_string (refusedNeeded) + refusedList);
    }
    CHECK_EQ (allowedWrites, 0);                                            // REQUIRED
    CHECK_EQ (refusedNeeded, 0);                                            // REQUIRED
    fsys::remove_all (base, ec);
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// R24-03 (5440e2d's revised R20-scale criterion, static): N20B.R20ScaleRenameIsAppliedInTheBackgroundWithinBudgets now
// checks the worst owner-edit wait during the apply against max(300 ms, outside + 100 ms), where `outside` is the worst
// edit wait while NO apply runs - INCLUDING the scan phase, i.e. under the product's own scan load (its completion
// transaction's WAL writes and fsyncs). The commit calls that "the storage's own worst stall"; it is not: any slow
// scan-phase edit raises the apply's allowance without limit, so an apply batch that holds the user data for seconds
// (a regression of the batch bound) passes whenever the scan once stalled an edit as long. The wait the apply itself
// causes - lockwait_apply (the wait for the user-data connection) - is now measured but NOT asserted.
// Required (non-negotiable "UI responsive" / "no weakened tests"): the worst-case criterion stays bounded by what the
// apply causes - e.g. assert the lock wait during the apply (<= ~300 ms), and take any storage baseline from the idle
// phase only.
TEST (ReviewR24, R20ScaleWorstCaseWaitCriterionIsNotRaisedByTheScanPhase)
{
    const auto src = bytesOf (fsys::path (__FILE__).parent_path() / "test_n20_bounded.cpp");
    CHECK (! src.empty());
    const auto at = src.find ("edit_outside_apply_max_ms=\" << std::max (");
    const auto eol = at == std::string::npos ? std::string::npos : src.find ('\n', at);
    const std::string outsideExpr = at == std::string::npos ? std::string() : src.substr (at, eol - at);
    const bool outsideUsesScan = outsideExpr.find ("edit[Scan]") != std::string::npos;
    const bool relaxed = src.find ("CHECK (mx <= std::max (300.0, outside + 100.0))") != std::string::npos;
    bool lockWaitAsserted = false;
    for (size_t p = src.find ("CHECK"); p != std::string::npos; p = src.find ("CHECK", p + 5))
    {
        const auto e = src.find (';', p);
        const auto stmt = src.substr (p, e - p);
        if (stmt.find ("lockWait") != std::string::npos || stmt.find ("lockwait") != std::string::npos) lockWaitAsserted = true;
    }
    sldt::note ("criterion", std::string ("worst-case relaxed to max(300, outside+100): ") + (relaxed ? "yes" : "no") + "; outside includes the scan phase: " + (outsideUsesScan ? "yes" : "no")
                + "; apply lock wait asserted: " + (lockWaitAsserted ? "yes" : "no"));
    CHECK (! (relaxed && outsideUsesScan && ! lockWaitAsserted));         // REQUIRED
}

#ifndef _WIN32
// ---------------------------------------------------------------------------------------------------------------------
// R24-04 (design 4.4 / R21-04 path in Diagnose.cpp:94-99): when the index WAL ends with an interrupted write, diagnose
// returns "interrupted_write" (healthy) at once - BEFORE anything of the index's committed state is checked (no
// quick_check: the snapshot refused at the WAL step, so no image was ever built). The same index with a clean WAL is
// quick_checked (openSnapshot refuses "snapshot_corrupt" -> "unreadable"). So a damaged index is reported healthy
// exactly when it also carries an interrupted write - the common state after a crash.
// Here: committed index rows, checkpointed into the main file; one committed page of the main file damaged (invalid
// b-tree page type); then an interrupted (spilling) index transaction, killed. SQLite's recovered state fails
// quick_check; diagnose says healthy.
// Required ("diagnose fails closed"): an index whose committed state is damaged is never reported healthy.
TEST (ReviewR24, DiagnoseChecksTheCommittedIndexEvenWhenItsWalEndsWithAnInterruptedWrite)
{
    const auto base = fsys::path (sldt::tempDir ("r24-04"));
    std::error_code ec;
    const auto data = base / "Data";
    { app::AppModel m; std::string err; CHECK (m.open (s8 (data), SLD_TEST_WORKER_EXE, err)); }
    // 1. committed rows, checkpointed (main file holds them; WAL empty)
    {
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        const std::string pad (900, 'c');
        CHECK (idx.db().exec ("BEGIN").ok);
        for (int i = 0; i < 200; ++i) idx.db().run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r24-d-" + std::to_string (i), pad });
        CHECK (idx.db().exec ("COMMIT").ok);
        CHECK (idx.db().checkpoint().complete());
        idx.db().close();
    }
    // 2. damage one committed page of the main file: the last page (a b-tree page of meta) gets an invalid page type
    const auto mainSize = fsys::file_size (data / "index.sqlite", ec);
    std::uint32_t pageSize = 0;
    { const auto h = bytesOf (data / "index.sqlite"); pageSize = (std::uint32_t) (unsigned char) h[16] << 8 | (unsigned char) h[17]; if (pageSize == 1) pageSize = 65536; }
    CHECK (pageSize >= 512 && mainSize >= 4 * (std::uint64_t) pageSize);
    { std::fstream f (data / "index.sqlite", std::ios::binary | std::ios::in | std::ios::out); f.seekp ((std::streamoff) (mainSize - pageSize)); const char bad = 0x07; f.write (&bad, 1); }
    const auto cleanVerdict = diagnoseIndex (data);                        // control: the damage with a clean WAL
    // 3. an interrupted index write (a spilling transaction, killed before COMMIT) on top
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        fs::RootRegistry reg; if (! reg.add ("data", s8 (data), fs::RootKind::Data).ok) ::_exit (2);
        store::Index idx; if (! idx.open (reg, "data").ok) ::_exit (3);
        auto& d = idx.db();
        if (! d.exec ("PRAGMA cache_size=10").ok) ::_exit (4);
        if (! d.exec ("BEGIN").ok) ::_exit (5);
        const std::string upad (900, 'u');
        for (int i = 0; i < 80; ++i) d.run ("INSERT INTO index_events (kind, root_id, rel_path, generation, at, scan_root) VALUES ('replaced', 'src', ?, 1, 1, 'src')", { "u" + std::to_string (i) + upad });
        ::_exit (9);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 9);
    const auto walSize = fsys::file_size (data / "index.sqlite-wal", ec);
    // what SQLite's recovery of the same files finds
    std::string qc = "?";
    {
        const auto tmp = base / "Sql";
        fsys::remove_all (tmp, ec); fsys::copy (data, tmp, fsys::copy_options::recursive, ec);
        sqlite3* db = nullptr;
        if (sqlite3_open_v2 (s8 (tmp / "index.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
        {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2 (db, "PRAGMA quick_check", -1, &q, nullptr) == SQLITE_OK && sqlite3_step (q) == SQLITE_ROW) qc = (const char*) sqlite3_column_text (q, 0);
            sqlite3_finalize (q);
        }
        sqlite3_close_v2 (db);
        fsys::remove_all (tmp, ec);
    }
    const auto v = diagnoseIndex (data);
    sldt::note ("clean_wal_control", std::string ("healthy=") + (cleanVerdict.healthy ? "true" : "false") + ", index state=" + cleanVerdict.state + ", detail=" + cleanVerdict.detail.substr (0, 120));
    sldt::note ("with_interrupted_write", "index wal " + std::to_string (walSize) + " bytes; SQLite's recovered index: quick_check=" + qc.substr (0, 100) + "; diagnose healthy=" + (v.healthy ? "true" : "false")
                + ", index state=" + v.state + ", detail=" + v.detail.substr (0, 160));
    CHECK (walSize > 0 && qc != "ok" && ! cleanVerdict.healthy);           // preconditions: the committed index IS damaged (control: reported)
    CHECK (! v.healthy);                                                    // REQUIRED
    fsys::remove_all (base, ec);
}
#endif
