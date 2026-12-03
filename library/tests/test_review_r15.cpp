// Adversarial review R15 (of f83e890): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <sqlite3.h>
#include <cstdio>
#include <fstream>

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string advice15 (const app::Diagnosis& d) { std::string a; for (auto& x : d.advice) a += x + " | "; return a; }
std::string states15 (app::AppModel& m) { std::string s; for (auto& r : m.roots()) s += r.kind + "=" + r.state + "; "; return s; }
// a directory link at `at` pointing to `target` (Windows: a directory symlink needs a privilege - skipped when it cannot
// be made; an owner would make a junction, which add() reports the same way)
bool makeDirLink15 (const fsys::path& target, const fsys::path& at)
{
    std::error_code ec; fsys::create_directory_symlink (target, at, ec);
    return ! ec;
}
size_t entries15 (const fsys::path& p) { std::error_code ec; if (! fsys::is_directory (p, ec)) return 0; size_t n = 0; for (auto it = fsys::recursive_directory_iterator (p, ec); it != fsys::recursive_directory_iterator(); it.increment (ec)) ++n; return n; }
} // namespace

// R15-A: R14-02 protects a source folder that was REPLACED BY A LINK "by its saved identity AND by the folder the link
// leads to" - but the folder the link leads to is resolved ONCE, at start (registerSavedRoots -> resolvedIdentity). The
// common case of R14-02 is a library moved to ANOTHER drive (a copy: new identity; the saved identity is gone for good)
// with a link/junction left behind. If that drive is not connected when the app starts (external sample drive), the link
// dangles: only the dead saved identity is kept. When the drive is connected during the session, nothing protects the
// moved library: an export folder chosen at <saved source path>\Out - i.e. THROUGH the saved source root's own path - is
// registered, and the app writes into the owner's sample library. revalidate() does not look at offline roots, and
// add() compares writable roots with offline roots by identity only.
TEST (ReviewR15, LinkReplacedSourceIsWrittenThroughItsSavedPathWhenTheLinkTargetAppearsAfterStart)
{
    const auto base = fsys::path (sldt::tempDir ("r15-a"));
    for (int i = 0; i < 10; ++i) writeFile (base / "Lib" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
    fsys::create_directories (base / "NewDrive");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    // the library is moved to another drive (a copy there: a new identity), and a link is left at the old path
    fsys::copy (base / "Lib", base / "NewDrive" / "Lib", fsys::copy_options::recursive);
    fsys::remove_all (base / "Lib");
    if (! makeDirLink15 (base / "NewDrive" / "Lib", base / "Lib")) { sldt::skip ("no directory link"); return; }
    fsys::create_directories (base / "NewDrive" / "Lib" / "Out");                // a folder inside the moved library
    fsys::rename (base / "NewDrive", base / "NewDrive-unplugged");               // the external drive is not connected at start
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("start", opened ? "ok | " + states15 (m) : err);
    CHECK (opened);
    if (! opened) return;
    fsys::rename (base / "NewDrive-unplugged", base / "NewDrive");               // ... and is connected during the session
    const auto before = entries15 (base / "NewDrive" / "Lib");
    std::string id;
    const auto e = m.addExport (s8 (base / "Lib" / "Out"));                     // through the saved SOURCE path
    sldt::note ("export_through_saved_source_path", e.ok ? std::string ("ok (registered)") : e.error + " " + e.detail);
    if (e.ok)
    {
        for (auto& r : m.roots()) if (r.kind == "export" && r.state == "ok") id = r.id;
        const auto w = m.writer().createNew (id, "kit.dudukitz", std::vector<std::uint8_t> (16, 7));
        sldt::note ("write_into_export", w.status.ok ? "written: " + s8 (base / "NewDrive" / "Lib" / "Out" / "kit.dudukitz")
                                                     + (fsys::exists (base / "NewDrive" / "Lib" / "Out" / "kit.dudukitz") ? " (exists inside the moved library)" : "")
                                                     : w.status.error);
    }
    const auto e2 = m.addExport (s8 (base / "NewDrive" / "Lib" / "Out"));       // the same folder by its real path
    sldt::note ("export_at_link_target", e2.ok ? std::string ("ok (registered)") : e2.error + " " + e2.detail);
    CHECK (! e.ok);
    CHECK (entries15 (base / "NewDrive" / "Lib") == before);                     // nothing created inside the sample library
}

// R15-B: a library moved on the SAME drive keeps its identity. Moved plainly, addSource(new path) finds the offline saved
// source by identity and relabels it (L0b T-ID-4: user data follows). Moved WITH A LINK left at the old path (R14-02), the
// saved identity is kept only as "<id>-previous", which addSource deliberately skips; the owner's re-add is refused as
// "possible_clone_or_copy", and the only way on (SameAs::NewRoot) makes a new root - the location-keyed user data
// ("<rootId>:<rel>") stays with the old, never-again-usable root id and is not offered. Here the app HAS the proof (same
// identity, and the saved path even leads to it) and still cannot reattach.
TEST (ReviewR15, LibraryMovedOnTheSameDriveWithALinkLeftBehindCannotBeReattached)
{
    auto run = [] (const std::string& tag, bool leaveLink, std::string& out) -> int
    {
        const auto base = fsys::path (sldt::tempDir (tag));
        for (int i = 0; i < 12; ++i) writeFile (base / "Lib" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i * 7919));
        fsys::create_directories (base / "Music");
        {
            app::AppModel m; std::string err;
            if (! m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)) { out = "first open: " + err; return 0; }
            if (! m.addSource (s8 (base / "Lib")).ok) { out = "first add failed"; return 0; }
        }
        fsys::rename (base / "Lib", base / "Music" / "Lib");                     // same drive: same identity
        if (leaveLink && ! makeDirLink15 (base / "Music" / "Lib", base / "Lib")) return -1;
        app::AppModel m; std::string err;
        if (! m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)) { out = "open: " + err; return 0; }
        const auto s = m.addSource (s8 (base / "Music" / "Lib"));
        out = states15 (m) + " | re-add: " + (s.ok ? "ok " + s.detail : s.error + " " + s.detail);
        return s.ok && s.detail.rfind ("relabelled:", 0) == 0 ? 1 : 0;
    };
    std::string plain, linked;
    const int p = run ("r15-b-plain", false, plain);
    const int l = run ("r15-b-link", true, linked);
    if (l < 0) { sldt::skip ("no directory link"); return; }
    sldt::note ("plain_move", plain);
    sldt::note ("move_with_link_left", linked);
    CHECK (p == 1);                                                              // control: the plain move is reattached
    CHECK (l == 1);
}

