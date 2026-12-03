// Adversarial review R9 (of d530e3e): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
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
struct RW9 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW9 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    std::string userRow (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT favourite, protected FROM location_user WHERE location = ?", { loc }, r);
        if (r.empty()) return "(none)";
        return "fav=" + std::to_string (std::get<std::int64_t> (r[0][0])) + " prot=" + std::to_string (std::get<std::int64_t> (r[0][1]));
    }
    std::int64_t tagOn (const std::string& loc, int tag) { return ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE scope = 'location' AND key = ? AND tag_id = ?", { loc, (std::int64_t) tag }).value_or (-1); }
    std::string offerList()
    {
        std::vector<store::Row> pay; ud.db().query ("SELECT id, location, reason, payload FROM reattach_offers ORDER BY id", {}, pay);
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]).substr (0, 40) + "=" + std::get<std::string> (p[3]) + " ";
        return s.empty() ? "(none)" : s;
    }
    std::vector<std::int64_t> offersAt (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT id FROM reattach_offers WHERE location = ? ORDER BY id", { loc }, r);
        std::vector<std::int64_t> o; for (auto& x : r) o.push_back (std::get<std::int64_t> (x[0])); return o;
    }
};
std::string fileText (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
std::string listDir (const fsys::path& p)
{
    std::error_code ec; std::string s;
    if (! fsys::exists (p, ec)) return "(absent)";
    for (auto& e : fsys::recursive_directory_iterator (p, ec)) s += s8 (fsys::relative (e.path(), p, ec)) + " ";
    return s.empty() ? "(empty)" : s;
}
} // namespace

// R9-A: R8-03 removed the twin offer at the MOVED old item. The uncertain rows of a continuing move (edits made since
// the last check, i.e. while the library still SHOWED the departed item at that location - d530e3e's own R8-01
// rationale) are now offered only at the old location, which holds the NEW file. reattach() restores only at the
// offer's location, so the uncertain rows can never be accepted onto the moved item the owner was looking at - the
// R7-03 defect ("can never be accepted onto the item; decline = lost") is back. Here the owner PROTECTED the take.
// (This is the reviewer's original R7-03 requirement with only the reattach() signature adapted.)
TEST (ReviewR9, UncertainRowsOfAContinuingMoveCanNeverReachTheMovedItem)
{
    RW9 W ("r9-a");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'checked')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();                                    // the library checks a.wav (old take)
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    // the library shows the old take at a.wav; the owner protects it
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:a.wav', 0, 1, 1)", {}).ok);
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "kept_a.wav");      // old take kept, new take recorded
    writeFile (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    CHECK (W.scan().completed); W.follow();
    const auto atKept = W.offersAt ("src:kept_a.wav");
    std::string accepted = "(no offer at kept_a.wav)";
    for (auto oid : atKept) { const auto r = scan::reattach (W.ud, W.idx, oid, true); accepted = r.ok ? "ok" : r.message; }
    sldt::note ("state", "kept_a.wav: " + W.userRow ("src:kept_a.wav") + " tag1=" + std::to_string (W.tagOn ("src:kept_a.wav", 1))
                         + "; a.wav (new take): " + W.userRow ("src:a.wav") + "; accept at kept_a.wav: " + accepted + "; offers: " + W.offerList());
    // the owner's protection of the take it was shown can reach that take: applied there or acceptable there
    std::vector<store::Row> p; W.ud.db().query ("SELECT protected FROM location_user WHERE location = 'src:kept_a.wav'", {}, p);
    CHECK (! p.empty() && std::get<std::int64_t> (p[0][0]) == 1);
}

