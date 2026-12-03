// Adversarial review R10 (of c023ec3): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "util/MiniJson.h"
#include "sd/Sha256.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <malloc.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string fileText10 (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
std::string oneLine (std::string s) { for (auto& c : s) if (c == '\n' || c == '\r') c = ' '; return s; }
#ifndef _WIN32
std::string sh (const std::string& cmd)
{
    std::string out; std::FILE* p = ::popen (cmd.c_str(), "r"); if (! p) return out;
    char b[512]; while (std::fgets (b, sizeof b, p)) out += b; ::pclose (p);
    while (! out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}
void childNote (const fsys::path& f, const std::string& s) { std::ofstream (f, std::ios::binary) << s; }
long long statusKb10 (const char* key)
{
    std::ifstream f ("/proc/self/status"); std::string line; const std::string k (key);
    while (std::getline (f, line)) if (line.rfind (k, 0) == 0) return std::stoll (line.substr (k.size()));
    return -1;
}
#endif

struct RW10 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW10 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64, {} }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    std::string offerList()
    {
        std::vector<store::Row> pay; ud.db().query ("SELECT id, location, reason, payload FROM reattach_offers ORDER BY id", {}, pay);
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]).substr (0, 24) + "=" + std::get<std::string> (p[3]) + " ";
        return s.empty() ? "(none)" : s;
    }
    std::vector<std::string> payloadsAt (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT payload FROM reattach_offers WHERE location = ? ORDER BY id", { loc }, r);
        std::vector<std::string> o; for (auto& x : r) o.push_back (std::get<std::string> (x[0])); return o;
    }
};
} // namespace

