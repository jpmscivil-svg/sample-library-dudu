// N22 (GPT N21 SLD-G1b-001): a healthy user-data store above the bootstrap's in-memory budget must open whatever its WAL
// holds - a committed edit, a changed high-numbered page, growth across the budget, an interrupted save named by its
// commit-intent record - while every refusal of a damaged or impossible WAL stays (N13 020, N15 022). Synthetic data only.
// Fast cases use a reduced in-memory budget (4 MiB) over ~6 MiB stores; one real-size case (Release, 260 MiB).
#include "T.h"
#include "FaultVfs.h"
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
#include <thread>
#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
constexpr std::uint64_t kSmallBudget = 4ull << 20;
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string q (const fsys::path& p) { return "\"" + s8 (p) + "\""; }

int runChild (const std::string& args, const fsys::path& log)
{
    std::string cmd = "\"" + sldt::selfExe + "\" --child " + args + " 2> " + q (log);
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    const int rc = std::system (cmd.c_str());
#ifdef _WIN32
    return rc;
#else
    return WIFEXITED (rc) ? WEXITSTATUS (rc) : 128 + (WIFSIGNALED (rc) ? WTERMSIG (rc) : 0);
#endif
}

// a data folder made by the app, then its user data grown with a padding table to `bytes` (checkpointed, closed)
fsys::path makeStore (const std::string& tag, std::uint64_t bytes)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::UserData ud; CHECK (ud.open (reg, "data").ok);
    auto& u = ud.db();
    CHECK (u.exec ("CREATE TABLE IF NOT EXISTS n22_pad (id INTEGER PRIMARY KEY, payload BLOB)").ok);
    std::error_code ec;
    for (int i = 0; fsys::file_size (base / "Data" / "userdata.sqlite", ec) < bytes && i < 100000; ++i)
    {
        CHECK (u.exec ("BEGIN").ok);
        for (int k = 0; k < 4; ++k) u.run ("INSERT INTO n22_pad (payload) VALUES (zeroblob (?))", { (std::int64_t) (64 * 1024) });
        CHECK (u.exec ("COMMIT").ok);
        u.checkpoint();
    }
    u.checkpoint();
    return base;
}

std::string snap (const fsys::path& data, std::uint64_t budget, std::string* info = nullptr, std::int64_t* rows = nullptr, std::string* marker = nullptr)
{
    fs::RootRegistry reg; reg.add ("data", s8 (data), fs::RootKind::Data);
    store::Db db; std::string wi;
    const auto r = db.openSnapshot (reg, "data", "userdata.sqlite", &wi, budget);
    if (info) *info = wi;
    if (! r.ok) return r.message;
    if (rows) *rows = db.scalarInt ("SELECT count(*) FROM n22_pad").value_or (-1);
    if (marker) { std::vector<store::Row> x; db.query ("SELECT name FROM tags WHERE name LIKE 'n22-%' ORDER BY name", {}, x); for (auto& row : x) *marker += std::get<std::string> (row[0]) + ";"; }
    return {};
}