#ifndef _WIN32
// R9-B: R8-03's stale check exists only for offers that carry for_content. ambiguous_move offers (several names of one
// file) carry none, so when the offered location is later replaced by an unrelated file, accepting applies the old
// item's data to that file (the R8-03 class). Commit claim: "Every offer records for_content".
TEST (ReviewR9, AmbiguousMoveOfferIsAcceptedOntoAnUnrelatedReplacement)
{
    RW9 W ("r9-b");
    writeFile (W.base / "Src" / "gone.wav", "HL-CONTENT-123");
    CHECK (W.scan().completed); W.follow();
    fsys::create_hard_link (W.base / "Src" / "gone.wav", W.base / "Src" / "kept.wav");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:kept.wav', 1, 1, 1)", {}).ok);
    fsys::remove (W.base / "Src" / "gone.wav");
    fsys::rename (W.base / "Src" / "kept.wav", W.base / "Src" / "renamed.wav");
    CHECK (W.scan().completed); W.follow();
    const auto before = W.offerList();
    // before the owner answers, renamed.wav is replaced by an unrelated recording
    fsys::remove (W.base / "Src" / "renamed.wav");
    writeFile (W.base / "Src" / "renamed.wav", "AN-UNRELATED-NEW-RECORDING");
    CHECK (W.scan().completed); W.follow();
    const auto ids = W.offersAt ("src:renamed.wav");
    std::string acc = "(no offer)";
    for (auto oid : ids) { const auto r = scan::reattach (W.ud, W.idx, oid, true); acc = r.ok ? "ACCEPTED" : r.message; }
    sldt::note ("state", "offers after the move: " + before + " || accept at renamed.wav (now an unrelated file): " + acc
                         + "; renamed.wav now: " + W.userRow ("src:renamed.wav"));
    CHECK (! ids.empty());
    CHECK (W.userRow ("src:renamed.wav") == "(none)");                         // never applied to a different file
}
#endif

// R9-C: validate-only (diagnose "verified", recover's pre-check) still accepts what the restore refuses: a NULL in an
// INTEGER PRIMARY KEY (tags.id). The probe insert assigns a rowid (accepted), the key hash skips NULLs, and the real
// restore then stores another value, so the restored content no longer matches the manifest. Commit claim: "verified"
// now means the restore will accept it.
TEST (ReviewR9, ValidateOnlyVerifiesABackupWithANullIntegerKeyThatRecoverRefuses)
{
    const auto base = fsys::path (sldt::tempDir ("r9-c"));
    fsys::create_directories (base / "A"); fsys::create_directories (base / "Data" / "backups");
    std::string json;
    {
        fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
        store::UserData a; CHECK (a.open (reg, "a").ok);
        CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'x'), (2, 'y')", {}).ok);
        CHECK (a.exportJson (json).ok);
    }
    auto manifestFixed = [] (std::string j)
    {   // recompute the manifest the way the exporter does (as in ReviewR8.ValidateOnlyRefusesDuplicateKeysChecksAndNulls)
        mj::Value v; std::string e; if (! mj::parse (j, v, e)) return j;
        mj::Value m = mj::Value::object();
        for (auto& kv : v.get ("tables").o) { const auto t = mj::write (kv.second); sd::Sha256 h; h.update ((const unsigned char*) t.data(), t.size()); m.set (kv.first, mj::Value::string (h.finishHex())); }
        for (auto& kv : v.o) if (kv.first == "manifest") kv.second = m;
        return mj::write (v);
    };
    std::string nul = json; { const auto r = nul.find ("[2,\"y\"]"); CHECK (r != std::string::npos); nul.replace (r, 7, "[null,\"y\"]"); }
    nul = manifestFixed (nul);
    const auto file = base / "Data" / "backups" / "userdata-20261203T000000Z.json";
    { std::ofstream (file, std::ios::binary) << nul; }
    std::string verdict; { store::UserData p; CHECK (p.openInMemory().ok); const auto r = p.importJson (nul, {}, true); verdict = r.ok ? "verified" : r.message; }
    const auto rec = app::recoverInto (s8 (file), s8 (base / "Restored"));
    sldt::note ("verdicts", "validate-only: " + verdict + " | recover: " + (rec.ok ? std::string ("ok") : rec.error + " " + rec.detail));
    // "verified" implies the restore accepts it
    CHECK (verdict != "verified" || rec.ok);
}

#if defined(__linux__)
namespace
{
long long statusKb9 (const char* key)
{
    std::ifstream f ("/proc/self/status"); std::string line; const std::string k (key);
    while (std::getline (f, line)) if (line.rfind (k, 0) == 0) return std::stoll (line.substr (k.size()));
    return -1;
}
void resetPeak9()
{
    ::malloc_trim (0);
    if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
}
}