#if defined(__linux__)
// R10-A: R9-01 proves only the mounts crossed by the writable root's OWN path. Mounts BELOW a writable root are never
// examined - not at registration and not when SafeWriter descends (openParentP crosses mount points; protectedCheck only
// compares a folder with the source ROOT identity). A loop-mounted image file of a source, mounted at a folder inside the
// export root, receives the export: the write lands in a file of the source. Loop is a detected kind (R8-02/R9-02).
TEST (ReviewR10, LoopImageOfASourceMountedBelowTheExportRootReceivesTheExport)
{
    const auto base = fsys::path (sldt::tempDir ("r10-a"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Exp" / "Disk");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    const auto img = base / "Lib" / "disk.img";
    if (std::system (("truncate -s 16M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        const std::string loopDev = sh ("losetup -f --show '" + s8 (img) + "' 2>/dev/null");
        if (loopDev.empty()) ::_exit (93);
        if (::mount (loopDev.c_str(), s8 (base / "Exp" / "Disk").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        fs::RootRegistry reg;
        const auto s = reg.add ("src", s8 (base / "Lib"), fs::RootKind::Source);
        const auto e = reg.add ("exp", s8 (base / "Exp"), fs::RootKind::Export);
        std::string w = "(not attempted)";
        if (s.ok && e.ok)
        {
            fs::SafeWriter sw (reg);
            const std::string body = "{\"kit\":\"exported\"}";
            const auto r = sw.createNew ("exp", "Disk/MyKit.dudukit", std::vector<std::uint8_t> (body.begin(), body.end()));
            w = r.status.ok ? "written" : r.status.error + " " + r.status.detail;
        }
        ::umount (s8 (base / "Exp" / "Disk").c_str());
        std::system (("losetup -d " + loopDev).c_str());
        childNote (base / "child.txt", "loop=" + loopDev + "; source add=" + (s.ok ? std::string ("ok") : s.error) + "; export root " + s8 (base / "Exp")
                                       + ": " + (e.ok ? std::string ("ACCEPTED") : "refused " + e.error) + "; createNew Disk/MyKit.dudukit: " + w);
        ::_exit (w == "written" ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here"); return; }
    const auto inImage = oneLine (sh ("debugfs -R 'ls -l /' '" + s8 (img) + "' 2>/dev/null"));
    sldt::note ("export_below_root", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText10 (base / "child.txt")
                                     + " ; debugfs ls / of Lib/disk.img (a file of the source): " + inImage.substr (0, 400));
    CHECK (inImage.find ("MyKit.dudukit") == std::string::npos);                 // nothing written into a file of the source
}

// R10-A2: the same without any image - R9-F's bind mount of a source sub-folder, placed one level BELOW the export
// root instead of AS the export root. The source lives on another file system (here a tmpfs; on a real machine a
// second disk), so the R6-03 "device mounted once" rule never sees it: only mounts crossed by the export root's own path
// are examined. The export lands in the source.
TEST (ReviewR10, BindMountOfASourceFolderBelowTheExportRootReceivesTheExport)
{
    const auto base = fsys::path (sldt::tempDir ("r10-a2"));
    fsys::create_directories (base / "Disk2"); fsys::create_directories (base / "Exp" / "Inner");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        if (::mount ("tmpfs", s8 (base / "Disk2").c_str(), "tmpfs", 0, "size=8m") != 0) ::_exit (93);   // the source's disk
        fsys::create_directories (base / "Disk2" / "Lib" / "Sub");
        writeFile (base / "Disk2" / "Lib" / "Sub" / "a.wav", "RIFF....");
        if (::mount (s8 (base / "Disk2" / "Lib" / "Sub").c_str(), s8 (base / "Exp" / "Inner").c_str(), nullptr, MS_BIND, nullptr) != 0) ::_exit (93);
        fs::RootRegistry reg;
        const auto s = reg.add ("src", s8 (base / "Disk2" / "Lib"), fs::RootKind::Source);
        const auto e = reg.add ("exp", s8 (base / "Exp"), fs::RootKind::Export);
        std::string w = "(not attempted)";
        if (s.ok && e.ok)
        {
            fs::SafeWriter sw (reg);
            const std::string body = "{\"kit\":\"exported\"}";
            const auto r = sw.createNew ("exp", "Inner/MyKit.dudukit", std::vector<std::uint8_t> (body.begin(), body.end()));
            w = r.status.ok ? "written" : r.status.error + " " + r.status.detail;
        }
        std::error_code ec;
        const bool inSource = fsys::exists (base / "Disk2" / "Lib" / "Sub" / "MyKit.dudukit", ec);
        std::string lib; for (auto& x : fsys::directory_iterator (base / "Disk2" / "Lib" / "Sub", ec)) lib += s8 (x.path().filename()) + " ";
        ::umount (s8 (base / "Exp" / "Inner").c_str()); ::umount (s8 (base / "Disk2").c_str());
        childNote (base / "child.txt", "source add=" + (s.ok ? std::string ("ok") : s.error) + "; export root: " + (e.ok ? std::string ("ACCEPTED") : "refused " + e.error)
                                       + "; createNew Inner/MyKit.dudukit: " + w + "; source folder Lib/Sub now holds: " + lib);
        ::_exit (inSource ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot mount here"); return; }
    sldt::note ("export_into_bind_below_root", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText10 (base / "child.txt"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);                            // nothing written into the source
}

// R10-B: R9-02 judges a mount by its DEVICE NUMBER and declares major 0 "no block device (tmpfs, ramfs)". btrfs - on the
// allow-list - ALWAYS shows an anonymous device number (0:NN) in mountinfo, whatever it sits on. So btrfs on a loop
// device reached under another name (R9-D's alias), or on device-mapper over a loop (LUKS image, dm-linear) - shown with
// source /dev/mapper/... - is never looked up in sysfs and passes as provable. This test mounts a real image file of the
// source through a device-node alias (as R9-D) and presents its mountinfo line exactly as the kernel shows a btrfs mount
// (anonymous device, type btrfs) by overlaying /proc/self/mountinfo in a private namespace (no mkfs.btrfs on this host).
// Everything else (loop device, image inside the source, the write) is real.
TEST (ReviewR10, BtrfsStyleAnonymousDeviceNumberOnAnImageInsideTheSourceIsProven)
{
    const auto base = fsys::path (sldt::tempDir ("r10-b"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Mnt");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    const auto img = base / "Lib" / "disk.img";
    if (std::system (("truncate -s 16M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        const std::string loopDev = sh ("losetup -f --show '" + s8 (img) + "' 2>/dev/null");
        if (loopDev.empty()) ::_exit (93);
        struct stat ls {}; if (::stat (loopDev.c_str(), &ls) != 0) ::_exit (93);
        const auto alias = s8 (base / "sample-disk");
        if (::mknod (alias.c_str(), S_IFBLK | 0600, ls.st_rdev) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        if (::mount (alias.c_str(), s8 (base / "Mnt").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        // the mountinfo line as a btrfs mount of the same device shows it: field 3 = anonymous 0:NN, type btrfs
        std::string fake, rewritten; const std::string mnt = s8 (base / "Mnt");
        {
            std::ifstream f ("/proc/self/mountinfo"); std::string l;
            while (std::getline (f, l))
            {
                std::istringstream is (l); std::string a, b, dev, root, mp; is >> a >> b >> dev >> root >> mp;
                if (mp == mnt)
                {
                    l.replace (l.find (" " + dev + " "), dev.size() + 2, " 0:777 ");
                    if (auto t = l.find (" - ext4 "); t != std::string::npos) l.replace (t, 8, " - btrfs ");
                    rewritten = l;
                }
                fake += l + "\n";
            }
        }
        childNote (base / "fakemi", fake);
        if (rewritten.empty() || ::mount (s8 (base / "fakemi").c_str(), "/proc/self/mountinfo", nullptr, MS_BIND, nullptr) != 0)
        { ::umount (mnt.c_str()); std::system (("losetup -d " + loopDev).c_str()); ::_exit (94); }
        const bool proven = fs::identityChainProven (mnt);
        fs::RootRegistry reg;
        const auto s = reg.add ("src", s8 (base / "Lib"), fs::RootKind::Source);
        const auto e = reg.add ("exp", mnt, fs::RootKind::Export);
        std::string w = "(not attempted)";
        if (s.ok && e.ok)
        {
            fs::SafeWriter sw (reg);
            const std::string body = "{\"kit\":\"exported\"}";
            const auto r = sw.createNew ("exp", "MyKit.dudukit", std::vector<std::uint8_t> (body.begin(), body.end()));
            w = r.status.ok ? "written" : r.status.error;
        }
        ::umount ("/proc/self/mountinfo");
        ::umount (mnt.c_str());
        std::system (("losetup -d " + loopDev).c_str());
        childNote (base / "child.txt", "loop=" + loopDev + " (dev " + std::to_string (major (ls.st_rdev)) + ":" + std::to_string (minor (ls.st_rdev)) + ") chainProven="
                                       + (proven ? "1" : "0") + "; export root: " + (e.ok ? std::string ("ACCEPTED") : "refused " + e.error) + "; createNew: " + w
                                       + "; mountinfo line as presented: " + rewritten);
        ::_exit (w == "written" ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 94) { sldt::skip ("cannot loop-mount / overlay mountinfo here (exit " + std::to_string (WEXITSTATUS (st)) + ")"); return; }
    const auto inImage = oneLine (sh ("debugfs -R 'ls -l /' '" + s8 (img) + "' 2>/dev/null"));
    sldt::note ("btrfs_style_mount", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText10 (base / "child.txt")
                                     + " ; debugfs ls / of Lib/disk.img: " + inImage.substr (0, 300));
    CHECK (inImage.find ("MyKit.dudukit") == std::string::npos);
}

// R10-C: R1-14 established that a saved export/assets folder on a volume that is no longer supported is "unavailable -
// never written - and the app still starts". R9-01's new refusal ("location_not_provable") is not in that list: a saved
// export root that is no longer provable makes AppModel::open fail closed ("protection unresolved for saved export root")
// - the whole library cannot be opened because of an EXPORT folder. Upgrade scenario: d530e3e accepted an export root on
// an image file mounted from OUTSIDE every source (the owner's exports drive is an image); after c023ec3 the app does not
// start. (On Windows the same follows from any refused bus type, e.g. a VHDX exports drive, or a failed bus-type query.)
TEST (ReviewR10, SavedExportRootThatIsNoLongerProvableStopsTheWholeLibrary)
{
    const auto base = fsys::path (sldt::tempDir ("r10-c"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Elsewhere"); fsys::create_directories (base / "ExpMnt");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    const auto img = base / "Elsewhere" / "exports.img";                        // not inside any source
    if (std::system (("truncate -s 16M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
    }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        const std::string loopDev = sh ("losetup -f --show '" + s8 (img) + "' 2>/dev/null");
        if (loopDev.empty()) ::_exit (93);
        if (::mount (loopDev.c_str(), s8 (base / "ExpMnt").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        // the export root as the previous version (d530e3e: writable roots not location-proven) saved it
        struct stat es {}; ::stat (s8 (base / "ExpMnt").c_str(), &es);
        {
            fs::RootRegistry r; if (! r.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) ::_exit (95);
            store::UserData u; if (! u.open (r, "data").ok) ::_exit (95);
            if (! u.db().run ("INSERT INTO roots (id, path, kind, added_at, fs_volume, fs_id_hi, fs_id_lo) VALUES ('exp-1', ?, 'export', 2, ?, 0, ?)",
                              { s8 (base / "ExpMnt"), (std::int64_t) es.st_dev, (std::int64_t) es.st_ino }).ok) ::_exit (95);
        }
        auto* m = new app::AppModel;                                            // never destroyed (forked child)
        std::string err; const bool ok = m->open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
        std::string roots; if (ok) for (auto& r : m->roots()) roots += r.id + "/" + r.kind + "/" + r.state + " ";
        ::umount (s8 (base / "ExpMnt").c_str());
        std::system (("losetup -d " + loopDev).c_str());
        childNote (base / "child.txt", std::string ("open=") + (ok ? "ok" : "REFUSED") + " error=" + err + " roots=" + roots);
        ::_exit (ok ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here"); return; }
    sldt::note ("reopen", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText10 (base / "child.txt"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);                            // the library opens; the export root is unavailable
}

// R10-D: the diagnostic is read-only, yet it now refuses to look at a data folder that is not "provable" (it registers it
// as a writable Data root, which R9-01 subjects to the location proof): no store state, no backups, no restore advice.
// An existing library whose data folder the new rule refuses (same upgrade scenario as R10-C, here the DATA folder on the
// image) can therefore neither start nor be diagnosed - the owner is not even told which backup to restore elsewhere.
TEST (ReviewR10, DiagnoseOfANoLongerProvableDataFolderReportsNoBackups)
{
    const auto base = fsys::path (sldt::tempDir ("r10-d"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Elsewhere"); fsys::create_directories (base / "DMnt");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    const auto img = base / "Elsewhere" / "data.img";
    if (std::system (("truncate -s 32M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    {   // a library made by the previous version (its data folder is copied onto the image below)
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; CHECK (! m.backup (be).empty());
    }
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        const std::string loopDev = sh ("losetup -f --show '" + s8 (img) + "' 2>/dev/null");
        if (loopDev.empty()) ::_exit (93);
        if (::mount (loopDev.c_str(), s8 (base / "DMnt").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        std::system (("cp -a '" + s8 (base / "Data") + "' '" + s8 (base / "DMnt" / "Data") + "'").c_str());
        const auto d = app::diagnose (s8 (base / "DMnt" / "Data"));
        auto* m = new app::AppModel; std::string err; const bool ok = m->open (s8 (base / "DMnt" / "Data"), SLD_TEST_WORKER_EXE, err);
        ::umount (s8 (base / "DMnt").c_str());
        std::system (("losetup -d " + loopDev).c_str());
        std::string adv; for (auto& a : d.advice) adv += a + " | ";
        childNote (base / "child.txt", "open=" + std::string (ok ? "ok" : "refused: " + err) + " || diagnose json: " + d.json.substr (0, 600) + " || advice: " + adv);
        ::_exit (d.json.find ("\"backups\":[") != std::string::npos ? 0 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here"); return; }
    sldt::note ("diagnose", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + fileText10 (base / "child.txt"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);                            // the read-only diagnostic still reports the backups
}
#endif

// R10-E: R9-06 dropped duplicate-key detection from validate-only. The diagnostic still calls such a backup "verified"
// and its advice names it as THE backup to restore (the older backup that would restore is not mentioned); recover of
// the named backup then fails ("backup_rejected") after creating the folder. restore_check_covers states the gap, but
// the advice acts on it. (The R8 reviewer's requirement: "the diagnostic never calls verified (and advises) a backup the
// restore refuses".)
TEST (ReviewR10, DiagnoseAdvisesRestoringABackupWithDuplicateKeysThatRecoverRefuses)
{
    const auto base = fsys::path (sldt::tempDir ("r10-e"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string older;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        CHECK (m.userData().db().run ("INSERT INTO tags (id, name) VALUES (1, 'x'), (2, 'y')", {}).ok);
        std::string be; older = m.backup (be); CHECK (! older.empty());
    }
    std::string json = fileText10 (base / "Data" / older);
    {   // a newer backup: same content, but tag 2 carries id 1 (manifest recomputed the way the exporter does)
        const auto r = json.find ("[2,\"y\"]"); CHECK (r != std::string::npos); if (r == std::string::npos) return;
        json.replace (r, 7, "[1,\"y\"]");
        mj::Value v; std::string e; CHECK (mj::parse (json, v, e));
        mj::Value mf = mj::Value::object();
        for (auto& kv : v.get ("tables").o) { const auto t = mj::write (kv.second); sd::Sha256 h; h.update ((const unsigned char*) t.data(), t.size()); mf.set (kv.first, mj::Value::string (h.finishHex())); }
        for (auto& kv : v.o) if (kv.first == "manifest") kv.second = mf;
        json = mj::write (v);
    }
    const auto newer = base / "Data" / "backups" / "userdata-29991231T235959Z.json";
    { std::ofstream (newer, std::ios::binary) << json; }
    std::ofstream (base / "Data" / "userdata.sqlite", std::ios::binary | std::ios::trunc);      // the authority is lost
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " | ";
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    std::string verdicts; for (auto& b : rep.get ("backups").a) verdicts += fsys::path (b.get ("file").s).filename().string() + "=" + b.get ("restore_check").s + "; ";
    // the backup the advice names
    std::string named; { const auto q = adv.find ("--recover \""); if (q != std::string::npos) { const auto e2 = adv.find ('"', q + 11); named = adv.substr (q + 11, e2 - q - 11); } }
    app::RecoverResult r;
    if (! named.empty()) r = app::recoverInto (named, s8 (base / "Restored"));
    sldt::note ("diagnose", "verdicts: " + verdicts + " | named: " + fsys::path (named).filename().string() + " | advice: " + adv.substr (0, 400));
    sldt::note ("recover_of_named", named.empty() ? std::string ("(none named)") : (r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 160)));
    CHECK (! named.empty());
    CHECK (r.ok);                                                               // the backup the advice names can be restored
}

#if defined(__linux__) && ! defined(_WIN32)
// R10-F: R9-06 removed the per-row key hashes but validate-only still keeps, per REFERENCED parent table (tags.id,
// collections.id), every value as a std::string in a std::set (parentHas) - about 80 bytes per row against ~21 bytes of
// backup text per tag row. A tag-heavy valid backup below the 448 MiB limit then needs several times its size: the
// diagnostic/recover pre-check exceeds the 800 MB budget long before the limit. Release only; size from SLD_R10_TAGS
// (default 4,000,000; the observed ratio is extrapolated to the limit).
TEST (ReviewR10, ValidateOnlyOfATagHeavyBackupStaysWithinTheBudgetRatio)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("Release measurement"); return;
#endif
    long long tags = 4'000'000; if (const char* e = std::getenv ("SLD_R10_TAGS")) tags = std::atoll (e);
    const auto base = fsys::path (sldt::tempDir ("r10-f"));
    fsys::create_directories (base / "A"); fsys::create_directories (base / "D" / "backups");
    std::size_t bytes = 0;
    {
        fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
        std::string json;
        {
            store::UserData a; CHECK (a.open (reg, "a").ok);
            CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < " + std::to_string (tags) + ")"
                                " INSERT INTO tags (id, name) SELECT i, 't' || i FROM n; COMMIT;").ok);
            CHECK (a.exportJson (json).ok);
        }
        { std::ofstream f (base / "D" / "backups" / "userdata-20261203T000000Z.json", std::ios::binary); f << json; }
        bytes = json.size();
        std::string().swap (json);
        ::malloc_trim (0);
    }
    int pfd[2]; CHECK (::pipe (pfd) == 0);
    const auto t0 = std::chrono::steady_clock::now();
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close (pfd[0]);
        ::malloc_trim (0);
        if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
        const long long s0 = statusKb10 ("VmRSS:");
        const auto d = app::diagnose (s8 (base / "D"), 1);
        const bool good = d.json.find ("\"restore_check\":\"verified\"") != std::string::npos;
        const long long hw = statusKb10 ("VmHWM:");
        char buf[128]; const int k = std::snprintf (buf, sizeof buf, "%d %lld %lld", good ? 1 : 0, s0, hw);
        ssize_t ig = ::write (pfd[1], buf, (size_t) k); (void) ig;
        ::_exit (0);
    }
    ::close (pfd[1]);
    char buf[128] = {}; ssize_t rn = ::read (pfd[0], buf, sizeof buf - 1); (void) rn; ::close (pfd[0]);
    int st = 0; ::waitpid (pid, &st, 0);
    const auto secs = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
    int ok = 0; long long s0 = 0, hw = 0; std::sscanf (buf, "%d %lld %lld", &ok, &s0, &hw);
    const double peakMB = (double) (hw - s0) / 1024.0, mb = (double) bytes / 1048576.0;
    const double limitMiB = (double) (store::RestoreLimits {}.maxBytes >> 20);
    sldt::note ("validate_peak", std::to_string (tags) + " tags: backup " + std::to_string ((long long) mb) + " MiB, verified=" + (ok ? "yes" : "no")
                                 + "; start " + std::to_string (s0 / 1024) + " MB, VmHWM " + std::to_string (hw / 1024) + " MB (+" + std::to_string ((long long) peakMB)
                                 + " MB = " + std::to_string (peakMB / mb).substr (0, 4) + "x the backup); at the " + std::to_string ((long long) limitMiB)
                                 + " MiB limit: ~" + std::to_string ((long long) (peakMB / mb * limitMiB)) + " MB (budget 800 MB); " + std::to_string ((int) secs) + " s");
    CHECK (ok == 1);
    CHECK (bytes < store::RestoreLimits {}.maxBytes);
    CHECK (peakMB / mb * limitMiB < 800.0);                                     // a valid backup at the limit fits the budget
    CHECK (hw / 1024 < 800);
}
#endif

// R10-G: R9-04 "pending offers follow the file they are meant for" relocates offers move by move against the LIVE table,
// matching by content only. With two identical files (duplicates - common in sample libraries) whose names are swapped,
// the first move carries the other item's offers along and the second carries all of them back: every uncertain offer
// ends at ONE location, so one of the two moved items can no longer receive its own uncertain data (R9-A's requirement),
// although the scanner's move events say exactly which file went where. (Not the disclosed R9-10 stale-check limit: the
// offers are moved AWAY from the file they were made for.)
TEST (ReviewR10, SwappedDuplicatesLoseTheirUncertainOffersToOneLocation)
{
    RW10 W ("r10-g");
    writeFile (W.base / "Src" / "a.wav", "SAME-TAKE-CONTENT");
    writeFile (W.base / "Src" / "b.wav", "SAME-TAKE-CONTENT");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'kick-a'), (2, 'kick-b')", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();                                     // checked
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav'), (2, 'location', 'src:b.wav')", {}).ok);
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "t.tmp");          // swap the two names
    fsys::rename (W.base / "Src" / "b.wav", W.base / "Src" / "a.wav");
    fsys::rename (W.base / "Src" / "t.tmp", W.base / "Src" / "b.wav");
    CHECK (W.scan().completed); const auto f = W.follow();
    const auto atA = W.payloadsAt ("src:a.wav"), atB = W.payloadsAt ("src:b.wav");
    auto carries = [] (const std::vector<std::string>& v, const char* tag) { for (auto& p : v) if (p.find (tag) != std::string::npos) return true; return false; };
    sldt::note ("offers", "moved=" + std::to_string (f.moved) + " offers=" + std::to_string (f.offers) + " | at a.wav: " + std::to_string (atA.size())
                          + " at b.wav: " + std::to_string (atB.size()) + " | " + W.offerList().substr (0, 900));
    // the file that was at a.wav is now b.wav (and vice versa): each moved item can receive its own uncertain tag
    CHECK (carries (atB, "\"tags\":[1]"));
    CHECK (carries (atA, "\"tags\":[2]"));
}
