// Adversarial review R22 (of 2f9b7f1 "N20 self-review round 21" on top of 442234a "N20 bounded saves and background
// apply"): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "util/MiniJson.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "sqlite3.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <regex>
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
std::string slurp (const fsys::path& p) { std::ifstream in (p); return std::string ((std::istreambuf_iterator<char> (in)), {}); }
const fsys::path kMainCpp = fsys::path (__FILE__).parent_path().parent_path() / "app" / "Main.cpp";
} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// R22-01: design v2 4.5 / non-negotiable "partial operations never shown as complete". R21-03 made Cancel PAUSE the
// background apply (ApplyRunner::cancel). A paused run ends like a finished one: status().running = false, no error, and
// AppModel::applyStatusText() - the only text that says index changes are pending - returns "" although the durable
// cursor says the unit is in progress (and thousands of moves are not applied). The GUI (Main.cpp timerCallback) then
// shows the run's totals ("moves followed: N") with no word that the rest is paused.
// Required: after a paused run, while the cursor exists, the status text says the index changes are not complete.
TEST (ReviewR22, PausedBackgroundApplyIsNeverShownAsComplete)
{
    const auto base = fsys::path (sldt::tempDir ("r22-01"));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    const int N = 20000;
    {   // one scan's pending moves (a top-folder rename), each source with owner data
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        store::UserData ud; CHECK (ud.open (reg, "data").ok);
        CHECK (idx.db().exec ("BEGIN").ok);
        for (int i = 0; i < N; ++i)
            idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, new_content_hash, generation, at, scan_root)"
                          " VALUES ('moved', 'src', ?, 'src', ?, ?, ?, 1, 1, 'src')", { "Pack2/f" + std::to_string (i) + ".wav", "Pack/f" + std::to_string (i) + ".wav", "H" + std::to_string (i), "H" + std::to_string (i) });
        CHECK (idx.db().exec ("COMMIT").ok);
        CHECK (ud.db().exec ("BEGIN").ok);
        for (int i = 0; i < N; ++i) ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { "src:Pack/f" + std::to_string (i) + ".wav" });
        CHECK (ud.db().exec ("COMMIT").ok);
    }
    std::string text, progress; bool cancelled = false; std::int64_t done = 0, total = 0;
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 20000; ++i) { const auto s = m.applyStatus(); if ((s.running && s.done > 0) || s.runs >= 1) break; std::this_thread::sleep_for (std::chrono::milliseconds (1)); }
        m.cancelApply();                                                   // the owner presses Cancel (Main.cpp R21-03)
        for (int i = 0; i < 20000; ++i) { const auto s = m.applyStatus(); if (s.runs >= 1 && ! s.running) break; std::this_thread::sleep_for (std::chrono::milliseconds (1)); }
        const auto st = m.applyStatus();
        cancelled = st.last.cancelled; done = st.last.applied; total = N;
        scan::ApplyProgress pr; CHECK (scan::applyProgress (m.userData(), pr).ok);
        progress = pr.inProgress ? "cursor " + std::to_string (pr.lo) + ".." + std::to_string (pr.hi) + " phase " + pr.phase + " pos " + std::to_string (pr.pos) : "no cursor";
        text = m.applyStatusText();
        CHECK (pr.inProgress);                                            // precondition: the unit is NOT complete
    }
    sldt::note ("paused_run", std::string (cancelled ? "cancelled" : "not cancelled") + ", applied " + std::to_string (done) + " of " + std::to_string (total) + ", " + progress);
    sldt::note ("applyStatusText_after_pause", text.empty() ? std::string ("(empty - nothing says the apply is incomplete)") : text);
    CHECK (cancelled);
    CHECK (done < total);
    CHECK (! text.empty());                                               // REQUIRED: the incomplete apply is visible
    std::error_code ec; fsys::remove_all (base, ec);
}

// R22-01 (GUI side, static - the JUCE window cannot be driven here): Main.cpp's end-of-run text is built from
// ApplyRunner::Status::last (moves followed / offers / error) and never looks at last.cancelled, so a paused apply is
// reported exactly like a finished one. Required: the run-result text distinguishes a paused (cancelled) run.
TEST (ReviewR22, GuiRunResultSaysWhenTheApplyWasPaused)
{
    const auto src = slurp (kMainCpp);
    CHECK (! src.empty());
    const bool mentions = std::regex_search (src, std::regex (R"((as\.last|\bf)\.cancelled)"));
    sldt::note ("main_cpp_reads_last_cancelled", mentions ? "yes" : "no");
    CHECK (mentions);
}

