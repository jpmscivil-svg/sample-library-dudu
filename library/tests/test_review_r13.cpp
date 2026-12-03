// Adversarial review R13 (of ccf7f29): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <sqlite3.h>   // (author test below)
#include <cstdio>
#include <fstream>

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string advice13 (const app::Diagnosis& d) { std::string a; for (auto& x : d.advice) a += x + " | "; return a; }
std::string states13 (app::AppModel& m) { std::string s; for (auto& r : m.roots()) s += r.kind + "=" + r.state + "; "; return s; }
} // namespace

// R13-A (regression of R12-02): ccf7f29 remembers a MISSING saved export root in offlineWritable_, and that list is
// consulted by RootRegistry::add for every Source - including the SAVED sources re-registered at start. A saved source
// that fails there is fatal ("protection unresolved for saved source root"). The commit message says the list is "used
// only when adding sources" and "never fails a start", but a saved source and a missing export can overlap by path text
// through ordinary actions: here the owner deletes the (empty) export folder while the app runs, then adds the folder
// around it as a source. add() compares against the REGISTERED export by identity chain only, which is empty for a
// missing folder, so the source is accepted and saved. On the next start the export is missing -> offlineWritable_ ->
// the saved source overlaps it by path text -> the whole library refuses to start, on every start, for as long as the
// export folder is absent. (Windows: the same happens when a USB export drive is swapped for another drive that gets
// the same letter mid-session and the new drive root is added as a source.) At b7d182e this library started.
TEST (ReviewR13, SourceAddedAroundAnExportFolderDeletedDuringTheSessionLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r13-a"));
    fsys::create_directories (base / "Media" / "Out"); writeFile (base / "Media" / "kit" / "a.wav", "RIFF....");
    std::string added;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Media" / "Out")).ok);
        const auto c = m.addSource (s8 (base / "Media"));
        sldt::note ("control_add_around_present_export", c.ok ? "ok" : c.error);
        CHECK (! c.ok);                                                           // control: refused while the folder is there
        std::error_code ec; fsys::remove (base / "Media" / "Out", ec);           // the owner tidies up the empty export folder
        const auto s = m.addSource (s8 (base / "Media"));
        added = s.ok ? "ok" : s.error + " " + s.detail;
    }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("add_around_deleted_export_same_session", added);
    sldt::note ("next_start", opened ? "ok | " + states13 (m) : err);
    // the add is REPORTED as failed (root_not_saved: verifyFiles fails because a registered root is gone), but its row
    // was committed before that check - so the reported refusal does not protect the owner: the library must still open
    CHECK (opened);
}

// R13-B (same root cause, second route): an export root whose folder was REPLACED (another folder now at its path) is
// dropped at start ("replaced by another folder (not used)") and not remembered at all, so a source can be added around
// it. Once the replacement folder is gone, the next start remembers the missing export by path text and the saved source
// is fatal again. (If the original export folder comes back instead, the start fails as well - the pre-existing R12-B
// case for the "replaced" branch.)
TEST (ReviewR13, SourceAddedAroundAReplacedExportFolderLocksTheLibraryOutOnceItIsGone)
{
    const auto base = fsys::path (sldt::tempDir ("r13-b"));
    fsys::create_directories (base / "Media" / "Out"); writeFile (base / "Media" / "kit" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Media" / "Out")).ok);
    }
    fsys::rename (base / "Media" / "Out", base / "Out-old");                      // the export folder moved away ...
    fsys::create_directories (base / "Media" / "Out");                            // ... and another folder made at its path
    std::string added;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        sldt::note ("roots_while_replaced", states13 (m));
        const auto s = m.addSource (s8 (base / "Media"));
        added = s.ok ? "ok" : s.error + " " + s.detail;
    }
    std::error_code ec; fsys::remove (base / "Media" / "Out", ec);               // the stand-in folder is deleted again
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("add_around_replaced_export", added);
    sldt::note ("next_start", opened ? "ok | " + states13 (m) : err);
    CHECK (added != "ok" || opened);
}