// the same logical content read by plain SQLite from a COPY (its own recovery), for comparison
std::string sqliteView (const fsys::path& data)
{
    const auto copy = data.parent_path() / (data.filename().string() + "-sqlite-view");
    std::error_code ec; fsys::remove_all (copy, ec); fsys::create_directories (copy, ec);
    for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal" }) if (fsys::exists (data / f)) fsys::copy_file (data / f, copy / f, ec);
    sqlite3* db = nullptr; std::string out;
    if (sqlite3_open_v2 (s8 (copy / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2 (db, "SELECT 'pad', count(*), sum(length(payload)), max(id) FROM n22_pad UNION ALL SELECT 'tag', count(*), group_concat(name), 0 FROM (SELECT name FROM tags WHERE name LIKE 'n22-%' ORDER BY name)", -1, &st, nullptr) == SQLITE_OK)
            while (sqlite3_step (st) == SQLITE_ROW)
                for (int c = 0; c < 4; ++c) { const auto* t = sqlite3_column_text (st, c); out += t ? (const char*) t : "null"; out += "|"; }
        sqlite3_finalize (st);
    }
    sqlite3_close (db);
    fsys::remove_all (copy, ec);
    return out;
}
std::string snapView (const fsys::path& data, std::uint64_t budget, std::string* err)
{
    fs::RootRegistry reg; reg.add ("data", s8 (data), fs::RootKind::Data);
    store::Db db;
    if (auto r = db.openSnapshot (reg, "data", "userdata.sqlite", nullptr, budget); ! r.ok) { *err = r.message; return {}; }
    std::vector<store::Row> x; std::string out;
    db.query ("SELECT 'pad', count(*), sum(length(payload)), max(id) FROM n22_pad UNION ALL SELECT 'tag', count(*), group_concat(name), 0 FROM (SELECT name FROM tags WHERE name LIKE 'n22-%' ORDER BY name)", {}, x);
    for (auto& row : x) for (auto& v : row) { out += std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::holds_alternative<std::int64_t> (v) ? std::to_string (std::get<std::int64_t> (v)) : "null"; out += "|"; }
    return out;
}

std::uint64_t walSize (const fsys::path& data) { std::error_code ec; const auto s = fsys::file_size (data / "userdata.sqlite-wal", ec); return ec ? 0 : s; }

// ---- the child: the app's own store, one write, then gone without a checkpoint or a clean close -----------------------
// n22-edit <data> <mode> <exitAtWal> <torn>
//   mode tag   : one owner edit (a new tag)
//   mode high  : rewrites the LAST padding row (pages numbered above the old cap)
//   mode grow  : inserts 1 MiB more padding in one commit
int (*prevN22Child) (int, char**) = nullptr;
int n22Child (int argc, char** argv)
{
    if (argc >= 7 && std::string (argv[2]) == "n22-edit")
    {
        const std::string mode = argv[4];
        const long long exitAt = std::atoll (argv[5]), torn = std::atoll (argv[6]);
        auto& c = sldt::faultvfs::config();
        if (! sldt::faultvfs::install()) return 70;
        c.exitCode = 9;
        fs::RootRegistry reg; if (! reg.add ("data", argv[3], fs::RootKind::Data).ok) return 71;
        store::UserData ud; if (! ud.open (reg, "data").ok) return 72;
        auto& u = ud.db();
        if (exitAt > 0) { c.exitAtWalWrite.store (c.walWrites.load() + exitAt); c.exitAfterBytes.store (torn); }
        bool ok = true;
        if (mode == "tag") ok = u.run ("INSERT INTO tags (name) VALUES ('n22-acknowledged-edit')", {}).ok;
        else if (mode == "high") ok = u.run ("UPDATE n22_pad SET payload = randomblob (length (payload)) WHERE id = (SELECT max (id) FROM n22_pad)", {}).ok
                                   && u.run ("INSERT INTO tags (name) VALUES ('n22-high-page-changed')", {}).ok;
        else if (mode == "grow")
        {
            ok = u.exec ("BEGIN").ok;
            for (int k = 0; ok && k < 16; ++k) ok = u.run ("INSERT INTO n22_pad (payload) VALUES (zeroblob (?))", { (std::int64_t) (64 * 1024) }).ok;
            ok = ok && u.run ("INSERT INTO tags (name) VALUES ('n22-grown')", {}).ok && u.exec ("COMMIT").ok;
        }
        std::fflush (stderr);
        _exit (ok ? 0 : 5);                                            // acknowledged, then gone: no checkpoint, no close
    }
    return prevN22Child ? prevN22Child (argc, argv) : 64;
}
struct InstallN22Child { InstallN22Child() { prevN22Child = sldt::childEntry; sldt::childEntry = &n22Child; } } installN22Child;
std::string editArgs (const fsys::path& data, const char* mode, long long exitAt = 0, long long torn = -1)
{ return std::string ("n22-edit ") + q (data) + " " + mode + " " + std::to_string (exitAt) + " " + std::to_string (torn); }

// SQLite's WAL checksum (for crafting a hostile but checksum-valid frame)
void walSum (bool big, const std::uint8_t* d, size_t n, std::uint32_t& s0, std::uint32_t& s1)
{
    for (size_t i = 0; i + 8 <= n; i += 8)
    {
        std::uint32_t a, b;
        if (big) { a = (std::uint32_t) d[i] << 24 | (std::uint32_t) d[i + 1] << 16 | (std::uint32_t) d[i + 2] << 8 | d[i + 3]; b = (std::uint32_t) d[i + 4] << 24 | (std::uint32_t) d[i + 5] << 16 | (std::uint32_t) d[i + 6] << 8 | d[i + 7]; }
        else { std::memcpy (&a, d + i, 4); std::memcpy (&b, d + i + 4, 4); }
        s0 += a + s1; s1 += b + s0;
    }
}
std::uint32_t be (const std::uint8_t* p) { return (std::uint32_t) p[0] << 24 | (std::uint32_t) p[1] << 16 | (std::uint32_t) p[2] << 8 | p[3]; }
void putBe (std::uint8_t* p, std::uint32_t v) { p[0] = (std::uint8_t) (v >> 24); p[1] = (std::uint8_t) (v >> 16); p[2] = (std::uint8_t) (v >> 8); p[3] = (std::uint8_t) v; }
// rewrites the LAST frame of the WAL (pgno and/or commit size) and recomputes its checksum from the previous frame's
bool craftLastFrame (const fsys::path& wal, std::uint32_t pgno, std::uint32_t commitPages, std::uint32_t pageSize)
{
    std::fstream f (wal, std::ios::binary | std::ios::in | std::ios::out);
    std::vector<std::uint8_t> all ((std::istreambuf_iterator<char> (f)), {});
    const size_t frame = 24 + pageSize;
    if (all.size() < 32 + frame || (all.size() - 32) % frame != 0) return false;
    const size_t last = all.size() - frame;
    const bool big = (be (all.data()) & 1) != 0;
    std::uint32_t s0 = 0, s1 = 0;
    const std::uint8_t* prev = last == 32 ? all.data() + 24 : all.data() + last - frame + 16;
    s0 = be (prev); s1 = be (prev + 4);
    std::uint8_t* h = all.data() + last;
    if (pgno) putBe (h, pgno);
    if (commitPages) putBe (h + 4, commitPages);
    walSum (big, h, 8, s0, s1); walSum (big, h + 24, pageSize, s0, s1);
    putBe (h + 16, s0); putBe (h + 20, s1);
    f.clear(); f.seekp (0); f.write ((const char*) all.data(), (std::streamsize) all.size());
    return (bool) f;
}
} // namespace

