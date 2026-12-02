// N11 SLD-G1a-017 / 018: protected identities (online, offline, replaced) are one authoritative protection set that
// every write checks at its real destination; the bootstrap sees every COMMITTED root (WAL included) or fails closed.
#include "T.h"
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#endif
#include "AppModel.h"
#include "fs/SafeWriter.h"
#include "store/Db.h"
#include "sqlite3.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <tuple>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }

// full tree state: every entry (not following links) with type, size and modification time
using Tree = std::map<std::string, std::tuple<int, std::uintmax_t, long long>>;
Tree tree (const fsys::path& root)
{
    Tree t; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
    {
        const auto st = it->symlink_status (ec);
        const int type = fsys::is_symlink (st) ? 2 : fsys::is_directory (st) ? 1 : 0;
        const auto size = type == 0 ? it->file_size (ec) : 0;
#ifdef _WIN32
        // N19 §6 B (documented resolution; see N19.B): the object's OWN record (a handle opened for attributes only),
        // not std::filesystem's view, which comes from the parent directory's index and is updated lazily by NTFS
        // (the controlled trace saw it refresh with and without any app operation, never with a USN record or an own-
        // record change). Stricter than before: LastWrite AND ChangeTime AND attributes.
        long long mt = 0;
        if (type != 2)
        {
            HANDLE h = CreateFileW (it->path().wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            FILE_BASIC_INFO b {};
            if (h != INVALID_HANDLE_VALUE && GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b))
                mt = b.LastWriteTime.QuadPart ^ (b.ChangeTime.QuadPart * 31) ^ ((long long) b.FileAttributes << 48);
            else mt = -1;
            if (h != INVALID_HANDLE_VALUE) CloseHandle (h);
        }
#else
        const auto mt = type == 2 ? 0 : (long long) std::chrono::duration_cast<std::chrono::nanoseconds> (it->last_write_time (ec).time_since_epoch()).count();
#endif
        t[s8 (fsys::relative (it->path(), root))] = { type, size, mt };
        if (type == 2) it.disable_recursion_pending();
    }
    return t;
}
std::string describe (const Tree& a, const Tree& b)
{
    std::string d;
    for (auto& [k, v] : b) if (! a.count (k)) d += "+" + k + " "; else if (a.at (k) != v) d += "~" + k + " ";
    for (auto& [k, v] : a) if (! b.count (k)) d += "-" + k + " ";
    return d.empty() ? "unchanged" : d;
}
std::uintmax_t sizeOf (const fsys::path& p) { std::error_code ec; const auto n = fsys::file_size (p, ec); return ec ? 0 : n; }

int runChild (const std::vector<std::string>& args)
{
    std::string cmd = "\"" + sldt::selfExe + "\" --child";
    for (auto& a : args) cmd += " \"" + a + "\"";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";                       // cmd /c strips one outer pair
#endif
    return std::system (cmd.c_str());
}

// child: open the session, add a source and exit abruptly right after the root row is COMMITTED (before any
// checkpoint, close or destructor) - the state a crash or power loss leaves behind
int (*prevChild) (int, char**) = nullptr;   // L0b: child modes are chained (several test files install one)
int child (int argc, char** argv)
{
    if (argc >= 5 && std::string (argv[2]) == "n11-commit-then-exit")
    {
        app::AppModel m; std::string err;
        if (! m.open (argv[3], kExe, err)) { std::fprintf (stderr, "child open: %s\n", err.c_str()); return 2; }
        m.testAfterRootCommit = [] { std::fflush (nullptr); std::_Exit (0); };
        m.addSource (argv[4]);
        return 3;                                   // not reached when the commit succeeded
    }
    if (argc >= 6 && std::string (argv[2]) == "n13-two-commits-then-exit")
    {   // two committed root transactions left in the WAL (the second is added from inside the first one's hook)
        app::AppModel m; std::string err;
        if (! m.open (argv[3], kExe, err)) { std::fprintf (stderr, "child open: %s\n", err.c_str()); return 2; }
        int n = 0; const std::string second = argv[5];
        m.testAfterRootCommit = [&] { if (++n == 1) m.addSource (second); else { std::fflush (nullptr); std::_Exit (0); } };
        m.addSource (argv[4]);
        return 3;
    }
    return prevChild ? prevChild (argc, argv) : 64;
}
struct InstallChild { InstallChild() { prevChild = sldt::childEntry; sldt::childEntry = &child; } } installChild;

