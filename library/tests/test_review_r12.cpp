// Adversarial review R12 (of b7d182e): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#ifndef _WIN32
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string fileText12 (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
std::string advice12 (const app::Diagnosis& d) { std::string a; for (auto& x : d.advice) a += x + " | "; return a; }
#ifndef _WIN32
void note12 (const fsys::path& f, const std::string& s) { std::ofstream (f, std::ios::binary) << s; }
// runs fn in a child process with a private mount namespace; returns the child's exit code, or -1 if namespaces are
// unavailable (the caller skips)
int inMountNs (const std::function<int()>& fn)
{
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        ::_exit (fn());
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (! WIFEXITED (st)) return 99;
    const int rc = WEXITSTATUS (st);
    return rc == 91 || rc == 92 || rc == 93 ? -1 : rc;
}
#endif
} // namespace

// R12-B: R11-05 registers an unavailable export/assets root offline only when its volume is UNSUPPORTED. A saved export
// root that is simply not there at start (folder renamed/moved away, drive letter not present: "root_unavailable" /
// "open_failed") still takes the old branch - `failed_.push_back(...); continue;` - and is not registered at all. So
// during that session a source can be added AROUND (or at) its path, and once the export folder is back the library
// refuses to start: exactly the lock-out R11-05 was meant to close, for the commonest kind of "unavailable".
TEST (ReviewR12, SourceAddedAroundAMissingExportRootLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r12-b"));
    fsys::create_directories (base / "Media" / "Out"); writeFile (base / "Media" / "kit" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Media" / "Out")).ok);
        const auto s = m.addSource (s8 (base / "Media"));
        sldt::note ("control_add_around_available_export", s.ok ? "ok" : s.error);
        CHECK (! s.ok);                                                          // control: refused while the export root is known
    }
    fsys::rename (base / "Media" / "Out", base / "Out-moved-away");             // the export folder is temporarily not there
    std::string addedWhileMissing;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        std::string states; for (auto& r : m.roots()) states += r.kind + "=" + r.state + "; ";
        sldt::note ("roots_while_missing", states);
        const auto s = m.addSource (s8 (base / "Media"));
        addedWhileMissing = s.ok ? "ok" : s.error + " " + s.detail;
    }
    fsys::rename (base / "Out-moved-away", base / "Media" / "Out");             // it comes back
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("add_around_missing_export", addedWhileMissing);
    sldt::note ("next_start", opened ? std::string ("ok") : err);
    CHECK (addedWhileMissing != "ok" || opened);                                 // either refused then, or the library still opens
}

#ifndef _WIN32
// R12-E: R11-05's "around" check (disjointFromOfflineWritable) compares the offline export root with a new source by PATH
// TEXT only. The same folder spelled another way - here through a linked ancestor (Windows: a junction ancestor, a subst
// drive, an 8.3 short name) - passes, although add() otherwise compares by identity along the ancestor chains precisely
// to catch such aliases (DisjointnessSeesThroughLinkedAncestors). The export root's folder is still present (its volume
// is only unsupported/not provable), so its identity chain could have been compared. Result: R11-E's lock-out again.
TEST (ReviewR12, SourceAddedAroundAnUnavailableExportRootThroughAnAliasLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r12-e"));
    fsys::create_directories (base / "Media" / "Out"); writeFile (base / "Media" / "kit" / "a.wav", "RIFF....");
    fsys::create_directory_symlink (base, base / "alias");                     // base/alias/Media is base/Media
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Media" / "Out")).ok);
        const auto s = m.addSource (s8 (base / "alias" / "Media"));
        sldt::note ("control_add_around_available_export_via_alias", s.ok ? "ok" : s.error);
        CHECK (! s.ok);                                                          // control: identity comparison refuses it
    }
    std::string added;
    {
        fs::testVolumeName = [] (const std::string& p) { return p.find ("Out") != std::string::npos ? std::string ("exfat") : std::string ("local"); };
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        fs::testVolumeName = nullptr;
        CHECK (opened);
        const auto plain = m.addSource (s8 (base / "Media"));
        sldt::note ("add_around_unavailable_export_plain_path", plain.ok ? "ok" : plain.error);   // R11-05: refused
        const auto s = m.addSource (s8 (base / "alias" / "Media"));
        added = s.ok ? "ok" : s.error + " " + s.detail;
    }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("add_around_unavailable_export_via_alias", added);
    sldt::note ("next_start", opened ? std::string ("ok") : err);
    CHECK (added != "ok" || opened);
}
#endif