// ---------------------------------------------------------------------------------------------------------------------
// R22-02: R21-04's classification (Db::openSnapshot) calls a tail "[uncommitted frames only]" when no frame after the
// last verified commit has the generation's salts AND a non-zero commit field. Damage to exactly those fields of the
// LAST committed transaction's commit frame (one flipped salt bit, or a zeroed commit field) removes the only witness:
// the damaged commit frame fails its checksum, the verified prefix ends one transaction early, and the tail - a whole
// COMMITTED transaction - is classified as an interrupted write. Diagnose then reports "interrupted_write", healthy, and
// SQLite's recovery at the next start drops that committed index transaction (its index_events are lost).
// Required (R21-04's own rule): damage in a committed frame is never reported as an interrupted save / healthy.
TEST (ReviewR22, DiagnoseDoesNotPassADamagedLastCommitFrameOffAsAnInterruptedSave)
{
    const auto base = fsys::path (sldt::tempDir ("r22-02"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    std::error_code ec;
    {   // several committed index transactions, captured while the WAL holds them (copied before the close)
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        for (int t = 0; t < 4; ++t)
            CHECK (idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, generation, at, scan_root) VALUES ('replaced', 'src', ?, 1, 1, 'src')", { "x" + std::to_string (t) + ".wav" }).ok);
        fsys::create_directories (base / "Copy");
        for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal", "userdata.sqlite-intent", "index.sqlite", "index.sqlite-wal" })
            if (fsys::exists (base / "Data" / f)) fsys::copy_file (base / "Data" / f, base / "Copy" / f, fsys::copy_options::overwrite_existing, ec);
        idx.db().close();
    }
    const auto size = fsys::file_size (base / "Copy" / "index.sqlite-wal", ec);
    std::uint32_t pageSize = 0;
    { std::ifstream f (base / "Copy" / "index.sqlite-wal", std::ios::binary); unsigned char h[32]; f.read ((char*) h, 32); pageSize = (std::uint32_t) h[8] << 24 | (std::uint32_t) h[9] << 16 | (std::uint32_t) h[10] << 8 | h[11]; }
    const std::uint64_t frame = 24 + (std::uint64_t) pageSize;
    CHECK (pageSize >= 512 && (size - 32) % frame == 0 && (size - 32) / frame >= 4);
    const std::uint64_t last = 32 + ((size - 32) / frame - 1) * frame;    // the commit frame of the last transaction
    sldt::note ("index_wal", std::to_string (size) + " bytes, " + std::to_string ((size - 32) / frame) + " frames, last frame at " + std::to_string (last));
    struct Case { const char* name; std::uint64_t at; unsigned char x; bool zero4; };
    const Case cases[] = { { "salt1_bit_flip_in_last_commit_frame", last + 8, 0x01, false }, { "commit_field_zeroed_in_last_commit_frame", last + 4, 0, true } };
    int misreported = 0;
    for (const auto& c : cases)
    {
        const auto dir = base / (std::string ("Case-") + c.name);
        fsys::remove_all (dir, ec); fsys::copy (base / "Copy", dir, fsys::copy_options::recursive, ec);
        {
            std::fstream f (dir / "index.sqlite-wal", std::ios::binary | std::ios::in | std::ios::out);
            if (c.zero4) { const char z[4] = { 0, 0, 0, 0 }; f.seekp ((std::streamoff) c.at); f.write (z, 4); }
            else { char b = 0; f.seekg ((std::streamoff) c.at); f.read (&b, 1); b = (char) (b ^ c.x); f.seekp ((std::streamoff) c.at); f.write (&b, 1); }
        }
        // what the next start's SQLite recovery keeps: the committed rows of the 4 transactions
        std::int64_t survive = -1;
        {
            const auto tmp = base / (std::string ("Sql-") + c.name);
            fsys::remove_all (tmp, ec); fsys::copy (dir, tmp, fsys::copy_options::recursive, ec);
            sqlite3* db = nullptr;
            if (sqlite3_open_v2 (s8 (tmp / "index.sqlite").c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK)
            {
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2 (db, "SELECT count(*) FROM index_events WHERE rel_path LIKE 'x%.wav'", -1, &st, nullptr) == SQLITE_OK && sqlite3_step (st) == SQLITE_ROW) survive = sqlite3_column_int64 (st, 0);
                sqlite3_finalize (st);
            }
            sqlite3_close_v2 (db);
        }
        const auto d = app::diagnose (s8 (dir), 0);
        const bool interrupted = d.json.find ("interrupted_write") != std::string::npos;
        sldt::note (c.name, std::string ("healthy=") + (d.healthy ? "true" : "false") + ", index_state=" + (interrupted ? "interrupted_write" : "other")
                            + ", committed index events SQLite keeps: " + std::to_string (survive) + " of 4");
        if (d.healthy || interrupted) ++misreported;
    }
    CHECK_EQ (misreported, 0);
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R22-03 / R22-04 / R22-05: the read-only session of R21-05 (full disk at start).
#ifndef _WIN32
namespace
{
// a library whose last commits grew the store and were never checkpointed (session killed after its last commit);
// `bigRewrite`: the WAL also rewrites every existing page (a checkpoint attempt then rewrites ~2.5 MB of the main file)
void grownLibrary (const fsys::path& base, bool bigRewrite)
{
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        fs::RootRegistry reg; if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) ::_exit (2);
        store::UserData ud; if (! ud.open (reg, "data").ok) ::_exit (3);
        auto& u = ud.db();
        if (bigRewrite)
        {   // ~600 one-page rows, checkpointed (the main file holds them); then every row rewritten + growth, not checkpointed
            const std::string pad (3000, 'p');
            u.exec ("BEGIN");
            for (int i = 0; i < 600; ++i) u.run ("INSERT INTO history (at, kind, payload) VALUES (?, 'k1', ?)", { (std::int64_t) i, pad + std::to_string (i) });
            if (! u.exec ("COMMIT").ok) ::_exit (4);
            u.checkpoint();
            if (! u.exec ("UPDATE history SET kind = 'k2'").ok) ::_exit (5);
            u.exec ("BEGIN");
            for (int i = 0; i < 30; ++i) u.run ("INSERT INTO history (at, kind, payload) VALUES (?, 'k3', ?)", { (std::int64_t) i, pad + std::to_string (i) });
            if (! u.exec ("COMMIT").ok) ::_exit (6);
        }
        else
        {   // the store grows by ~1.2 MB (one-page rows: < 1000 WAL frames, so no automatic checkpoint), then the rows
            // are deleted again (the pages stay: a checkpoint must still grow the main file); one owner row remains
            const std::string pad (3000, 'y');
            u.exec ("BEGIN");
            for (int i = 0; i < 300; ++i) u.run ("INSERT INTO history (at, kind, payload) VALUES (?, 'grow', ?)", { (std::int64_t) i, pad + std::to_string (i) });
            if (! u.exec ("COMMIT").ok) ::_exit (4);
            if (! u.exec ("DELETE FROM history WHERE kind = 'grow'").ok) ::_exit (5);
            if (! u.exec ("INSERT INTO tags (name) VALUES ('owner-tag')").ok) ::_exit (6);
        }
        ::_exit (0);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);
}
std::int64_t mtimeNs (const fsys::path& p) { struct stat s {}; if (::stat (s8 (p).c_str(), &s) != 0) return -1; return (std::int64_t) s.st_mtim.tv_sec * 1000000000LL + s.st_mtim.tv_nsec; }
} // namespace

// R22-03: R21-05's fix lets UserData::open succeed READ ONLY on a full disk (ReviewR21's test checks only that), but the
// app's open still refuses the library: AppModel::openImpl runs Db::exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN
// IMMEDIATE; COMMIT;"). Db::exec prepares statement by statement; Db::armIfWriting's allow-list compares the first word
// of sqlite3_sql(st) - which for a statement prepared from a multi-statement string INCLUDES its ';' - so "COMMIT;"
// (inside the write transaction BEGIN IMMEDIATE opened) is not "COMMIT" and is refused. The owner is told "user data in
// use by another instance" (wrong cause) and cannot open the intact library until the disk has room.
// Required: an intact library whose WAL cannot be checkpointed right now opens in the app (read only).
TEST (ReviewR22, FullDiskAtStartOpensTheLibraryInTheApp)
{
    const auto base = fsys::path (sldt::tempDir ("r22-03"));
    grownLibrary (base, false);
    std::error_code ec;
    const auto mainSize = fsys::file_size (base / "Data" / "userdata.sqlite", ec);
    sldt::note ("main_and_wal_bytes", std::to_string (mainSize) + " / " + std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec)));
    const auto out = base / "child.txt";
    const pid_t p2 = ::fork();
    if (p2 == 0)
    {
        ::signal (SIGXFSZ, SIG_IGN);
        struct rlimit rl { (rlim_t) mainSize, (rlim_t) mainSize }; ::setrlimit (RLIMIT_FSIZE, &rl);   // the main file cannot grow
        std::string ro;
        {   // the store layer alone (what ReviewR21 checks): opens read only
            fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
            store::UserData ud; const auto r = ud.open (reg, "data");
            ro = r.ok ? "UserData::open ok, writesDisabled='" + ud.db().writesDisabled() + "'" : "UserData::open refused: " + r.message;
            if (r.ok)
            {   // the statement AppModel::openImpl runs, as one string - and the same statements one by one
                const auto a = ud.db().exec ("BEGIN IMMEDIATE"); const auto b = ud.db().exec ("COMMIT");
                ro += " | exec one by one: " + std::string (a.ok && b.ok ? "ok" : "refused: " + b.message.substr (0, 40));
                const auto multi = ud.db().exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;");
                ro += " | exec as one string: " + std::string (multi.ok ? "ok" : "refused: " + multi.message.substr (0, 40)) + ", transaction left open: " + (ud.db().inTransaction() ? "yes" : "no");
            }
        }
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        const auto owner = opened ? m.userData().db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'owner-tag'").value_or (-1) : -1;
        std::ofstream (out) << ro << "\n" << (opened ? "opened" : "refused: " + err) << "\n" << m.startNote() << "\n" << owner << "\n";
        ::_exit (0);
    }
    int st = 0; ::waitpid (p2, &st, 0);
    std::ifstream in (out); std::string ro, open, note, owner; std::getline (in, ro); std::getline (in, open); std::getline (in, note); std::getline (in, owner);
    sldt::note ("store_layer", ro); sldt::note ("app_open", open); sldt::note ("start_note", note.substr (0, 140)); sldt::note ("owner_tag_readable", owner);
    CHECK (ro.find ("writesDisabled='the user data could not be prepared") != std::string::npos);   // precondition: read-only case
    CHECK (open == "opened");                                             // REQUIRED
    CHECK (note.find ("READ ONLY") != std::string::npos);
    CHECK (owner == "1");
    fsys::remove_all (base, ec);
}