std::string kinds (app::AppModel& m)
{
    std::string s; for (auto& r : m.roots()) s += r.kind + ":" + r.state + " "; return s;
}
} // namespace

// ---------------------------------------------------------------------------------------------------- SLD-G1a-017
TEST (N11, R017a_DataRootInsideRelocatedOfflineSourceFailsClosed)
{
    const auto base = fsys::path (sldt::tempDir ("n11-017a"));
    fsys::create_directories (base / "Samples");
    { std::ofstream (base / "Samples" / "kick.wav") << "RIFF"; }
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "Samples")).ok);
    }
    // the source is renamed and the data folder is moved INTO it: the saved source path is now unavailable
    fsys::rename (base / "Samples", base / "MovedSamples");
    fsys::rename (base / "Data", base / "MovedSamples" / "Data");
    const auto before = tree (base / "MovedSamples");
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "MovedSamples" / "Data"), kExe, err);
    sldt::note ("reopen", std::string (opened ? "opened" : "refused") + " " + err);
    CHECK (! opened);
    if (opened)
    {
        const auto w = m.writer().createNew ("data", "probe.bin", { 1, 2, 3 });
        sldt::note ("write", w.status.ok ? "ok" : w.status.error);
        CHECK (! w.status.ok);
    }
    const auto after = tree (base / "MovedSamples");
    sldt::note ("protected_tree", describe (before, after));
    CHECK (before == after);                                    // nothing created, changed or removed, sidecars included
}

TEST (N11, R017b_OfflineSourceReturnedUnderAWritableRootIsNeverEntered)
{
    for (int order = 0; order < 2; ++order)                     // 0: export registered after the source returned; 1: before
    {
        const auto base = fsys::path (sldt::tempDir ("n11-017b"));
        fsys::create_directories (base / "Data"); fsys::create_directories (base / "Samples" / "Kicks"); fsys::create_directories (base / "Exports");
        { std::ofstream (base / "Samples" / "Kicks" / "kick.wav") << "RIFF"; }
        fs::RootRegistry reg;
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
        const auto saved = reg.find ("src")->identity;
        reg.remove ("src");
        if (order == 1) CHECK (reg.add ("exp", s8 (base / "Exports"), fs::RootKind::Export).ok);
        reg.addOffline ("src", s8 (base / "Samples"), fs::RootKind::Source, saved);
        fsys::rename (base / "Samples", base / "Exports" / "returned");          // the drive comes back under the export
        if (order == 0) { const auto s = reg.add ("exp", s8 (base / "Exports"), fs::RootKind::Export); sldt::note ("export_registration", s.ok ? "ok" : s.error); if (! s.ok) continue; }
        fs::SafeWriter w (reg);
        const auto before = tree (base / "Exports" / "returned");
        const std::string tag = order == 0 ? "after_" : "before_";
        auto r1 = w.createNew ("exp", "returned/probe.bin", { 1, 2, 3 });
        auto r2 = w.createNew ("exp", "returned/new/deeper/probe.bin", { 1, 2, 3 });   // intermediate directories inside
        auto r3 = w.makePrivateDir ("exp", "returned/.sld-staging-x");
        auto lk = w.lockDirectory ("exp", "returned/Kicks");
        sldt::note (tag + "createNew", r1.status.ok ? "ok" : r1.status.error + " " + r1.status.detail);
        sldt::note (tag + "createNew_deep", r2.status.ok ? "ok" : r2.status.error);
        sldt::note (tag + "makePrivateDir", r3.status.ok ? "ok" : r3.status.error);
        sldt::note (tag + "lockDirectory", lk->status.ok ? "ok" : lk->status.error);
        CHECK (! r1.status.ok); CHECK (! r2.status.ok); CHECK (! r3.status.ok); CHECK (! lk->status.ok);
        // a publish whose destination is inside the protected identity
        auto st = w.makePrivateDir ("exp", ".stage");
        CHECK (st.status.ok);
        if (st.status.ok)
        {
            const auto p = w.publishOwned ("exp", ".stage", "returned/published", st.identity);
            sldt::note (tag + "publishOwned", p.ok ? "ok" : p.error);
            CHECK (! p.ok);
            w.removeOwnedTree ("exp", ".stage", st.identity, st.token);
        }
        // writes elsewhere in the export root still work
        CHECK (w.createNew ("exp", "elsewhere/ok.bin", { 1 }).status.ok);
        lk.reset();
        sldt::note (tag + "protected_tree", describe (before, tree (base / "Exports" / "returned")));
        CHECK (before == tree (base / "Exports" / "returned"));
    }
}

