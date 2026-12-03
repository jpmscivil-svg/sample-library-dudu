// Adversarial review R11 (of f77fd36): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "util/MiniJson.h"
#include "sd/Sha256.h"
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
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
std::string fileText11 (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
std::string adviceText (const app::Diagnosis& d) { std::string a; for (auto& x : d.advice) a += x + " | "; return a; }
#ifndef _WIN32
std::string sh11 (const std::string& cmd)
{
    std::string out; std::FILE* p = ::popen (cmd.c_str(), "r"); if (! p) return out;
    char b[512]; while (std::fgets (b, sizeof b, p)) out += b; ::pclose (p);
    while (! out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}
void note11 (const fsys::path& f, const std::string& s) { std::ofstream (f, std::ios::binary) << s; }
#endif
} // namespace

// R11-B: f77fd36 inserted the "next backup" advice (R10-06) between `if (restore newest)` and its `else if (no verified
// backup)`. The else now binds to the NEW condition, so with exactly ONE verified backup (the usual case) the advice says
// "restore <backup>" AND "No verified backup that this version can restore was found. Keep this folder as it is and ask
// for help" - contradictory guidance in the recovery path.
TEST (ReviewR11, DiagnoseWithOneVerifiedBackupAlsoSaysNoVerifiedBackupWasFound)
{
    const auto base = fsys::path (sldt::tempDir ("r11-b"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; CHECK (! m.backup (be).empty());
    }
    std::ofstream (base / "Data" / "userdata.sqlite", std::ios::binary | std::ios::trunc);      // the store is lost
    const auto d = app::diagnose (s8 (base / "Data"));
    const auto adv = adviceText (d);
    sldt::note ("advice", adv);
    CHECK (adv.find ("--recover \"") != std::string::npos);                     // the one verified backup is named ...
    CHECK (adv.find ("No verified backup") == std::string::npos);               // ... and NOT also declared absent
}

#if defined(__linux__) && ! defined(_WIN32)
// R11-A: R10-07 "registered read-only" registers the data folder as a SOURCE root, but Db::openSnapshot (validatedDbPath)
// refuses any root that is not RootKind::Data ("db_outside_data_root"). So for a data folder that is only "not provable"
// (its stores intact) the diagnostic reports both stores UNREADABLE, the state "user_data_needs_attention", and advises
// restoring the newest backup into a new folder - which drops every change made since that backup (R8-05: with intact
// user data a restore must NOT be advised). The commit's claim "reports the stores ... of a data folder the app will not
// open" is false.
TEST (ReviewR11, DiagnoseCallsTheIntactStoresOfANotProvableDataFolderUnreadable)
{
    const auto base = fsys::path (sldt::tempDir ("r11-a"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Elsewhere"); fsys::create_directories (base / "DMnt");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    const auto img = base / "Elsewhere" / "data.img";
    if (std::system (("truncate -s 32M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; CHECK (! m.backup (be).empty());
        CHECK (m.userData().db().run ("INSERT INTO tags (id, name) VALUES (1, 'made-after-the-backup')", {}).ok);   // newer than the backup
    }
    {   // control: the same folder at an ordinary location is healthy
        const auto c = app::diagnose (s8 (base / "Data"));
        sldt::note ("control", std::string (c.healthy ? "healthy" : "NOT healthy") + " | " + adviceText (c).substr (0, 200));
        CHECK (c.healthy);
    }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        const std::string loopDev = sh11 ("losetup -f --show '" + s8 (img) + "' 2>/dev/null");
        if (loopDev.empty()) ::_exit (93);
        if (::mount (loopDev.c_str(), s8 (base / "DMnt").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        std::system (("cp -a '" + s8 (base / "Data") + "' '" + s8 (base / "DMnt" / "Data") + "'").c_str());
        const auto d = app::diagnose (s8 (base / "DMnt" / "Data"));
        ::umount (s8 (base / "DMnt").c_str());
        std::system (("losetup -d " + loopDev).c_str());
        mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
        const auto& ud = rep.get ("userdata");
        const std::string st = ud.get ("state").s, det = ud.get ("detail").s, overall = rep.get ("state").s;
        note11 (base / "child.txt", "userdata.state=" + st + " detail=" + det + " | index.state=" + rep.get ("index").get ("state").s + " " + rep.get ("index").get ("detail").s
                                    + " | overall=" + overall + " | advice: " + adviceText (d));
        ::_exit (st == "ok" && overall != "user_data_needs_attention" && adviceText (d).find ("restored from the newest verified backup") == std::string::npos ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here"); return; }
    sldt::note ("diagnose_on_image", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText11 (base / "child.txt"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);   // intact stores are reported intact; no restore (that loses the newer tag) is advised
}

// R11-C: AppModel::open creates a missing data folder (fsys::create_directory) BEFORE reg_.add proves its location. On a
// detectably file-backed volume (a loop image - the Windows equivalent is a VHD/VHDX, also "known") the folder is written
// INTO THE IMAGE FILE first, then the open is refused with R10-03's new message "... Nothing was changed. ..." - and the
// folder stays. R7-01 established for recover that nothing is created before the location is proven; open does not.
// (If the image file lives inside a sample library, the library's file has been modified.)
TEST (ReviewR11, OpenOnANotProvableLocationCreatesTheDataFolderThenSaysNothingWasChanged)
{
    const auto base = fsys::path (sldt::tempDir ("r11-c"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Mnt");
    const auto img = base / "Lib" / "kit-library.img";                         // an image file inside a sample library
    if (std::system (("truncate -s 32M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        const std::string loopDev = sh11 ("losetup -f --show '" + s8 (img) + "' 2>/dev/null");
        if (loopDev.empty()) ::_exit (93);
        if (::mount (loopDev.c_str(), s8 (base / "Mnt").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        std::error_code ec;
        const bool before = fsys::exists (base / "Mnt" / "NewData", ec);
        auto* m = new app::AppModel; std::string err;
        const bool ok = m->open (s8 (base / "Mnt" / "NewData"), SLD_TEST_WORKER_EXE, err);
        const bool after = fsys::exists (base / "Mnt" / "NewData", ec);
        ::umount (s8 (base / "Mnt").c_str());
        std::system (("losetup -d " + loopDev).c_str());
        note11 (base / "child.txt", std::string ("open=") + (ok ? "ok" : "refused: " + err) + " | folder on the image before=" + (before ? "yes" : "no") + " after=" + (after ? "yes" : "no"));
        const bool claimsNothing = err.find ("Nothing was changed") != std::string::npos;
        ::_exit (! ok && after && claimsNothing ? 1 : 0);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here"); return; }
    sldt::note ("open_on_image", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText11 (base / "child.txt"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);   // refused with nothing created on the image (or not claiming "Nothing was changed")
}
#endif

// R11-E: a saved export root that is unavailable at start (R1-14/R10-03: unsupported volume, location_not_provable) is
// not registered at all - not even as an offline identity - so during that session a SOURCE can be added inside it
// (normally refused as not_disjoint). At the next start where the export root is usable again, the saved source
// overlaps it and the whole library refuses to start ("protection unresolved"); there is no in-app way to remove a root.
TEST (ReviewR11, SourceAddedInsideAnUnavailableExportRootLocksTheLibraryOut)
{
    const auto base = fsys::path (sldt::tempDir ("r11-e"));
    fsys::create_directories (base / "Out" / "Lib"); writeFile (base / "Out" / "Lib" / "a.wav", "RIFF....");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addExport (s8 (base / "Out")).ok);
        const auto s = m.addSource (s8 (base / "Out" / "Lib"));
        sldt::note ("add_inside_available_export", s.ok ? "ok" : s.error);
        CHECK (! s.ok);                                                         // control: refused while the export root is registered
    }
    std::string addedWhileUnavailable;
    {
        // (adapted, disclosed: the Windows volume names, as in test_n19 - "local" refuses the data folder itself on Windows)
#ifdef _WIN32
        fs::testVolumeName = [] (const std::string& p) { return p.find ("Out") != std::string::npos ? std::string ("exFAT") : std::string ("NTFS"); };
#else
        fs::testVolumeName = [] (const std::string& p) { return p.find ("Out") != std::string::npos ? std::string ("exfat") : std::string ("local"); };
#endif
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        fs::testVolumeName = nullptr;
        if (! opened) sldt::note ("open_while_unavailable", err);
        CHECK (opened);
        const auto s = m.addSource (s8 (base / "Out" / "Lib"));
        addedWhileUnavailable = s.ok ? "ok" : s.error + " " + s.detail;
    }
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("add_inside_unavailable_export", addedWhileUnavailable);
    sldt::note ("next_start", opened ? std::string ("ok") : err);
    CHECK (addedWhileUnavailable != "ok" || opened);                            // either refused then, or the library still opens
}
