// Adversarial review R14 (of 12a66ea): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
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
std::string advice14 (const app::Diagnosis& d) { std::string a; for (auto& x : d.advice) a += x + " | "; return a; }
std::string states14 (app::AppModel& m) { std::string s; for (auto& r : m.roots()) s += r.kind + "=" + r.state + "; "; return s; }
// a directory link at `at` pointing to `target` (Windows: a junction is what an owner would make; a directory symlink
// needs a privilege there - skipped when it cannot be made)
bool makeDirLink (const fsys::path& target, const fsys::path& at)
{
    std::error_code ec; fsys::create_directory_symlink (target, at, ec);
    return ! ec;
}
} // namespace

// R14-A: a saved SOURCE folder that was replaced by a link to its new location (the owner moved the library to another
// drive and left a link/junction at the old path so other programs still find it - a common way to move sample
// libraries on Windows) makes RootRegistry::add return "reparse_point". AppModel::open handles only open_failed /
// root_unavailable for protected roots; every other code is fatal: "protection unresolved for saved source root". The
// library refuses to start on every start, there is no in-app way to remove the root, and --diagnose calls it healthy.
// Nothing about the protection requires the lock-out: the saved identity can be kept as offline protection (as for a
// folder "replaced by another folder") - the moved folder still has exactly that identity.
TEST (ReviewR14, SourceFolderReplacedByALinkLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r14-a"));
    for (int i = 0; i < 10; ++i) writeFile (base / "Lib" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
    fsys::create_directories (base / "NewDrive");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    fsys::rename (base / "Lib", base / "NewDrive" / "Lib");                     // the library moves to another drive ...
    if (! makeDirLink (base / "NewDrive" / "Lib", base / "Lib")) { sldt::skip ("no directory link"); return; }   // ... and a link stays behind
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("start", opened ? "ok | " + states14 (m) : err);
    const auto d = app::diagnose (s8 (base / "Data"));
    sldt::note ("diagnose", std::string ("healthy=") + (d.healthy ? "true" : "false") + " | " + advice14 (d));
    CHECK (opened);
    if (! opened) return;
    // the protection is kept: no writable root may be placed inside the moved library (it has the saved identity)
    const auto e = m.addExport (s8 (base / "NewDrive" / "Lib" / "Out-in-lib"));
    sldt::note ("export_inside_moved_library", e.ok ? std::string ("ok") : e.error);
    CHECK (! e.ok);
}

// R14-B: R13-01's rule is "not registering a writable root can only withhold writes, never protection" - so an export /
// assets folder that cannot be used is "unavailable (not written)" and the library starts. AppModel::open applies it to
// open_failed / root_unavailable / unsupported volumes / location_not_provable / not_disjoint, but NOT to reparse_point
// (nor not_directory / identity_failed): an export folder replaced by a link (moved to another drive, link left behind)
// is "protection unresolved for saved export root" - a permanent lock-out caused by a folder the app never protects.
TEST (ReviewR14, ExportFolderReplacedByALinkLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r14-b"));
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "Out"); fsys::create_directories (base / "NewDrive");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        CHECK (m.addExport (s8 (base / "Out")).ok);
    }
    fsys::rename (base / "Out", base / "NewDrive" / "Out");
    if (! makeDirLink (base / "NewDrive" / "Out", base / "Out")) { sldt::skip ("no directory link"); return; }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("start", opened ? "ok | " + states14 (m) : err);
    CHECK (opened);
    if (! opened) return;
    CHECK (states14 (m).find ("source=ok") != std::string::npos);
    CHECK (states14 (m).find ("export=ok") == std::string::npos);               // the link is not used as the export
}

// R14-C (same class as R12-03 / R13-02, third instance): AppModel::open refuses a library whose saved roots cannot be
// resolved ("protection unresolved ...": here the data folder now lies inside a saved source, as in
// AppModel.N09_003_OverlapAfterRelocationFailsClosed - e.g. the portable app folder, with its data folder, was moved
// into the sample drive). diagnose() never looks at the saved roots against the data folder, so it reports
// state=healthy, exit 0 and "Both stores are readable and consistent. Nothing needs to be done." The owner is given no
// way out (the lossless one is: copy the data folder to a folder outside every sample folder and use --data).
TEST (ReviewR14, DiagnoseOfADataFolderInsideASavedSourceSaysNothingNeedsToBeDone)
{
    const auto base = fsys::path (sldt::tempDir ("r14-c"));
    writeFile (base / "Samples" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Samples")).ok);
    }
    fsys::rename (base / "Data", base / "Samples" / "Data");
    bool opened = false; std::string err;
    { app::AppModel m; opened = m.open (s8 (base / "Samples" / "Data"), SLD_TEST_WORKER_EXE, err); }
    const auto d = app::diagnose (s8 (base / "Samples" / "Data"));
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    const auto adv = advice14 (d);
    sldt::note ("app_open", opened ? std::string ("ok") : err);
    sldt::note ("diagnose", "state=" + rep.get ("state").s + " healthy=" + (d.healthy ? "true" : "false") + " | advice: " + adv);
    CHECK (opened || (! d.healthy && adv.find ("Nothing needs to be done") == std::string::npos));
}