// R9-D: a loop device reached under ANOTHER name. d530e3e's loop check is a prefix test on the mount SOURCE STRING
// ("/dev/loop", "/dev/nbd"); the source in mountinfo is whatever name the mount was given (a symlink / device node of
// the same loop device, a /dev/mapper or /dev/dm-N device stacked on a loop - LUKS or LVM inside an image file).
// The device number (field 3, major 7 = loop) is never consulted. Recover into such a mount writes into an image FILE
// inside the source.
TEST (ReviewR9, RecoverIntoALoopImageMountedUnderAnotherDeviceNameWritesIntoTheSource)
{
    const auto base = fsys::path (sldt::tempDir ("r9-d"));
    fsys::create_directories (base / "Lib"); fsys::create_directories (base / "Mnt");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    const auto img = base / "Lib" / "disk.img";
    if (std::system (("truncate -s 16M '" + s8 (img) + "' && mkfs.ext4 -q -F '" + s8 (img) + "' >/dev/null 2>&1").c_str()) != 0) { sldt::skip ("mkfs.ext4 unavailable"); return; }
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    const auto backup = s8 (base / "Data" / backupRel), target = s8 (base / "Mnt" / "Restored");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        std::string loopDev;
        {
            std::FILE* p = ::popen (("losetup -f --show '" + s8 (img) + "' 2>/dev/null").c_str(), "r");
            if (! p) ::_exit (93);
            char b[256] = {}; if (std::fgets (b, sizeof b, p)) loopDev = b; ::pclose (p);
            while (! loopDev.empty() && (loopDev.back() == '\n' || loopDev.back() == '\r')) loopDev.pop_back();
        }
        if (loopDev.empty()) ::_exit (93);
        struct stat st {}; if (::stat (loopDev.c_str(), &st) != 0) ::_exit (93);
        // the same loop device under another name (as a device node; udev-style aliases behave alike)
        const auto alias = s8 (base / "sample-disk");
        if (::mknod (alias.c_str(), S_IFBLK | 0600, st.st_rdev) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        if (::mount (alias.c_str(), s8 (base / "Mnt").c_str(), "ext4", 0, nullptr) != 0) { std::system (("losetup -d " + loopDev).c_str()); ::_exit (93); }
        std::string mi; { std::ifstream f ("/proc/self/mountinfo"); std::string l; while (std::getline (f, l)) if (l.find (s8 (base)) != std::string::npos) mi += l + " | "; }
        const bool proven = fs::identityChainProven (s8 (base / "Mnt"));
        const auto r = app::recoverInto (backup, target);
        std::error_code ec;
        const bool created = fsys::exists (base / "Mnt" / "Restored" / "userdata.sqlite", ec);
        ::umount (s8 (base / "Mnt").c_str());
        std::system (("losetup -d " + loopDev).c_str());
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "loop=%s (dev %u:%u) chainProven=%d recover=%s %s %s ; store written inside the image: %s ; mountinfo: %s", loopDev.c_str(),
                               major (st.st_rdev), minor (st.st_rdev), proven ? 1 : 0, r.ok ? "ok" : "refused", r.error.c_str(), r.detail.substr (0, 160).c_str(),
                               created ? "yes" : "no", mi.c_str()); std::fclose (f); }
        ::_exit (created ? 0 : r.ok ? 2 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here (exit " + std::to_string (WEXITSTATUS (st)) + ")"); return; }
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    // what recover wrote is now inside Lib/disk.img (a file of the saved source)
    std::string inImage;
    {
        const auto dump = base / "dump.txt";
        std::system (("debugfs -R 'ls -l /Restored' '" + s8 (img) + "' > '" + s8 (dump) + "' 2>/dev/null").c_str());
        inImage = fileText (dump);
        for (auto& c : inImage) if (c == '\n') c = ' ';
    }
    sldt::note ("recover_via_loop_alias", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + childOut
                + " ; debugfs ls /Restored in Lib/disk.img: " + inImage.substr (0, 300));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);                            // refused, nothing written inside the image
}