// R22-04: the read-only session refuses every statement other than transaction control while a WRITE transaction is
// open - and Db::Tx (BEGIN IMMEDIATE) opens one. UserData::exportJson reads its consistent snapshot inside a Db::Tx, so
// "Back up user data" fails in the read-only session ("user data not written ... restart the app"), although a backup
// is the one thing the owner should do with a library that cannot be written (R21-05's own premise: "the library could
// at least be browsed and backed up"). The same happens after ANY mid-session write failure (`disabled` is sticky).
// Required: a read-only session can still back up the user data (the backup file is small and the disk can hold it).
TEST (ReviewR22, ReadOnlySessionCanStillBackUpTheUserData)
{
    const auto base = fsys::path (sldt::tempDir ("r22-04"));
    grownLibrary (base, false);
    std::error_code ec;
    const auto mainSize = fsys::file_size (base / "Data" / "userdata.sqlite", ec);
    const auto out = base / "child.txt";
    const pid_t p2 = ::fork();
    if (p2 == 0)
    {
        ::signal (SIGXFSZ, SIG_IGN);
        struct rlimit rl { (rlim_t) mainSize, (rlim_t) mainSize }; ::setrlimit (RLIMIT_FSIZE, &rl);
        fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
        store::UserData ud; const auto r = ud.open (reg, "data");
        const auto owner = r.ok ? ud.db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'owner-tag'").value_or (-1) : -1;
        std::string rel; fs::SafeWriter w (reg);
        const auto b = r.ok ? ud.writeBackup (w, "data", "r22", rel) : r;
        std::ofstream (out) << (r.ok ? "opened, writesDisabled='" + ud.db().writesDisabled() + "'" : "refused: " + r.message) << "\n" << owner << "\n"
                            << (b.ok ? "backup " + rel : "backup failed: " + b.message) << "\n";
        ::_exit (0);
    }
    int st = 0; ::waitpid (p2, &st, 0);
    std::ifstream in (out); std::string open, owner, backup; std::getline (in, open); std::getline (in, owner); std::getline (in, backup);
    sldt::note ("open", open); sldt::note ("owner_tag_readable", owner); sldt::note ("backup", backup);
    CHECK (open.find ("writesDisabled='the user data could not be prepared") != std::string::npos);   // precondition: read only
    CHECK (owner == "1");                                                 // browsing works
    CHECK (backup.rfind ("backup backups/", 0) == 0);                     // REQUIRED
    fsys::remove_all (base, ec);
}