// R13-C (same class as R12-03, not covered by its fix): AppModel::open refuses a data folder on an unsupported volume
// (checkWritableVolume: exFAT/FAT/network...) before anything else, but diagnose() registers the folder as Data, and
// RootRegistry::add skips the volume check for RootKind::Data. So the diagnostic of a folder the app refuses reports
// state "healthy", exit 0 and "Both stores are readable and consistent. Nothing needs to be done." (e.g. the owner
// copied the data folder to an exFAT USB stick, or followed the R11-01 copy advice onto one).
TEST (ReviewR13, DiagnoseOfADataFolderOnAnUnsupportedVolumeSaysNothingNeedsToBeDone)
{
    const auto base = fsys::path (sldt::tempDir ("r13-c"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "StickData"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
#ifdef _WIN32
    fs::testVolumeName = [] (const std::string& p) { return p.find ("StickData") != std::string::npos ? std::string ("exFAT") : std::string ("NTFS"); };
#else
    fs::testVolumeName = [] (const std::string& p) { return p.find ("StickData") != std::string::npos ? std::string ("exfat") : std::string ("local"); };
#endif
    bool opened = false; std::string err;
    { app::AppModel m; opened = m.open (s8 (base / "StickData"), SLD_TEST_WORKER_EXE, err); }
    const auto d = app::diagnose (s8 (base / "StickData"));
    fs::testVolumeName = nullptr;
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    const auto adv = advice13 (d);
    sldt::note ("app_open", opened ? std::string ("ok") : err);
    sldt::note ("diagnose", "state=" + rep.get ("state").s + " healthy=" + (d.healthy ? "true" : "false") + " | advice: " + adv);
    CHECK (opened || (! d.healthy && adv.find ("Nothing needs to be done") == std::string::npos));
}

// R13-D: T-ID-4 (relabelled drive: an offline saved source re-added at another path) now goes through add()'s
// offlineWritable_ check, whose path-text fallback refuses a source whose NEW path is an ancestor of a missing export's
// saved path - even though the folder being promoted is, by identity, exactly the saved source, which was registered
// disjoint from that export. Simulated: export at X/Exp, source at Y; X moves away and Y takes X's place (Windows: the
// export drive is absent and the source drive comes back under the export drive's letter). The source cannot be
// re-attached until the export folder returns.
TEST (ReviewR13, RelabelledSourceIsRefusedBecauseAMissingExportOnceHadAPathBelowIt)
{
    const auto base = fsys::path (sldt::tempDir ("r13-d"));
    fsys::create_directories (base / "X" / "Exp");
    for (int i = 0; i < 10; ++i) writeFile (base / "Y" / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "X" / "Exp")).ok);
        CHECK (m.addSource (s8 (base / "Y")).ok);
    }
    fsys::rename (base / "X", base / "X-drive-absent");                         // the export "drive" is not there
    fsys::rename (base / "Y", base / "X");                                        // the source "drive" comes back under its letter
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    CHECK (opened);
    if (! opened) { sldt::note ("open", err); return; }
    sldt::note ("roots_before", states13 (m));
    const auto s = m.addSource (s8 (base / "X"));
    sldt::note ("relabel", s.ok ? "ok " + s.detail : s.error + " " + s.detail);
    CHECK (s.ok && s.detail.rfind ("relabelled:", 0) == 0);
}

