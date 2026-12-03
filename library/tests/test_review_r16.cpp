// Adversarial review R16 (of 1f2f997): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <cstdio>
#include <fstream>

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string states16 (app::AppModel& m) { std::string s; for (auto& r : m.roots()) s += r.kind + "=" + r.state + "; "; return s; }
// a directory link at `at` pointing to `target` (Windows: a directory symlink needs a privilege - skipped when it cannot
// be made; an owner would make a junction, which add() reports the same way)
bool makeDirLink16 (const fsys::path& target, const fsys::path& at)
{
    std::error_code ec; fsys::create_directory_symlink (target, at, ec);
    return ! ec;
}
size_t entries16 (const fsys::path& p) { std::error_code ec; if (! fsys::is_directory (p, ec)) return 0; size_t n = 0; for (auto it = fsys::recursive_directory_iterator (p, ec); it != fsys::recursive_directory_iterator(); it.increment (ec)) ++n; return n; }
// "moved to another drive": a copy (new identity) and the original removed
void moveAsCopy16 (const fsys::path& from, const fsys::path& to)
{
    fsys::create_directories (to.parent_path());
    fsys::copy (from, to, fsys::copy_options::recursive);
    fsys::remove_all (from);
}
} // namespace

// R16-A: --recover is the one writer that does NOT use the shared saved-root registration (registerSavedRoots, which
// R14-02/R15-01 taught to protect a link-replaced source by the folder its link leads to). recoverInto -> insideSavedRoot
// compares the target with each saved root by (1) insideByIdentity (target, savedPath) - ancestorIdentities (savedPath)
// opens the saved path with O_NOFOLLOW (Windows: FILE_FLAG_OPEN_REPARSE_POINT), so a saved path that IS a link gives no
// identity and "not inside" - and (2) the saved identity, which a library moved to another drive (a copy) no longer has.
// The R14-02/R15-01 scenario (sample library moved to another drive, junction left at the old path) therefore lets
// --recover create the data folder and userdata.sqlite INSIDE the moved sample library. Hard properties 1 and 5.
TEST (ReviewR16, RecoverWritesIntoALibraryMovedWithALinkLeftBehind)
{
    const auto base = fsys::path (sldt::tempDir ("r16-a"));
    for (int i = 0; i < 10; ++i) writeFile (base / "Lib" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    moveAsCopy16 (base / "Lib", base / "NewDrive" / "Lib");                     // library moved to another drive
    if (! makeDirLink16 (base / "NewDrive" / "Lib", base / "Lib")) { sldt::skip ("no directory link"); return; }
    // control: the app itself refuses a data folder inside the moved library (registerSavedRoots + addOfflineLink)
    {
        const auto ctl = base / "NewDrive" / "Lib" / "CtlData";
        fsys::create_directories (ctl);
        fsys::copy (base / "Data" / "userdata.sqlite", ctl / "userdata.sqlite");
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (ctl), SLD_TEST_WORKER_EXE, err);
        sldt::note ("control_app_open_inside_moved_library", opened ? "ok | " + states16 (m) : err);
        fsys::remove_all (ctl);
    }
    const auto before = sourceFingerprint (base / "NewDrive" / "Lib");
    const auto n0 = entries16 (base / "NewDrive" / "Lib");
    const auto r = app::recoverInto (s8 (base / "Data" / backupRel), s8 (base / "NewDrive" / "Lib" / "Restored"));
    std::string inside; std::error_code ec;
    for (auto& e : fsys::directory_iterator (base / "NewDrive" / "Lib" / "Restored", ec)) inside += s8 (e.path().filename()) + " ";
    sldt::note ("recover_into_moved_library", (r.ok ? std::string ("ok") : r.error + " " + r.detail) + "; written inside the moved sample library: " + inside);
    CHECK (! r.ok);
    CHECK (r.error == "target_inside_saved_root");
    CHECK (entries16 (base / "NewDrive" / "Lib") == n0);
    CHECK (sourceFingerprint (base / "NewDrive" / "Lib") == before);
}