// R22-05: once writes are disabled, Db::afterCall still retries wal_checkpoint(TRUNCATE) after EVERY call while
// needTruncate is set - and the read-only session sets it as soon as anything checkpoints (AppModel::openImpl calls
// Db::checkpoint() right after the open; resync() then sees a WAL longer than the tracked end 0). From then on every
// READ of the user data re-runs a full checkpoint attempt: it syncs the WAL and rewrites every committed page that fits
// into the main file, then fails again (and overwrites the read-only reason with "wal_truncate_failed").
// Required: a read in a read-only session writes nothing and costs about what a read costs.
TEST (ReviewR22, ReadOnlySessionDoesNotRerunACheckpointOnEveryRead)
{
    const auto base = fsys::path (sldt::tempDir ("r22-05"));
    grownLibrary (base, true);
    std::error_code ec;
    const auto mainSize = fsys::file_size (base / "Data" / "userdata.sqlite", ec);
    sldt::note ("main_and_wal_bytes", std::to_string (mainSize) + " / " + std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec)));
    const auto out = base / "child.txt";
    const pid_t p2 = ::fork();
    if (p2 == 0)
    {
        ::signal (SIGXFSZ, SIG_IGN);
        struct rlimit rl { (rlim_t) mainSize, (rlim_t) mainSize }; ::setrlimit (RLIMIT_FSIZE, &rl);
        fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
        store::UserData ud; const auto r = ud.open (reg, "data");
        const auto reasonAtOpen = ud.db().writesDisabled();
        const auto main = base / "Data" / "userdata.sqlite";
        // reads BEFORE anything checkpoints (control), then the checkpoint AppModel::openImpl makes, then the same reads
        auto reads = [&] (std::int64_t& rows) { const auto t0 = std::chrono::steady_clock::now(); for (int i = 0; i < 100; ++i) rows = ud.db().scalarInt ("SELECT count(*) FROM history").value_or (-1); return std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count(); };
        std::int64_t rows0 = -1, rows1 = -1;
        const auto c0 = mtimeNs (main); const double ms0 = reads (rows0); const auto c1 = mtimeNs (main);
        (void) ud.db().checkpoint();
        const auto m0 = mtimeNs (main); const double ms1 = reads (rows1); const auto m1 = mtimeNs (main);
        std::ofstream (out) << (r.ok ? "opened" : "refused: " + r.message) << "\n" << ms0 << " " << (c1 != c0 ? "written" : "unchanged") << " " << rows0 << "\n"
                            << ms1 << " " << (m1 != m0 ? "written" : "unchanged") << " " << rows1 << "\n" << reasonAtOpen << " -> " << ud.db().writesDisabled() << "\n";
        ::_exit (0);
    }
    int st = 0; ::waitpid (p2, &st, 0);
    std::ifstream in (out); std::string open, before, after, reason; std::getline (in, open); std::getline (in, before); std::getline (in, after); std::getline (in, reason);
    sldt::note ("open", open);
    sldt::note ("100_reads_before_any_checkpoint (ms main rows)", before);
    sldt::note ("100_reads_after_the_open_checkpoint (ms main rows)", after);
    sldt::note ("disabled_reason", reason);
    std::istringstream bi (before), ai (after); double msB = 0, msA = 0; std::string mB, mA, rB, rA; bi >> msB >> mB >> rB; ai >> msA >> mA >> rA;
    CHECK (open == "opened");
    CHECK (reason.rfind ("the user data could not be prepared", 0) == 0); // precondition: read only
    CHECK (mB == "unchanged" && rB == "630");                             // control
    CHECK (rA == "630");
    CHECK (mA == "unchanged");                                            // REQUIRED: reads write nothing
    CHECK (msA < std::max (50.0, msB * 10));                              // REQUIRED: a read costs about what a read costs
    fsys::remove_all (base, ec);
}
#endif