// (a) + (b) + (h): a checkpointed store above the budget, then ONE ordinary acknowledged edit left in a small WAL
TEST (N22, AStoreAboveTheBudgetWithOneCommittedEditInItsWalOpens)
{
    const auto base = makeStore ("n22-b", 6ull << 20);
    const auto data = base / "Data";
    std::string info; std::int64_t rows = -1;
    const auto control = snap (data, kSmallBudget, &info, &rows);
    sldt::note ("control", control.empty() ? "opened: " + info + ", rows " + std::to_string (rows) : control);
    CHECK (control.empty());                                                   // (a)
    CHECK (runChild (editArgs (data, "tag"), base / "child.txt") == 0);
    sldt::note ("wal_bytes_after_the_edit", std::to_string (walSize (data)));
    CHECK (walSize (data) > 0 && walSize (data) < kSmallBudget);
    std::string marker;
    const auto r = snap (data, kSmallBudget, &info, &rows, &marker);
    sldt::note ("after_one_edit", r.empty() ? "opened: " + info + ", tags " + marker : "REFUSED: " + r);
    CHECK (r.empty());                                                         // (b)
    CHECK (marker == "n22-acknowledged-edit;");
    std::string e; const auto mine = snapView (data, kSmallBudget, &e), theirs = sqliteView (data);   // (h)
    sldt::note ("views", mine + " vs " + theirs);
    CHECK (e.empty() && ! mine.empty() && mine == theirs);
    std::error_code ec; fsys::remove_all (base, ec);
}