TEST (N11, R017_OnlineAndReplacedIdentitiesAreProtectedInsideWritableTrees)
{
    const auto base = fsys::path (sldt::tempDir ("n11-017c"));
    fsys::create_directories (base / "Samples"); fsys::create_directories (base / "Exports");
    // (1) the previous identity of a REPLACED source (protected twice by the bootstrap) moves under an export root
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "Samples")).ok); CHECK (m.addExport (s8 (base / "Exports")).ok);
    }
    fsys::rename (base / "Samples", base / "Old"); fsys::create_directories (base / "Samples");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    sldt::note ("roots", kinds (m));
    fsys::rename (base / "Old", base / "Exports" / "old-returned");
    const auto before = tree (base / "Exports" / "old-returned");
    std::string expId; for (auto& r : m.registry().roots()) if (r.kind == fs::RootKind::Export) expId = r.id;
    const auto r = m.writer().createNew (expId, "old-returned/probe.bin", { 1, 2, 3 });
    sldt::note ("replaced_identity_write", r.status.ok ? "ok" : r.status.error);
    CHECK (! r.status.ok);
    CHECK (before == tree (base / "Exports" / "old-returned"));
    // (2) an ONLINE source moved under the export root during the session; an alias (link) to it inside the export
    fsys::rename (base / "Samples", base / "Exports" / "moved-live");
    std::error_code ec; fsys::create_directory_symlink (base / "Exports" / "moved-live", base / "Exports" / "alias", ec);
    const auto r2 = m.writer().createNew (expId, "moved-live/probe.bin", { 1 });
    sldt::note ("online_moved_write", r2.status.ok ? "ok" : r2.status.error);
    CHECK (! r2.status.ok);
    if (! ec) { const auto r3 = m.writer().createNew (expId, "alias/probe.bin", { 1 }); sldt::note ("alias_write", r3.status.ok ? "ok" : r3.status.error); CHECK (! r3.status.ok); }
    CHECK (! fsys::exists (base / "Exports" / "moved-live" / "probe.bin"));
}

#ifndef N11_BEFORE_FIX   // uses the corrected API (addOffline returns a Status)
TEST (N11, R017_OfflineIdentityReconciledAgainstRegisteredWritableRoots)
{
    const auto base = fsys::path (sldt::tempDir ("n11-017d"));
    fsys::create_directories (base / "Samples" / "Data");
    fs::RootRegistry reg;
    CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
    const auto saved = reg.find ("src")->identity;
    reg.remove ("src");
    CHECK (reg.add ("data", s8 (base / "Samples" / "Data"), fs::RootKind::Data).ok);   // registered while the source was unknown
    const auto s = reg.addOffline ("src", s8 (base / "Samples"), fs::RootKind::Source, saved);
    sldt::note ("addOffline", s.ok ? "ok" : s.error + " " + s.detail);
    CHECK (! s.ok);
    CHECK_EQ (reg.offline().size(), (size_t) 1);                 // protection is kept even though it was refused
    CHECK (! reg.revalidate().ok);                               // and every later write re-checks it
    fs::SafeWriter w (reg);
    CHECK (! w.createNew ("data", "probe.bin", { 1 }).status.ok);
    CHECK (! fsys::exists (base / "Samples" / "Data" / "probe.bin"));
}

#endif