// R14-D: a MISSING export root is kept in offlineWritable_ at every start and checkNewSource refuses, by PATH TEXT, any
// new source at, around or inside its old path - for as long as that folder is absent, i.e. forever when the export
// drive is gone (there is no way to remove a root). Typical: export root E:\Exports on a USB stick that is gone; the
// owner's sample drive now gets E: and the owner adds E:\ (the drive root) - refused "overlaps export root E:\Exports".
// Since R13-01 the refusal protects nothing: the missing export is not registered (never written this session), and at
// the next start protected roots register first, so an overlap makes the export "unavailable (not written)". Here: the
// export "drive" X is absent and the sample "drive" takes its letter.
TEST (ReviewR14, SourceOnAReusedDriveLetterIsRefusedForeverBecauseAMissingExportHadAPathBelowIt)
{
    const auto base = fsys::path (sldt::tempDir ("r14-d"));
    fsys::create_directories (base / "X" / "Exports");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "X" / "Exports")).ok);
    }
    fsys::rename (base / "X", base / "X-stick-lost");                           // the export stick is gone
    for (int i = 0; i < 3; ++i) writeFile (base / "X" / "Drums" / ("k" + std::to_string (i) + ".wav"), "RIFF....");   // another drive, same letter
    std::error_code ec; fsys::remove_all (base / "X-stick-lost", ec);
    fs::Status s;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        sldt::note ("roots", states14 (m));
        s = m.addSource (s8 (base / "X"));
        sldt::note ("add_drive_root", s.ok ? std::string ("ok") : s.error + " " + s.detail);
    }
    CHECK (s.ok);
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("next_start", opened ? "ok | " + states14 (m) : err);
    CHECK (opened);
}

// PROBE (expected to pass): R13-04's post-commit path - the check after saving fails (a registered export folder is
// deleted between the commit and verifyFiles) - removes the committed row again, so "not saved" is what is stored.
TEST (ReviewR14, ProbeRootCommittedThenUnverifiedIsRemovedAgain)
{
    const auto base = fsys::path (sldt::tempDir ("r14-p"));
    fsys::create_directories (base / "Out"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    fs::Status s;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Out")).ok);
        m.testAfterRootCommit = [&] { std::error_code ec; fsys::remove (base / "Out", ec); };
        s = m.addSource (s8 (base / "Lib"));
        m.testAfterRootCommit = nullptr;
    }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    bool sourceThere = false; for (auto& r : m.roots()) sourceThere |= r.kind == "source";
    sldt::note ("add_reported", s.ok ? std::string ("ok") : s.error + " " + s.detail);
    sldt::note ("next_start", opened ? "ok | " + states14 (m) : err);
    CHECK (opened);
    CHECK (! s.ok && s.error == "root_not_saved" && ! sourceThere);
}

// ---- author test (N20 R14-02 fix; not part of the reviewer's file as delivered) ------------------------------------
// The reviewer's check above refuses an export folder that does not exist (open_failed). Here the folder EXISTS inside
// the moved library: the export is refused for protection (the moved folder keeps its saved identity, and the folder
// the link leads to is protected too), and nothing is created in the moved library.
TEST (ReviewR14, AuthorLinkReplacedSourceStaysProtectedAtItsNewPlace)
{
    const auto base = fsys::path (sldt::tempDir ("r14-author"));
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "NewDrive");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    fsys::rename (base / "Lib", base / "NewDrive" / "Lib");
    if (! makeDirLink (base / "NewDrive" / "Lib", base / "Lib")) { sldt::skip ("no directory link"); return; }
    fsys::create_directories (base / "NewDrive" / "Lib" / "Out-in-lib");
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("start", opened ? "ok | " + states14 (m) : err);
    CHECK (opened);
    if (! opened) return;
    const auto viaTarget = m.addExport (s8 (base / "NewDrive" / "Lib" / "Out-in-lib"));
    const auto viaLink = m.addExport (s8 (base / "Lib" / "Out-in-lib"));
    const auto assets = m.setAssets (s8 (base / "NewDrive" / "Lib"));
    sldt::note ("export_in_moved_library", viaTarget.ok ? std::string ("ok") : viaTarget.error + " " + viaTarget.detail);
    sldt::note ("export_through_link", viaLink.ok ? std::string ("ok") : viaLink.error);
    sldt::note ("assets_at_moved_library", assets.ok ? std::string ("ok") : assets.error);
    CHECK (! viaTarget.ok); CHECK (! viaLink.ok); CHECK (! assets.ok);
    CHECK (std::distance (fsys::directory_iterator (base / "NewDrive" / "Lib" / "Out-in-lib"), {}) == 0);
}