// (c): a changed page numbered above the old cap (budget / page size)
TEST (N22, AChangedHighNumberedPageAboveTheOldCapOpens)
{
    const auto base = makeStore ("n22-c", 6ull << 20);
    const auto data = base / "Data";
    CHECK (runChild (editArgs (data, "high"), base / "child.txt") == 0);
    std::string info, marker; std::int64_t rows = -1;
    const auto r = snap (data, kSmallBudget, &info, &rows, &marker);
    sldt::note ("result", r.empty() ? "opened: " + info : "REFUSED: " + r);
    CHECK (r.empty());
    CHECK (marker == "n22-high-page-changed;");
    std::string e; const auto mine = snapView (data, kSmallBudget, &e), theirs = sqliteView (data);
    CHECK (e.empty() && mine == theirs);
    std::error_code ec; fsys::remove_all (base, ec);
}

// (d): one valid commit grows the store across the budget
TEST (N22, AValidCommitThatGrowsTheStoreAcrossTheBudgetOpens)
{
    const auto base = makeStore ("n22-d", (kSmallBudget * 7) / 8);
    const auto data = base / "Data";
    std::error_code ec;
    CHECK (fsys::file_size (data / "userdata.sqlite", ec) < kSmallBudget);
    CHECK (runChild (editArgs (data, "grow"), base / "child.txt") == 0);
    std::string info, marker; std::int64_t rows = -1;
    const auto r = snap (data, kSmallBudget, &info, &rows, &marker);
    sldt::note ("result", r.empty() ? "opened: " + info + ", rows " + std::to_string (rows) : "REFUSED: " + r);
    CHECK (r.empty());
    CHECK (marker == "n22-grown;");
    std::string e; const auto mine = snapView (data, kSmallBudget, &e), theirs = sqliteView (data);
    CHECK (e.empty() && mine == theirs);
    fsys::remove_all (base, ec);
}

// (e) + (f): a save interrupted at every WAL write (whole and torn) on a large store: accepted with its commit-intent
// record and equal to the state before that save; the same files WITHOUT the record are refused
TEST (N22, AnInterruptedSaveOnALargeStoreIsAcceptedOnlyWithItsRecord)
{
    const auto base = makeStore ("n22-e", 6ull << 20);
    std::error_code ec;
    fsys::copy (base / "Data", base / "Pristine", fsys::copy_options::recursive, ec);
    int kills = 0, accepted = 0, unchanged = 0, tails = 0, refusedWithout = 0; long long writes = 0; std::string first;
    std::int64_t rows0 = -1; CHECK (snap (base / "Pristine", kSmallBudget, nullptr, &rows0).empty());
    for (long long k = 1; k < 2000; ++k)
    {
        bool done = false;
        for (long long tb : { -1LL, 13LL })
        {
            fsys::remove_all (base / "Run", ec); fsys::copy (base / "Pristine", base / "Run", fsys::copy_options::recursive, ec);
            const int rc = runChild (editArgs (base / "Run", "grow", k, tb), base / "child.txt");
            if (rc == 0) { done = true; writes = k - 1; break; }
            if (rc != 9) { if (first.empty()) first = "child rc " + std::to_string (rc); done = true; break; }
            ++kills;
            std::string info, marker; std::int64_t rows = -1;
            const auto r = snap (base / "Run", kSmallBudget, &info, &rows, &marker);
            if (r.empty()) { ++accepted; if (rows == rows0 && marker.empty()) ++unchanged; else if (first.empty()) first = "not atomic at k=" + std::to_string (k); }
            else if (first.empty()) first = "refused at k=" + std::to_string (k) + ": " + r;
            if (info.find ("interrupted") != std::string::npos)
            {
                ++tails;
                fsys::remove_all (base / "NoRec", ec); fsys::copy (base / "Run", base / "NoRec", fsys::copy_options::recursive, ec);
                { std::ofstream (base / "NoRec" / "userdata.sqlite-intent", std::ios::binary | std::ios::trunc) << std::string (64, '\0'); }
                if (snap (base / "NoRec", kSmallBudget).find ("wal_unverifiable") != std::string::npos) ++refusedWithout;
            }
        }
        if (done) break;
    }
    {   // and the app itself starts on such a state (the last kill's copy) and keeps working
        app::AppModel m; m.snapshotBudget = kSmallBudget; std::string e;
        CHECK (m.open (s8 (base / "Run"), SLD_TEST_WORKER_EXE, e));
        sldt::note ("app_open", e.empty() ? "ok" : e);
    }
    sldt::note ("kills", std::to_string (kills) + " (" + std::to_string (writes) + " WAL writes), accepted " + std::to_string (accepted) + ", unchanged "
                + std::to_string (unchanged) + ", tails " + std::to_string (tails) + ", refused without the record " + std::to_string (refusedWithout)
                + (first.empty() ? std::string() : ", first problem: " + first));
    CHECK (writes > 10);
    CHECK (kills > 0 && accepted == kills && unchanged == kills);
    CHECK (tails > 0 && refusedWithout == tails);
    fsys::remove_all (base, ec);
}