// R16-B: R15-01's fix covers a source whose OWN folder was replaced by a link. The same move one level up - the owner
// moves the folder that CONTAINS the sample library (e.g. "Music") to an external drive and leaves a junction - is the
// R15-01 blocker again: with the drive not connected at start, the saved source path does not open ("open_failed") and
// the source is "offline (still protected)" by its saved identity only, which the copy no longer has. No followLink
// entry is made. Connected during the session, the moved library is unprotected: an export folder inside it (by its
// real path) is registered and written. With the drive connected AT START the same library is protected (the saved path
// opens through the link to a different identity -> "replaced by another folder (both protected)") - so protection
// depends on when the drive was plugged in, exactly the R15-01 defect. (Through the saved path the new path-text rule
// refuses; that control is noted.)
TEST (ReviewR16, SourceUnderAParentReplacedByALinkIsWrittenWhenTheLinkTargetAppearsAfterStart)
{
    const auto base = fsys::path (sldt::tempDir ("r16-b"));
    for (int i = 0; i < 10; ++i) writeFile (base / "Music" / "Lib" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
    fsys::create_directories (base / "Music" / "Lib" / "Out");                   // a folder inside the library (made BEFORE the
                                                                                 // move: a folder made after it could reuse the
                                                                                 // removed original's inode number on Linux)
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Music" / "Lib")).ok);
    }
    moveAsCopy16 (base / "Music", base / "NewDrive" / "Music");                 // the parent folder moved to another drive
    if (! makeDirLink16 (base / "NewDrive" / "Music", base / "Music")) { sldt::skip ("no directory link"); return; }
    // control: drive connected at start -> the moved library is protected
    {
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        const auto e = opened ? m.addExport (s8 (base / "NewDrive" / "Music" / "Lib" / "Out")) : fs::Status::fail ("not_opened", err);
        sldt::note ("control_drive_connected_at_start", (opened ? states16 (m) : err) + " | export inside moved library: " + (e.ok ? std::string ("ok (registered)") : e.error + " " + e.detail));
    }
    fsys::rename (base / "NewDrive", base / "NewDrive-unplugged");               // not connected at start
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("start", opened ? "ok | " + states16 (m) : err);
    CHECK (opened);
    if (! opened) return;
    fsys::rename (base / "NewDrive-unplugged", base / "NewDrive");               // ... connected during the session
    const auto before = entries16 (base / "NewDrive" / "Music" / "Lib");
    const auto viaSaved = m.addExport (s8 (base / "Music" / "Lib" / "Out"));
    sldt::note ("export_through_saved_source_path", viaSaved.ok ? std::string ("ok (registered)") : viaSaved.error + " " + viaSaved.detail);
    const auto e = m.addExport (s8 (base / "NewDrive" / "Music" / "Lib" / "Out"));
    sldt::note ("export_at_real_path_inside_moved_library", e.ok ? std::string ("ok (registered)") : e.error + " " + e.detail);
    if (e.ok)
    {
        std::string id; for (auto& r : m.roots()) if (r.kind == "export" && r.state == "ok") id = r.id;
        const auto w = m.writer().createNew (id, "kit.dudukitz", std::vector<std::uint8_t> (16, 7));
        sldt::note ("write_into_export", w.status.ok ? std::string ("written inside the moved library") : w.status.error);
    }
    CHECK (! viaSaved.ok);
    CHECK (! e.ok);
    CHECK (entries16 (base / "NewDrive" / "Music" / "Lib") == before);
}

// R16-C (MINOR, regression of the R15-01 fix vs f83e890): a followLink root protects only what its link leads to NOW.
// f83e890 kept the target resolved at start for the whole session; 1f2f997 drops it as soon as the link stops leading
// there. The owner tidies up the leftover link (deletes it, or re-points it) during the session - an ordinary action -
// and the moved library, which the app itself identified and protected a moment ago, becomes writable: an export inside
// it is registered and written.
TEST (ReviewR16, MovedLibraryLosesProtectionWhenTheLeftoverLinkIsRemovedDuringTheSession)
{
    const auto base = fsys::path (sldt::tempDir ("r16-c"));
    for (int i = 0; i < 10; ++i) writeFile (base / "Lib" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
    fsys::create_directories (base / "Lib" / "Out");                            // made before the move (no inode reuse on Linux)
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    moveAsCopy16 (base / "Lib", base / "NewDrive" / "Lib");
    if (! makeDirLink16 (base / "NewDrive" / "Lib", base / "Lib")) { sldt::skip ("no directory link"); return; }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("start", opened ? "ok | " + states16 (m) : err);
    CHECK (opened);
    if (! opened) return;
    const auto e0 = m.addExport (s8 (base / "NewDrive" / "Lib" / "Out"));       // control: protected while the link exists
    sldt::note ("export_while_link_exists", e0.ok ? std::string ("ok (registered)") : e0.error + " " + e0.detail);
    CHECK (! e0.ok);
    fsys::remove (base / "Lib");                                                // the owner deletes the leftover link
    const auto before = entries16 (base / "NewDrive" / "Lib");
    const auto e = m.addExport (s8 (base / "NewDrive" / "Lib" / "Out"));
    sldt::note ("export_after_link_removed", e.ok ? std::string ("ok (registered)") : e.error + " " + e.detail);
    if (e.ok)
    {
        std::string id; for (auto& r : m.roots()) if (r.kind == "export" && r.state == "ok") id = r.id;
        const auto w = m.writer().createNew (id, "kit.dudukitz", std::vector<std::uint8_t> (16, 7));
        sldt::note ("write_into_export", w.status.ok ? std::string ("written inside the moved library") : w.status.error);
    }
    CHECK (! e.ok);
    CHECK (entries16 (base / "NewDrive" / "Lib") == before);
}

// R16-D (NIT, R15-04 incomplete): R15-04 moved the bootstrap bounds into the shared registerSavedRoots so --diagnose
// "refuses what a start refuses" - but diagnose only runs that replay when it could read at most 100000 saved rows
// (store(): "LIMIT 100001", savedRootsRead = rows <= 100000). For the ROW-COUNT bound itself (more than 100000 saved
// roots) the replay is skipped, and a library the app refuses at every start ("saved_roots_exceed_bootstrap_limit") is
// reported healthy: "Both stores are readable and consistent. Nothing needs to be done."
#include <sqlite3.h>
TEST (ReviewR16, DiagnoseCallsHealthyALibraryWithTooManySavedRootsForTheAppToStart)
{
    const auto base = fsys::path (sldt::tempDir ("r16-d"));
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    {   // 100001 small saved export rows (app closed)
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        const std::string q = "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 100001) "
                              "INSERT INTO roots (id, path, kind, added_at) SELECT 'e' || i, '/nonexistent/e' || i, 'export', 4102444800 FROM n";
        CHECK (sqlite3_exec (db, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_exec (db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
        sqlite3_close (db);
    }
    bool opened = false; std::string err;
    { app::AppModel m; opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err); }
    const auto d = app::diagnose (s8 (base / "Data"));
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    std::string adv; for (auto& x : d.advice) adv += x + " | ";
    sldt::note ("app_open", opened ? std::string ("ok") : err);
    sldt::note ("diagnose", "state=" + rep.get ("state").s + " healthy=" + (d.healthy ? "true" : "false") + " | advice: " + adv.substr (0, 400));
    CHECK (opened || ! d.healthy);
}