// R9-F: R5-01/R6-03/R8-02 made RECOVER refuse a target reached through a second mount of a source folder (bind mount)
// or a file system living in a FILE of a source (loop image). Registration of a WRITABLE root (export / assets / data)
// - where SafeWriter writes every export - checks disjointness only by walking ".." of the MOUNT tree
// (ancestorIdentities), so the same mounts pass there: the export lands in the source. Bind mount of a source
// sub-folder here; a loop-mounted image inside a source behaves alike.
TEST (ReviewR9, ExportRootOnABindMountOfASourceFolderIsAcceptedAndWrittenIntoTheSource)
{
    const auto base = fsys::path (sldt::tempDir ("r9-f"));
    fsys::create_directories (base / "Lib" / "Sub"); fsys::create_directories (base / "Mnt");
    writeFile (base / "Lib" / "Sub" / "a.wav", "RIFF....");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        if (::mount ((base / "Lib" / "Sub").c_str(), (base / "Mnt").c_str(), nullptr, MS_BIND, nullptr) != 0) ::_exit (93);
        fs::RootRegistry reg;
        const auto s = reg.add ("src", s8 (base / "Lib"), fs::RootKind::Source);
        const auto e = reg.add ("exp", s8 (base / "Mnt"), fs::RootKind::Export);
        std::string w = "(not attempted)";
        if (s.ok && e.ok)
        {
            fs::SafeWriter sw (reg);
            const std::string body = "{\"kit\":\"exported\"}";
            const auto r = sw.createNew ("exp", "MyKit.dudukit", std::vector<std::uint8_t> (body.begin(), body.end()));
            w = r.status.ok ? "written" : r.status.error;
        }
        ::umount ((base / "Mnt").c_str());
        std::error_code ec;
        const bool inSource = fsys::exists (base / "Lib" / "Sub" / "MyKit.dudukit", ec);
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "source add=%s; export root on the bind mount: %s %s; createNew: %s; Lib/Sub/MyKit.dudukit exists: %s", s.ok ? "ok" : s.error.c_str(),
                               e.ok ? "ACCEPTED" : "refused", e.error.c_str(), w.c_str(), inSource ? "YES" : "no"); std::fclose (f); }
        ::_exit (inSource ? 0 : e.ok ? 2 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot bind-mount here"); return; }
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    sldt::note ("export_root_via_bind", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + childOut + " ; Lib/Sub now: " + listDir (base / "Lib" / "Sub"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);                            // refused at registration
}

// R9-E: R8-04's ConstraintCheck keeps a 16-byte hash per row per PRIMARY KEY/UNIQUE set (vector growth: up to 1.5x of
// old+new during reallocation) on top of the whole backup text. d530e3e measured location-shaped rows with ~35-char
// keys (recover of 423 MiB: VmHWM 733 MB - "narrow headroom"). The same valid data with short keys has more rows per
// byte. One diagnostic verification of such a backup below the 448 MiB limit, in a forked child (Release only).
TEST (ReviewR9, DiagnosePeakOfAShortKeyLocationBackupBelowTheLimit)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("Release measurement"); return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r9-e"));
    fsys::create_directories (base / "A"); fsys::create_directories (base / "D" / "backups");
    const long long locs = 3'150'000;
    std::size_t bytes = 0;
    {
        fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
        std::string json;
        {
            store::UserData a; CHECK (a.open (reg, "a").ok);
            CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3')", {}).ok);
            const std::string n = std::to_string (locs - 1);
            CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < " + n + ")"
                                " INSERT INTO item_tags (tag_id, scope, key) SELECT t.id, 'location', 'src:K' || i || '.wav' FROM n, tags t;"
                                " WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < " + n + ")"
                                " INSERT INTO location_user (location, favourite, protected, updated_at) SELECT 'src:K' || i || '.wav', 1, 0, 1700000000000 FROM n; COMMIT;").ok);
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
        resetPeak9();
        const long long s0 = statusKb9 ("VmRSS:");
        const auto d = app::diagnose (s8 (base / "D"), 1);
        const bool good = d.json.find ("\"restore_check\":\"verified\"") != std::string::npos;
        const long long hw = statusKb9 ("VmHWM:");
        char buf[128]; const int k = std::snprintf (buf, sizeof buf, "%d %lld %lld", good ? 1 : 0, s0, hw);
        ssize_t ig = ::write (pfd[1], buf, (size_t) k); (void) ig;
        ::_exit (0);
    }
    ::close (pfd[1]);
    char buf[128] = {}; ssize_t rn = ::read (pfd[0], buf, sizeof buf - 1); (void) rn; ::close (pfd[0]);
    int st = 0; ::waitpid (pid, &st, 0);
    const auto secs = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
    int ok = 0; long long s0 = 0, hw = 0; std::sscanf (buf, "%d %lld %lld", &ok, &s0, &hw);
    sldt::note ("diagnose_peak", std::to_string (bytes) + " byte (" + std::to_string (bytes >> 20) + " MiB) backup, " + std::to_string (locs) + " locations x (3 tags + 1 row): verified="
                                 + (ok ? std::string ("yes") : std::string ("no")) + "; start " + std::to_string (s0 / 1024) + " MB, VmHWM " + std::to_string (hw / 1024)
                                 + " MB; budget 800 MB; diagnose took " + std::to_string ((int) secs) + " s");
    CHECK (bytes < store::RestoreLimits {}.maxBytes);
    CHECK (ok == 1);
    CHECK (hw / 1024 < 800);
}
#endif