// (f) + (g): a damaged acknowledged commit, and hostile but checksum-valid declarations, are refused - promptly and
// within the budget
TEST (N22, DamagedOrImpossibleWalsOfALargeStoreAreRefused)
{
    const auto base = makeStore ("n22-g", 6ull << 20);
    std::error_code ec;
    CHECK (runChild (editArgs (base / "Data", "tag"), base / "child.txt") == 0);
    fsys::copy (base / "Data", base / "Good", fsys::copy_options::recursive, ec);
    std::uint32_t pageSize = 0;
    { std::ifstream f (base / "Good" / "userdata.sqlite-wal", std::ios::binary); std::uint8_t h[32]; f.read ((char*) h, 32); pageSize = be (h + 8); }
    CHECK (pageSize >= 512);
    struct Case { const char* name; std::function<bool (const fsys::path&)> make; };
    const std::vector<Case> cases {
        { "damaged_acknowledged_commit", [&] (const fsys::path& d) { std::fstream f (d / "userdata.sqlite-wal", std::ios::binary | std::ios::in | std::ios::out); f.seekg (0, std::ios::end); const auto n = (std::streamoff) f.tellg(); f.seekp (n - 100); char c = 0x5a; f.write (&c, 1); return (bool) f; } },
        { "commit_declares_4294967040_pages", [&] (const fsys::path& d) { return craftLastFrame (d / "userdata.sqlite-wal", 0, 0xFFFFFF00u, pageSize); } },
        { "commit_declares_twice_the_file", [&] (const fsys::path& d) { return craftLastFrame (d / "userdata.sqlite-wal", 0, (std::uint32_t) (2 * (fsys::file_size (d / "userdata.sqlite") / pageSize) + 64), pageSize); } },
        { "frame_for_page_4000000000", [&] (const fsys::path& d) { return craftLastFrame (d / "userdata.sqlite-wal", 4000000000u, 4000000000u, pageSize); } },
    };
    int refused = 0;
    for (auto& c : cases)
    {
        fsys::remove_all (base / "Bad", ec); fsys::copy (base / "Good", base / "Bad", fsys::copy_options::recursive, ec);
        CHECK (c.make (base / "Bad"));
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = snap (base / "Bad", kSmallBudget);
        const auto ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        sldt::note (c.name, (r.empty() ? std::string ("ACCEPTED") : r) + " in " + std::to_string ((int) ms) + " ms");
        if (! r.empty() && ms < 5000) ++refused;
    }
    CHECK (refused == (int) cases.size());
    CHECK (snap (base / "Good", kSmallBudget).empty());                         // the unmodified copy still opens
    fsys::remove_all (base, ec);
}