#if defined(__linux__)
// R12-A (regression of b7d182e): R11-05 now registers an export root that is not usable at start OFFLINE. Offline
// identities are part of the protection set (RootRegistry::isProtected, revalidate's "writable root inside an offline
// root" rule). Writable roots may legitimately nest (add() only checks writable vs read-only), so when an export root
// that CONTAINS the assets folder becomes not provable (here: something mounted below it, R10-01), the still-usable
// assets root now lies "inside an offline root": revalidate fails and the WHOLE library refuses to start. At f77fd36
// the same library started with only the export root unavailable (R10-03's stated behaviour: "the app still starts").
TEST (ReviewR12, AssetsInsideAnExportRootThatBecameUnprovableLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r12-a"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "Out" / "Assets"); fsys::create_directories (base / "Out" / "usb");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        CHECK (m.addExport (s8 (base / "Out")).ok);
        const auto a = m.setAssets (s8 (base / "Out" / "Assets"));
        sldt::note ("assets_inside_export_accepted", a.ok ? "yes" : a.error + " " + a.detail);
        CHECK (a.ok);
    }
    {   // control: the library opens normally
        app::AppModel m; std::string err; const bool ok = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        sldt::note ("control_open", ok ? std::string ("ok") : err);
        CHECK (ok);
    }
    const int rc = inMountNs ([&]
    {   // a USB stick (here: tmpfs) mounted in a sub-folder of the export root makes that root not provable (R10-01)
        if (::mount ("tmpfs", s8 (base / "Out" / "usb").c_str(), "tmpfs", 0, "size=1m") != 0) return 93;
        auto* m = new app::AppModel; std::string err;
        const bool ok = m->open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        std::string states; if (ok) for (auto& r : m->roots()) states += r.kind + "=" + r.state + "; ";
        note12 (base / "child.txt", std::string ("open=") + (ok ? "ok | " + states : "refused: " + err));
        return ok ? 0 : 1;
    });
    if (rc < 0) { sldt::skip ("no mount namespace"); return; }
    sldt::note ("open_with_export_unprovable", "child exit=" + std::to_string (rc) + " " + fileText12 (base / "child.txt"));
    CHECK_EQ (rc, 0);   // the library opens; only the export root is unavailable
}

// R12-C: R11-01's diagnostic of a data folder the app will not open (not provable) reports it "healthy", exits 0 (Main:
// `return d.healthy ? 0 : 1`) and ends its advice with "Both stores are readable and consistent. Nothing needs to be
// done." - right after saying the app will not open the folder and the owner must copy it. The verdict and the advice
// contradict each other; a script or owner reading the state/exit code is told all is well.
TEST (ReviewR12, DiagnoseOfAFolderTheAppRefusesSaysNothingNeedsToBeDone)
{
    const auto base = fsys::path (sldt::tempDir ("r12-c"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    fsys::create_directories (base / "Data" / "usb");
    const int rc = inMountNs ([&]
    {
        if (::mount ("tmpfs", s8 (base / "Data" / "usb").c_str(), "tmpfs", 0, "size=1m") != 0) return 93;
        auto* m = new app::AppModel; std::string err;
        const bool opened = m->open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        delete m;
        const auto d = app::diagnose (s8 (base / "Data"));
        mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
        const auto adv = advice12 (d);
        note12 (base / "child.txt", std::string ("app_open=") + (opened ? "ok" : "refused") + " | state=" + rep.get ("state").s + " healthy="
                                    + (d.healthy ? "true" : "false") + " | advice: " + adv);
        const bool contradictory = ! opened && (d.healthy || adv.find ("Nothing needs to be done") != std::string::npos);
        return contradictory ? 1 : 0;
    });
    if (rc < 0) { sldt::skip ("no mount namespace"); return; }
    sldt::note ("diagnose_of_refused_folder", "child exit=" + std::to_string (rc) + " " + fileText12 (base / "child.txt"));
    CHECK_EQ (rc, 0);
}

// R12-D: R11-04 proves the PARENT of a new data folder with identityChainProven, which on Linux also refuses any mount
// anywhere BELOW that parent (R10-01's rule for a writable root). The new folder itself would contain no mount, but a
// mount in an unrelated sibling folder makes the open fail with "location_not_provable ... Choose a data folder on an
// ordinary local disk" - wrong advice: it IS an ordinary local disk. (Same over-refusal for --recover's target parent.)
TEST (ReviewR12, NewDataFolderIsRefusedBecauseOfAMountInAnUnrelatedSibling)
{
    const auto base = fsys::path (sldt::tempDir ("r12-d"));
    fsys::create_directories (base / "Parent" / "sibling-mount");
    const int rc = inMountNs ([&]
    {
        if (::mount ("tmpfs", s8 (base / "Parent" / "sibling-mount").c_str(), "tmpfs", 0, "size=1m") != 0) return 93;
        auto* m = new app::AppModel; std::string err;
        const bool ok = m->open (s8 (base / "Parent" / "NewData"), SLD_TEST_WORKER_EXE, err);
        // control: the same folder, created by hand, is accepted as a data root (no mount below IT)
        std::error_code ec; fsys::create_directories (base / "Parent" / "Made");
        fs::RootRegistry r; const auto a = r.add ("data", s8 (base / "Parent" / "Made"), fs::RootKind::Data);
        note12 (base / "child.txt", std::string ("open_new=") + (ok ? "ok" : "refused: " + err) + " | existing_sibling_folder_as_data_root=" + (a.ok ? "ok" : a.error));
        return ok ? 0 : 1;
    });
    if (rc < 0) { sldt::skip ("no mount namespace"); return; }
    sldt::note ("new_data_folder", "child exit=" + std::to_string (rc) + " " + fileText12 (base / "child.txt"));
    CHECK_EQ (rc, 0);
}
#endif