// ---------------------------------------------------------------------------------------------------- SLD-G1a-018
TEST (N11, R018_RootCommittedOnlyInTheWalIsRecoveredAfterACrash)
{
    const auto base = fsys::path (sldt::tempDir ("n11-018crash"));
    fsys::create_directories (base / "Samples");
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); }       // creates the stores
    const int rc = runChild ({ "n11-commit-then-exit", s8 (base / "Data"), s8 (base / "Samples") });
    sldt::note ("child_exit", std::to_string (rc));
    const auto wal = sizeOf (base / "Data" / "userdata.sqlite-wal");
    sldt::note ("wal_bytes_after_crash", std::to_string (wal));
    CHECK (wal > 0);                                               // the committed root exists only in the WAL
    // variants of what a crash leaves: -shm stale (as left), -shm missing
    for (int v = 0; v < 2; ++v)
    {
        const auto copy = base / ("copy" + std::to_string (v));
        fsys::create_directories (copy);
        fsys::copy (base / "Data", copy / "Data", fsys::copy_options::recursive);
        if (v == 1) fsys::remove (copy / "Data" / "userdata.sqlite-shm");
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (copy / "Data"), kExe, err));
        sldt::note ("recovered_" + std::to_string (v), kinds (m) + err);
        int src = 0; for (auto& r : m.roots()) src += r.kind == "source";
        CHECK_EQ (src, 1);                                         // the committed source is protected again
    }
    // the same crash state, with the data folder moved INTO the source that exists only in the WAL: fail closed
    fsys::rename (base / "Data", base / "Samples" / "Data");
    const auto before = tree (base / "Samples");
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Samples" / "Data"), kExe, err);
    sldt::note ("overlap_reopen", std::string (opened ? "opened" : "refused") + " " + err);
    CHECK (! opened);
    sldt::note ("protected_tree", describe (before, tree (base / "Samples")));
    CHECK (before == tree (base / "Samples"));
}

TEST (N11, R018_TornAndForeignWalNeverYieldsAPartialRootSet)
{
    const auto base = fsys::path (sldt::tempDir ("n11-018torn"));
    fsys::create_directories (base / "Samples");
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); }
    CHECK_EQ (runChild ({ "n11-commit-then-exit", s8 (base / "Data"), s8 (base / "Samples") }), 0);
    const auto wal = base / "Data" / "userdata.sqlite-wal";
    const auto n = sizeOf (wal);
    auto variant = [&] (const std::string& tag, const std::function<void (const fsys::path&)>& damage) -> std::string
    {
        const auto copy = base / tag; fsys::create_directories (copy);
        fsys::copy (base / "Data", copy / "Data", fsys::copy_options::recursive);
        damage (copy / "Data" / "userdata.sqlite-wal");
        app::AppModel m; std::string err;
        const bool ok = m.open (s8 (copy / "Data"), kExe, err);
        int src = 0; if (ok) for (auto& r : m.roots()) src += r.kind == "source";
        const auto out = std::string (ok ? "opened" : "refused") + " sources=" + std::to_string (src) + " " + err;
        sldt::note (tag, out);
        return out;
    };
    // N15 SLD-G1a-022 (tightened, disclosed): bytes after the last verified commit cannot be proven obsolete -
    // garbage appended after the last commit, or the commit frame torn - so startup is refused (never a partial set)
    CHECK (variant ("garbage_tail", [] (const fsys::path& p) { std::ofstream f (p, std::ios::binary | std::ios::app); f << std::string (5000, '\x5a'); }).find ("refused") == 0);
    const auto torn = variant ("torn_commit_frame", [n] (const fsys::path& p) { fsys::resize_file (p, n - 100); });
    CHECK (torn.find ("refused") == 0);
    // WAL header damaged: SQLite would ignore the whole WAL, but it may have held an acknowledged root -> N13
    // SLD-G1a-020: the bootstrap refuses to start rather than run with possibly incomplete protection
    CHECK (variant ("bad_header", [] (const fsys::path& p) { std::fstream f (p, std::ios::binary | std::ios::in | std::ios::out); f.seekp (0); f.write ("XXXX", 4); }).find ("refused") == 0);
}