// R15-C: the DATA folder replaced by a link (the owner moved "Sample Library Dudu Data" - the portable default next to the
// exe - to a larger drive and left a junction, the usual Windows way to move an app's data). AppModel::open refuses at
// every start (Windows: "data folder: cloud_or_placeholder_folder_unsupported", no way out given), and --diagnose stops at "data_folder_not_usable
// ... cannot be used as it is (reparse_point)" without reading the stores or saying what to do. The lossless way out
// exists and is one argument: --data "<the folder the link leads to>". Same class as R14-01/02 (a link in a folder's
// place locks the owner out), for the one folder R14 did not cover.
TEST (ReviewR15, DataFolderReplacedByALinkLocksTheLibraryOutWithNoWayOut)
{
    const auto base = fsys::path (sldt::tempDir ("r15-c"));
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "BigDrive"); fsys::create_directories (base / "App");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "App" / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    fsys::rename (base / "App" / "Data", base / "BigDrive" / "Data");
    if (! makeDirLink15 (base / "BigDrive" / "Data", base / "App" / "Data")) { sldt::skip ("no directory link"); return; }
    bool opened = false; std::string err;
    { app::AppModel m; opened = m.open (s8 (base / "App" / "Data"), SLD_TEST_WORKER_EXE, err); }
    const auto d = app::diagnose (s8 (base / "App" / "Data"));
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    const auto adv = advice15 (d);
    sldt::note ("app_open", opened ? std::string ("ok") : err);
    sldt::note ("diagnose", "state=" + rep.get ("state").s + " healthy=" + (d.healthy ? "true" : "false") + " | advice: " + adv);
    // required: the library opens, or the diagnostic the refusal points to reads the stores and gives the lossless way
    // out (--data with the folder the link leads to). (Linux: open()'s own message happens to carry the copy advice,
    // because the location proof fails; on Windows open() fails first in checkWritableVolume - the junction's
    // REPARSE_POINT attribute - with "cloud_or_placeholder_folder_unsupported" and no advice at all: code review.)
    CHECK (opened || (! d.healthy && adv.find ("--data") != std::string::npos));
    CHECK (opened || rep.get ("userdata").get ("state").s == "ok");
}

// R15-D (NIT, R14-03 class): --diagnose replays the saved-root registration, but not open()'s bootstrap bounds (at most
// 100000 roots, 4 MiB of text, 128 KiB per path). A library the app refuses for them ("saved_roots_exceed_bootstrap_limit")
// is reported healthy: "Both stores are readable and consistent; nothing needs restoring."
TEST (ReviewR15, DiagnoseCallsHealthyALibraryTheAppRefusesForItsBootstrapBounds)
{
    const auto base = fsys::path (sldt::tempDir ("r15-d"));
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    {   // one saved export row with a 130 KiB path (app closed)
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        const std::string q = "INSERT INTO roots (id, path, kind, added_at) VALUES ('exp-long', '/nonexistent/' || hex (zeroblob (65 * 1024)), 'export', 4102444800)";
        CHECK (sqlite3_exec (db, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_exec (db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
        sqlite3_close (db);
    }
    bool opened = false; std::string err;
    { app::AppModel m; opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err); }
    const auto d = app::diagnose (s8 (base / "Data"));
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    sldt::note ("app_open", opened ? std::string ("ok") : err);
    sldt::note ("diagnose", "state=" + rep.get ("state").s + " healthy=" + (d.healthy ? "true" : "false") + " | advice: " + advice15 (d).substr (0, 400));
    CHECK (opened || ! d.healthy);
}
