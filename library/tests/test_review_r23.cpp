// Adversarial review R23 (of c77eb8f "N20 self-review round 22" on 2f9b7f1 / 442234a "N20 bounded saves and background
// apply"): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "util/MiniJson.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "sqlite3.h"
#include "FaultVfs.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <csignal>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string bytesOf (const fsys::path& p) { std::ifstream in (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (in)), {}); }
std::uint32_t be32At (const std::string& b, std::uint64_t at) { auto u = [&] (std::uint64_t i) { return (std::uint32_t) (unsigned char) b[(size_t) i]; }; return u (at) << 24 | u (at + 1) << 16 | u (at + 2) << 8 | u (at + 3); }
// committed rows SQLite's own recovery keeps (a COPY is opened, so the original files stay as they are)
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
} // namespace

#ifndef _WIN32
// ---------------------------------------------------------------------------------------------------------------------
// R23-01 (from the R22-02 fix): openSnapshot now calls an index WAL tail "[tail: uncommitted frames only]" only if NO
// complete frame after the verified prefix fails verification (salts + checksum chain). But SQLite's own frames of an
// UNCOMMITTED index transaction routinely fail that check:
//  * index connections spill (cache_spill=ON, design 4.4); a page spilled earlier in the same transaction is re-spilled
//    IN PLACE (page data only - that frame's checksum is stale) and from then on every new frame is written with zero
//    salts and checksums, which the commit recomputes (SQLite wal.c, iReCksum / walRewriteChecksums);
//  * the first write after a complete checkpoint RESTARTS the WAL at its start (salt1 + 1); journal_size_limit=0
//    truncates the file only when that transaction COMMITS, so the old generation's frames stay behind the new ones.
// A kill during a large index transaction (a scan's completion - the R20-04 shape) is therefore reported by diagnose as
// "index_needs_attention ... committed data may be lost", although SQLite keeps every committed index transaction.
// Before c77eb8f these files were reported as an interrupted write (design 4.4: "Diagnose reports such an index WAL as
// an interrupted index write ... instead of needs attention"). N20B.DiagnoseReportsAnInterruptedIndexSaveAsSuch still
// passes only because its kill (k=400) lands before any re-spill, on a WAL that was never restarted.
// Required (design 4.4, N20B's own requirement): an interrupted index write is reported as such.
TEST (ReviewR23, DiagnoseCallsARealInterruptedIndexWriteAnInterruptedWrite)
{
    const auto base = fsys::path (sldt::tempDir ("r23-01"));
    std::error_code ec;
    int misreported = 0;
    // spill_*: a large index transaction (small cache: it spills, as a scan's completion transaction does) killed before
    //   COMMIT - SQLite re-spills pages it already spilled IN PLACE (data only: that frame's checksum is stale) and writes
    //   every later frame with zero salts/checksums until the commit recomputes them (wal.c iReCksum)
    // commit_restarted: a small index commit (no spill) on a restarted WAL, killed at its 6th WAL write (FaultVfs):
    //   two complete frames of the new generation, then the old generation's frames
    const char* cases[] = { "spill_same_generation", "spill_restarted_wal", "commit_restarted_wal_killed_at_a_write" };
    for (const std::string c : cases)
    {
        const bool restart = c != "spill_same_generation", spill = c.rfind ("spill", 0) == 0;
        const auto data = base / c;
        { app::AppModel m; std::string err; CHECK (m.open (s8 (data), SLD_TEST_WORKER_EXE, err)); }
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            if (! spill && ! sldt::faultvfs::install()) ::_exit (1);
            fs::RootRegistry reg; if (! reg.add ("data", s8 (data), fs::RootKind::Data).ok) ::_exit (2);
            store::Index idx; if (! idx.open (reg, "data").ok) ::_exit (3);
            auto& d = idx.db();
            const std::string pad (900, 'c');
            // 20 committed index transactions (~250 WAL frames, below the 1000-frame automatic checkpoint)
            for (int t = 0; t < 20; ++t)
            {
                if (! d.exec ("BEGIN").ok) ::_exit (4);
                for (int i = 0; i < 40; ++i) d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r23-c-" + std::to_string (t) + "-" + std::to_string (i), pad });
                if (! d.exec ("COMMIT").ok) ::_exit (5);
            }
            if (restart)
            {   // a complete checkpoint (as SQLite's automatic PASSIVE checkpoint makes when no reader is behind): the next
                // write restarts the WAL at its start; the file is truncated only when that write COMMITS
                int lf = -1, ck = -1;
                if (sqlite3_wal_checkpoint_v2 (d.raw(), "main", SQLITE_CHECKPOINT_PASSIVE, &lf, &ck) != SQLITE_OK || lf != ck || lf <= 0) ::_exit (6);
            }
            const std::string upad (900, 'u');
            if (spill)
            {
                if (! d.exec ("PRAGMA cache_size=10").ok) ::_exit (7);
                if (! d.exec ("BEGIN").ok) ::_exit (8);
                for (int i = 0; i < 120; ++i) d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r23-u-" + std::to_string (i), upad });
                ::_exit (9);                                                // the kill
            }
            auto& f = sldt::faultvfs::config();
            f.exitAtWalWrite.store (f.walWrites.load() + 6);
            if (! d.exec ("BEGIN").ok) ::_exit (8);
            for (int i = 0; i < 20; ++i) d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "r23-u-" + std::to_string (i), upad });
            (void) d.exec ("COMMIT");                                       // killed (exit 9) at its 6th WAL write
            ::_exit (10);
        }
        int st = 0; ::waitpid (pid, &st, 0);
        CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 9);
        // the WAL as the kill left it: frames that verify / do not verify after the last commit, by kind
        const auto wal = bytesOf (data / "index.sqlite-wal");
        std::string shape = "wal " + std::to_string (wal.size()) + " bytes";
        int thisGen = 0, zeroSalt = 0, otherGen = 0;
        if (wal.size() >= 32)
        {
            const std::uint32_t pageSize = be32At (wal, 8), s1 = be32At (wal, 16), s2 = be32At (wal, 20);
            const std::uint64_t fs = 24 + (std::uint64_t) pageSize;
            for (std::uint64_t at = 32; at + fs <= wal.size(); at += fs)
            {
                const auto a = be32At (wal, at + 8), b = be32At (wal, at + 12);
                (a == s1 && b == s2 ? thisGen : a == 0 && b == 0 ? zeroSalt : otherGen)++;
            }
            shape += ", frames with this generation's salts " + std::to_string (thisGen) + ", with zero salts " + std::to_string (zeroSalt) + ", of an older generation " + std::to_string (otherGen);
        }
        const auto kept = sqliteCount (data, base / "Sql", "index.sqlite", "SELECT count(*) FROM meta WHERE key LIKE 'r23-c-%'");
        const auto lost = sqliteCount (data, base / "Sql", "index.sqlite", "SELECT count(*) FROM meta WHERE key LIKE 'r23-u-%'");
        const auto dg = app::diagnose (s8 (data), 0);
        mj::Value rep; std::string pe; mj::parse (dg.json, rep, pe);
        const auto idxState = rep.get ("index").get ("state").type == mj::Type::String ? rep.get ("index").get ("state").s : std::string ("?");
        const auto detail = rep.get ("index").get ("detail").type == mj::Type::String ? rep.get ("index").get ("detail").s : std::string ();
        sldt::note (c + "_wal", shape);
        sldt::note (c + "_sqlite_recovery", "committed rows kept " + std::to_string (kept) + " of 800, uncommitted rows " + std::to_string (lost));
        sldt::note (c + "_diagnose", std::string ("healthy=") + (dg.healthy ? "true" : "false") + ", state=" + (rep.get ("state").type == mj::Type::String ? rep.get ("state").s : std::string ("?"))
                                     + ", index state=" + idxState + ", detail=" + detail.substr (0, 230));
        CHECK (kept == 800 && lost == 0);                                   // precondition: an intact index, an interrupted write
        if (restart) CHECK (otherGen > 0);                                  // precondition: the restart shape
        if (idxState != "interrupted_write" || ! dg.healthy) ++misreported;
    }
    CHECK_EQ (misreported, 0);                                              // REQUIRED
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R23-02 (from the R22-03 fix): with writes disabled, Db::armIfWriting decides by the FIRST WORD of sqlite3_sql(st), and
// that word now starts at the first LETTER - leading punctuation is skipped. sqlite3_sql() includes a statement's
// leading comment, so "/* COMMIT */ INSERT ..." or "-- END\nDELETE ..." has the first word COMMIT / END and is ALLOWED:
// a real write runs in a session whose writes are disabled, without an armed commit-intent record (its frames reach the
// WAL unarmed - exactly what the read-only mode must make impossible: a kill during that commit leaves a tail no record
// names, which the bootstrap refuses at every start). Before c77eb8f the first word was "/*" / "--" (refused). No product
// statement starts with such a comment today, so the hole is latent - but it is the guard's only job.
// Required: while writes are disabled, a statement that writes is refused whatever precedes its first keyword.
TEST (ReviewR23, DisabledWritesRefuseAWriteBehindALeadingComment)
{
    const auto base = fsys::path (sldt::tempDir ("r23-02"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    std::error_code ec;
    int allowed = 0;
    {
        store::UserData ud; CHECK (ud.open (reg, "data").ok);
        auto& u = ud.db();
        // writes disabled: any disabled state takes the same branch (here: the wal hook was replaced, as R21-05 / v2 #4)
        (void) u.exec ("PRAGMA wal_autocheckpoint=500");
        const auto why = u.writesDisabled();
        sldt::note ("writes_disabled", why);
        CHECK (! why.empty());                                              // precondition
        const auto plain = u.exec ("INSERT INTO tags (name) VALUES ('plain')");
        sldt::note ("plain_insert", plain.ok ? "ALLOWED" : "refused: " + plain.message.substr (0, 60));
        CHECK (! plain.ok);                                                 // control: refused
        const auto walBefore = fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec);
        const char* sneaky[] = { "/* COMMIT */ INSERT INTO tags (name) VALUES ('sneak-1')",
                                 "-- END\nINSERT INTO tags (name) VALUES ('sneak-2')",
                                 "INSERT INTO tags (name) VALUES ('x'); /*BEGIN*/ INSERT INTO tags (name) VALUES ('sneak-3')" };
        for (const char* s : sneaky)
        {
            const auto r = u.exec (s);
            sldt::note (std::string ("exec: ") + std::string (s).substr (0, 40), r.ok ? "ALLOWED" : "refused: " + r.message.substr (0, 60));
        }
        { const auto r = u.run ("/*RELEASE*/ INSERT INTO tags (name) VALUES (?)", { std::string ("sneak-4") });
          sldt::note ("run: /*RELEASE*/ INSERT", r.ok ? "ALLOWED" : "refused: " + r.message.substr (0, 60)); }
        allowed = (int) u.scalarInt ("SELECT count(*) FROM tags WHERE name LIKE 'sneak-%'").value_or (-1);
        const auto walAfter = fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec);
        const auto rec = bytesOf (base / "Data" / "userdata.sqlite-intent");
        sldt::note ("committed_while_disabled", std::to_string (allowed) + " rows; WAL " + std::to_string (walBefore) + " -> " + std::to_string (walAfter)
                    + " bytes; intent record on disk " + (rec.size() >= 64 && rec.substr (0, 64) == std::string (64, '\0') ? "cleared (nothing armed)" : "armed"));
    }
    CHECK_EQ (allowed, 0);                                                  // REQUIRED
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R22-03 / R21-05 re-check at the app level (expected to hold): a library opened READ ONLY on a full disk refuses every
// change visibly (no "saved"), still backs up, writes nothing to the user data (main file, WAL and record unchanged by
// the session's changes), and the next start with room again opens it normally with everything intact.
TEST (ReviewR23, ReadOnlySessionRefusesEveryChangeHonestlyAndTheNextStartIsNormal)
{
    const auto base = fsys::path (sldt::tempDir ("r23-03"));
    std::error_code ec;
    {   // a library whose last commits grew the store and were never checkpointed (killed after its last commit)
        { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            fs::RootRegistry reg; if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) ::_exit (2);
            store::UserData ud; if (! ud.open (reg, "data").ok) ::_exit (3);
            auto& u = ud.db();
            const std::string pad (3000, 'y');
            u.exec ("BEGIN");
            for (int i = 0; i < 300; ++i) u.run ("INSERT INTO history (at, kind, payload) VALUES (?, 'grow', ?)", { (std::int64_t) i, pad + std::to_string (i) });
            if (! u.exec ("COMMIT").ok) ::_exit (4);
            if (! u.exec ("DELETE FROM history WHERE kind = 'grow'").ok) ::_exit (5);
            if (! u.exec ("INSERT INTO tags (name) VALUES ('owner-tag')").ok) ::_exit (6);
            ::_exit (0);
        }
        int st = 0; ::waitpid (pid, &st, 0);
        CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);
    }
    fsys::create_directories (base / "Export");
    const auto mainSize = fsys::file_size (base / "Data" / "userdata.sqlite", ec);
    const auto out = base / "child.txt";
    const pid_t p2 = ::fork();
    if (p2 == 0)
    {
        ::signal (SIGXFSZ, SIG_IGN);
        struct rlimit rl { (rlim_t) mainSize, (rlim_t) mainSize }; ::setrlimit (RLIMIT_FSIZE, &rl);   // the main file cannot grow
        std::ostringstream o;
        {
            app::AppModel m; m.backgroundApply = true; std::string err;
            const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
            o << (opened ? "opened" : "refused: " + err) << "\n" << m.startNote().substr (0, 60) << "\n";
            if (opened)
            {
                for (int i = 0; i < 20000; ++i) { const auto s = m.applyStatus(); if (s.runs >= 1 && ! s.running) break; std::this_thread::sleep_for (std::chrono::milliseconds (1)); }
                const auto ud0 = bytesOf (base / "Data" / "userdata.sqlite"), wal0 = bytesOf (base / "Data" / "userdata.sqlite-wal"), rec0 = bytesOf (base / "Data" / "userdata.sqlite-intent");
                const auto ex = m.addExport (s8 (base / "Export"));
                o << "addExport " << (ex.ok ? "SAVED" : "refused " + ex.error + " " + ex.detail.substr (0, 50)) << "\n";
                std::string be; const auto rel = m.backup (be);
                o << "backup " << (rel.empty() ? "failed " + be : "ok") << "\n";
                o << "apply_status " << m.applyStatusText().substr (0, 70) << "\n";
                const bool same = ud0 == bytesOf (base / "Data" / "userdata.sqlite") && wal0 == bytesOf (base / "Data" / "userdata.sqlite-wal") && rec0 == bytesOf (base / "Data" / "userdata.sqlite-intent");
                o << "user_data_files " << (same ? "unchanged" : "CHANGED") << "\n";
                o << "roots " << m.roots().size() << "\n";
            }
        }
        std::ofstream (out) << o.str();
        ::_exit (0);
    }
    int st = 0; ::waitpid (p2, &st, 0);
    const auto res = bytesOf (out);
    sldt::note ("read_only_session", res);
    // the next start with room
    std::string err2; std::int64_t owner = -1; bool opened2 = false; std::string note2;
    { app::AppModel m; opened2 = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err2); if (opened2) owner = m.userData().db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'owner-tag'").value_or (-1); note2 = m.startNote(); }
    sldt::note ("next_start", (opened2 ? std::string ("opened") : "refused: " + err2) + ", owner tag " + std::to_string (owner) + ", note '" + note2.substr (0, 60) + "'");
    CHECK (res.rfind ("opened\nYour library is open READ ONLY", 0) == 0);
    CHECK (res.find ("addExport refused") != std::string::npos);
    CHECK (res.find ("backup ok") != std::string::npos);
    CHECK (res.find ("user_data_files unchanged") != std::string::npos);
    CHECK (opened2 && owner == 1 && note2.find ("READ ONLY") == std::string::npos);
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R23-03 (NIT, from the R22-01 fix): ApplyRunner::Status::paused = "! running && last.cancelled". applyIndexEvents checks
// the cancel flag at the TOP of its loop - also after the batch that finished everything - so a Pause pressed during the
// last batch makes a COMPLETE apply report "Index changes PAUSED: n of n applied ... Not finished - they resume when you
// index again or restart the app; re-attach offers of that pass are on hold" (they are not: no cursor exists).
// Required: "paused" is reported only while something is actually left to apply.
TEST (ReviewR23, AnApplyThatFinishedIsNotReportedAsPaused)
{
    const auto base = fsys::path (sldt::tempDir ("r23-03"));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::UserData ud; CHECK (ud.open (reg, "data").ok);
    {
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        CHECK (scan::ensureIndexInstance (idx).ok);
        for (int i = 0; i < 10; ++i)
            CHECK (idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, new_content_hash, generation, at, scan_root)"
                                 " VALUES ('moved', 'src', ?, 'src', ?, ?, ?, 1, 1, 'src')", { "B/f" + std::to_string (i) + ".wav", "A/f" + std::to_string (i) + ".wav", "H" + std::to_string (i), "H" + std::to_string (i) }).ok);
        for (int i = 0; i < 10; ++i) CHECK (ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { "src:A/f" + std::to_string (i) + ".wav" }).ok);
    }
    scan::ApplyRunner* self = nullptr;
    scan::ApplyRunner runner (ud, [&reg] (std::string& e) -> std::unique_ptr<store::Index>
    {
        auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } return x;
    });
    self = &runner;
    runner.control.fixedBatch = 1000;                                       // the whole unit in one batch
    runner.control.at = [&self] (const char* p) { if (std::strcmp (p, "after_commit") == 0) self->cancel(); };   // Pause pressed during that batch
    runner.request();
    for (int i = 0; i < 20000; ++i) { const auto s = runner.status(); if (s.runs >= 1 && ! s.running) break; std::this_thread::sleep_for (std::chrono::milliseconds (1)); }
    const auto s = runner.status();
    runner.stop();
    scan::ApplyProgress pr; CHECK (scan::applyProgress (ud, pr).ok);
    const auto moved = ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location LIKE 'src:B/%'").value_or (-1);
    sldt::note ("run", "applied " + std::to_string (s.last.applied) + ", moved rows " + std::to_string (moved) + ", cursor " + (pr.inProgress ? "present" : "none")
                       + ", status.paused=" + (s.paused ? "true" : "false"));
    CHECK (moved == 10 && ! pr.inProgress);                                 // precondition: everything was applied
    CHECK (! s.paused);                                                     // REQUIRED
    std::error_code ec; fsys::remove_all (base, ec);
}
#endif