TEST (N11, R018_ASecondConnectionCannotHideARootOrShareTheStore)
{
    const auto base = fsys::path (sldt::tempDir ("n11-018busy"));
    fsys::create_directories (base / "Samples");
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); }
    const auto db = s8 (base / "Data" / "userdata.sqlite");
    // (1) the session owns its store: another connection cannot read a snapshot or write while it is open
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        sqlite3* other = nullptr;
        sqlite3_open_v2 (db.c_str(), &other, SQLITE_OPEN_READWRITE, nullptr);
        sqlite3_busy_timeout (other, 50);
        int db_cfg = 0; sqlite3_db_config (other, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, &db_cfg);
        const int b = sqlite3_exec (other, "BEGIN; SELECT count(*) FROM roots;", nullptr, nullptr, nullptr);
        sldt::note ("foreign_snapshot_while_open", b == SQLITE_OK ? "allowed" : sqlite3_errstr (b));
        const auto add = m.addSource (s8 (base / "Samples"));
        CHECK (add.ok);
        CHECK (b != SQLITE_OK);
        sqlite3_exec (other, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close (other);
    }
    {   // the root is there on the next start
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        int src = 0; for (auto& r : m.roots()) src += r.kind == "source";
        CHECK_EQ (src, 1);
    }
    // (2) a second instance on the same data folder is refused before it writes anything
    {
        app::AppModel a; std::string err;
        CHECK (a.open (s8 (base / "Data"), kExe, err));
        const auto before = tree (base / "Data");
        app::AppModel b; std::string err2;
        const bool second = b.open (s8 (base / "Data"), kExe, err2);
        sldt::note ("second_instance", std::string (second ? "opened" : "refused") + " " + err2);
        CHECK (! second);
        // (b's refused open may not change a's files; a's own WAL activity is excluded by comparing only names)
        std::string added; for (auto& [k, v] : tree (base / "Data")) if (! before.count (k)) added += k + " ";
        CHECK_EQ (added, std::string());
    }
    // (3) a foreign reader that holds a snapshot when the session starts: the session refuses to start
    {
        sqlite3* other = nullptr;
        sqlite3_open_v2 (db.c_str(), &other, SQLITE_OPEN_READWRITE, nullptr);
        int cfg = 0; sqlite3_db_config (other, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, &cfg);
        CHECK_EQ (sqlite3_exec (other, "BEGIN; SELECT count(*) FROM roots;", nullptr, nullptr, nullptr), SQLITE_OK);
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (base / "Data"), kExe, err);
        sldt::note ("start_with_foreign_reader", std::string (opened ? "opened" : "refused") + " " + err);
        CHECK (! opened);
        sqlite3_exec (other, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close (other);
    }
}

#ifndef N11_BEFORE_FIX   // uses the corrected API (Db::checkpoint)
TEST (N11, R018_CheckpointResultIsInspected)
{
    const auto base = fsys::path (sldt::tempDir ("n11-ckpt"));
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    store::Db a; CHECK (a.open (reg, "data", "c.sqlite").ok);
    CHECK (a.exec ("CREATE TABLE t (x); INSERT INTO t VALUES (1);").ok);
    sqlite3* other = nullptr;
    sqlite3_open_v2 (s8 (base / "Data" / "c.sqlite").c_str(), &other, SQLITE_OPEN_READONLY, nullptr);
    CHECK_EQ (sqlite3_exec (other, "BEGIN; SELECT count(*) FROM t;", nullptr, nullptr, nullptr), SQLITE_OK);
    CHECK (a.exec ("INSERT INTO t VALUES (2)").ok);
    const auto c = a.checkpoint();
    sldt::note ("busy_checkpoint", std::to_string (c.busy) + "," + std::to_string (c.logFrames) + "," + std::to_string (c.checkpointed) + " complete=" + (c.complete() ? "1" : "0"));
    CHECK (! c.complete());
    sqlite3_exec (other, "ROLLBACK", nullptr, nullptr, nullptr); sqlite3_close (other);
    const auto c2 = a.checkpoint();
    sldt::note ("free_checkpoint", std::to_string (c2.busy) + "," + std::to_string (c2.logFrames) + "," + std::to_string (c2.checkpointed));
    CHECK (c2.complete());
}
#endif

// CI gate probe (N12): with SLD_CI_GATE_PROBE set this case fails on purpose; CI runs it through the same pipeline as
// the real suite and requires the step to fail, proving that a failing test can never be reported as green.
TEST (CIGate, FailsOnlyWhenProbed)
{
    if (std::getenv ("SLD_CI_GATE_PROBE")) CHECK (! "deliberate failure for the CI gate probe");
}