// R22-06 (static - the JUCE window cannot be driven here): R21-05 says "the start note says so", but Main.cpp never
// reads AppModel::startNote(): a library opened READ ONLY (and R20-01's "index events not applied yet") is shown like a
// normal session; the owner learns it only from individual refusals. Required: the GUI shows the start note.
TEST (ReviewR22, GuiShowsTheStartNoteOfTheSession)
{
    const auto src = slurp (kMainCpp);
    CHECK (! src.empty());
    sldt::note ("main_cpp_reads_startNote", src.find ("startNote") != std::string::npos ? "yes" : "no");
    CHECK (src.find ("startNote") != std::string::npos);
}

// ---------------------------------------------------------------------------------------------------------------------
// R22-07: R21-03 made AppModel::applyStatusText() read the durable cursor (scan::applyProgress -> a query on the SHARED
// user-data connection) while the apply runs. Main.cpp's timer calls it 10 times a second on the message thread, and
// every call now waits for the runner's batch transaction (Db ownership lock: ~targetMs of work + the commit's fsyncs;
// a whole closed component however large). Before R21-03 the status was read from atomics only and never waited.
// Required (R20-05 / design 4.3, "UI responsive"): polling the status while the apply runs never waits for a batch.
TEST (ReviewR22, StatusPollDuringTheBackgroundApplyDoesNotWaitForABatch)
{
    const auto base = fsys::path (sldt::tempDir ("r22-07"));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    const int N = 20000, K = 5;
    {   // one scan's pending moves, each source with a favourite and K tags (the R20 shape, smaller)
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        store::UserData ud; CHECK (ud.open (reg, "data").ok);
        CHECK (idx.db().exec ("BEGIN").ok);
        for (int i = 0; i < N; ++i)
            idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, new_content_hash, generation, at, scan_root)"
                          " VALUES ('moved', 'src', ?, 'src', ?, ?, ?, 1, 1, 'src')", { "Pack2/f" + std::to_string (i) + ".wav", "Pack/f" + std::to_string (i) + ".wav", "H" + std::to_string (i), "H" + std::to_string (i) });
        CHECK (idx.db().exec ("COMMIT").ok);
        CHECK (ud.db().exec ("BEGIN").ok);
        for (int t = 1; t <= K; ++t) ud.db().run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "t" + std::to_string (t) });
        for (int i = 0; i < N; ++i)
        {
            const std::string loc = "src:Pack/f" + std::to_string (i) + ".wav";
            ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
            for (int t = 1; t <= K; ++t) ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
        }
        CHECK (ud.db().exec ("COMMIT").ok);
    }
    std::vector<double> textMs, atomicMs;
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 60000; ++i)
        {   // the message thread's timer, faster than 10 Hz to sample more batches
            auto t0 = std::chrono::steady_clock::now();
            const auto st = m.applyStatus();
            atomicMs.push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count());
            if (st.runs >= 1 && ! st.running) break;
            t0 = std::chrono::steady_clock::now();
            (void) m.applyStatusText();
            if (st.running) textMs.push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count());
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        CHECK (m.applyStatus().error.empty());
    }
    auto pct = [] (std::vector<double> v, double p) { if (v.empty()) return 0.0; std::sort (v.begin(), v.end()); return v[(size_t) std::min<double> ((double) v.size() - 1, p * (double) v.size())]; };
    sldt::note ("applyStatusText_ms", std::to_string (textMs.size()) + " polls while running: p50 " + std::to_string (pct (textMs, 0.5)) + ", p95 " + std::to_string (pct (textMs, 0.95)) + ", max " + std::to_string (pct (textMs, 1.0)));
    sldt::note ("applyStatus_ms (atomics)", "p95 " + std::to_string (pct (atomicMs, 0.95)) + ", max " + std::to_string (pct (atomicMs, 1.0)));
    CHECK (textMs.size() > 20);
    CHECK (pct (textMs, 0.95) < 10.0);                                     // REQUIRED: a status poll does not wait for a batch
    std::error_code ec; fsys::remove_all (base, ec);
}