// R13-E (pre-existing, surfaced by R13-A): AppModel::addRoot commits the roots row, THEN runs verifyFiles(); when that
// fails (any registered root unavailable makes validatedDbPath's revalidate fail - here an export folder deleted during
// the session) it un-registers the root and returns "root_not_saved". The row stays committed, so on the next start the
// source the owner was told was NOT saved is there (and, with R13-A, can lock the library out). The report must match
// what is stored.
TEST (ReviewR13, AddSourceReportsNotSavedButTheRootIsSaved)
{
    const auto base = fsys::path (sldt::tempDir ("r13-e"));
    fsys::create_directories (base / "Out"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    fs::Status s;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Out")).ok);
        std::error_code ec; fsys::remove (base / "Out", ec);                     // an unrelated export folder is deleted
        s = m.addSource (s8 (base / "Lib"));                                      // a disjoint source
    }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    CHECK (opened);
    bool sourceThere = false; for (auto& r : m.roots()) sourceThere |= r.kind == "source";
    sldt::note ("add_reported", s.ok ? std::string ("ok") : s.error + " " + s.detail);
    sldt::note ("next_start", opened ? "ok | " + states13 (m) : err);
    CHECK (s.ok == sourceThere);
}

#if defined(__linux__)
#include <sched.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
// PROBE (expected to pass): R12-04's parent proof without the "mounted below" rule still refuses a parent that is itself
// a bind mount of a source sub-tree, for open and for --recover, and nothing is created inside the source.
TEST (ReviewR13, ProbeParentProofStillRefusesABindMountedSourceParent)
{
    const auto base = fsys::path (sldt::tempDir ("r13-p"));
    fsys::create_directories (base / "Lib" / "sub"); writeFile (base / "Lib" / "sub" / "a.wav", "RIFF....");
    fsys::create_directories (base / "Bind");
    std::string backup;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        backup = s8 (base / "Data" / m.backup (err));
    }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        if (::mount (s8 (base / "Lib" / "sub").c_str(), s8 (base / "Bind").c_str(), nullptr, MS_BIND, nullptr) != 0) ::_exit (93);
        int bad = 0;
        { app::AppModel m; std::string err; if (m.open (s8 (base / "Bind" / "NewData"), SLD_TEST_WORKER_EXE, err)) bad |= 1; }
        if (app::recoverInto (backup, s8 (base / "Bind" / "Rec")).ok) bad |= 2;
        std::error_code ec;
        if (fsys::exists (base / "Lib" / "sub" / "NewData", ec) || fsys::exists (base / "Lib" / "sub" / "Rec", ec)) bad |= 4;
        ::_exit (bad);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    const int rc = WIFEXITED (st) ? WEXITSTATUS (st) : 99;
    if (rc >= 91 && rc <= 93) { sldt::skip ("no mount namespace"); return; }
    sldt::note ("child", std::to_string (rc));
    CHECK_EQ (rc, 0);
}
#endif

// ---- author test (N20 R13-01 fix; not part of the reviewer's file as delivered) ------------------------------------
// A library that already holds a source AROUND a saved export root (as created before the fix) starts: protected roots
// are registered first, so the overlap is found on the export side, which is then unavailable (never written) - not a
// lock-out. The source keeps its protection.
TEST (ReviewR13, AuthorLegacySourceAroundAnExportRootStillStarts)
{
    const auto base = fsys::path (sldt::tempDir ("r13-author"));
    fsys::create_directories (base / "Media" / "Out"); writeFile (base / "Media" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Media" / "Out")).ok);
    }
    {   // the overlapping source row, written as an older build could have (app closed)
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        const std::string q = "INSERT INTO roots (id, path, kind, added_at) VALUES ('src-legacy', '" + s8 (base / "Media") + "', 'source', 4102444800)";
        CHECK (sqlite3_exec (db, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_exec (db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
        sqlite3_close (db);
    }
    const auto outBefore = fsys::exists (base / "Media" / "Out") ? std::distance (fsys::directory_iterator (base / "Media" / "Out"), {}) : -1;
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    std::string states; for (auto& r : m.roots()) states += r.kind + "=" + r.state + "; ";
    sldt::note ("start", opened ? "ok | " + states : err);
    CHECK (opened);
    CHECK (states.find ("source=ok") != std::string::npos);
    CHECK (states.find ("export=unavailable") != std::string::npos);
    CHECK (std::distance (fsys::directory_iterator (base / "Media" / "Out"), {}) == outBefore);
}