// (i): the app's start-up and diagnose on a large store with a committed edit in its WAL; no restore advice
TEST (N22, TheAppStartsAndDiagnoseIsHealthyOnALargeStoreWithACommittedWal)
{
    const auto base = makeStore ("n22-i", 6ull << 20);
    CHECK (runChild (editArgs (base / "Data", "tag"), base / "child.txt") == 0);
    CHECK (walSize (base / "Data") > 0);
    store::Db::testDiagnoseBudget = kSmallBudget;
    const auto d = app::diagnose (s8 (base / "Data"));
    store::Db::testDiagnoseBudget = 0;
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    sldt::note ("diagnose", std::string (d.healthy ? "healthy" : "NOT healthy") + ": " + adv);
    CHECK (d.healthy);
    CHECK (adv.find ("--recover") == std::string::npos);
    app::AppModel m; m.snapshotBudget = kSmallBudget; std::string e;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e);
    sldt::note ("app_open", opened ? std::string ("ok") : e);
    CHECK (opened);
    std::error_code ec; fsys::remove_all (base, ec);
}

// the real size (Release; Linux measures the start-up peak): 260 MiB of user data, one acknowledged edit in its WAL,
// gone before any checkpoint - the app starts with the default 256 MiB budget
TEST (N22, RealSize260MiBStoreWithACommittedEditStarts)
{
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    sldt::skip ("real-size case: Release only (sanitizers too slow at 260 MiB)");
#else
    const auto base = makeStore ("n22-real", 260ull << 20);
    std::error_code ec;
    sldt::note ("userdata_mib", std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20));
    CHECK (runChild (editArgs (base / "Data", "tag"), base / "child.txt") == 0);
    sldt::note ("wal_bytes", std::to_string (walSize (base / "Data")));
    std::string info, marker; std::int64_t rows = -1;
    const auto r = snap (base / "Data", store::Db::kBootstrapBudget, &info, &rows, &marker);
    sldt::note ("snapshot", r.empty() ? "opened: " + info + ", tags " + marker : "REFUSED: " + r);
    CHECK (r.empty() && marker == "n22-acknowledged-edit;");
#if defined(__linux__)
    // the app's start-up in a forked child (its peak memory is the child's VmHWM)
    const auto out = base / "startup.txt";
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        app::AppModel m; std::string e;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
        long long hwm = -1; if (std::FILE* f = std::fopen ("/proc/self/status", "r")) { char l[256]; while (std::fgets (l, sizeof l, f)) if (! std::strncmp (l, "VmHWM:", 6)) hwm = std::atoll (l + 6); std::fclose (f); }
        std::ofstream (out) << "ok=" << ok << " ms=" << ms << " hwm_mb=" << hwm / 1024 << " error=" << (e.empty() ? "none" : e) << "\n";
        ::_exit (0);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    std::string l; { std::ifstream in (out); std::getline (in, l); }
    sldt::note ("app_startup", l);
    CHECK (l.find ("ok=1") != std::string::npos);
    long long hwm = 0; if (auto p = l.find ("hwm_mb="); p != std::string::npos) hwm = std::atoll (l.c_str() + p + 7);
    CHECK (hwm > 0 && hwm <= 800);
#else
    {   // closed before diagnose (an open AppModel holds the library: diagnose then says "open in a running app")
        app::AppModel m; std::string e;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e));
        sldt::note ("app_open", e.empty() ? "ok" : e);
    }
#endif
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    sldt::note ("diagnose", std::string (d.healthy ? "healthy" : "NOT healthy") + ": " + adv);
    CHECK (d.healthy);
    fsys::remove_all (base, ec);
#endif
}
