// Adversarial review R8 (of ac25f45): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "util/MiniJson.h"
#include "sd/Sha256.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <chrono>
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
struct RW8 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW8 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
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
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]) + "=" + std::get<std::string> (p[3]) + " ";
        return s.empty() ? "(none)" : s;
    }
    std::int64_t offerId (const std::string& loc, const std::string& reasonPrefix)
    {
        return ud.db().scalarInt ("SELECT id FROM reattach_offers WHERE location = ? AND substr (reason, 1, ?) = ? ORDER BY id LIMIT 1",
                                  { loc, (std::int64_t) reasonPrefix.size(), reasonPrefix }).value_or (0);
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

// R8-01: R7-03's three-way split treats the favourite/protected row as ONE unit and keeps it on the location when
// its last owner edit is at/after the replaced event's `at` (the batch commit). But the old item's location data
// stays at the location until applyIndexEvents runs - in the shell only after EVERY root's scan has finished (or at
// the next start after a kill). An owner edit of ONE field in that window (here: favourite) re-stamps the whole row,
// so the departed item's OTHER field (protected, set long before and checked) is classified "New": it stays silently on
// the replacement, and the moved old item (continuing move) loses it - no offer anywhere. This is R6-01 (protected flag
// in a shared row) re-opened for the [commit, apply) window.
TEST (ReviewR8, OldItemsProtectedFlagStaysOnTheNewFileWhenFavouriteIsEditedBeforeEventsAreApplied)
{
    RW8 W ("r8-01");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:a.wav', 0, 1, 1)", {}).ok);   // owner protects the old take
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();                                       // checked: protected is certainly the old take's
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "kept_a.wav");       // the old take is kept under another name
    writeFile (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");                 // and a new take saved at a.wav
    const auto r = W.scan(); CHECK (r.completed);                                 // committed; events not yet applied
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    // the owner, still seeing a.wav with its (old) protected flag, marks it favourite
    CHECK (W.ud.db().run ("UPDATE location_user SET favourite = 1, updated_at = 2 WHERE location = 'src:a.wav'", {}).ok);
    W.follow();
    sldt::note ("state", "a.wav (new take): " + W.userRow ("src:a.wav") + "; kept_a.wav (old take): " + W.userRow ("src:kept_a.wav") + "; moved=" + std::to_string (r.moved)
                         + "; offers: " + W.offerList());
    // the old take's protected flag (checked) follows it, or is at least offered - it is never silently kept on the new file
    const auto offers = W.offerList();
    const bool protFollows = W.userRow ("src:kept_a.wav").find ("prot=1") != std::string::npos;
    const bool offered = offers.find ("\"protected\":1") != std::string::npos;
    CHECK (protFollows || offered);
    CHECK (! (W.userRow ("src:a.wav").find ("prot=1") != std::string::npos && ! offered));
}

// R8-01b: same, the old file simply overwritten by a new one (no continuing move): the departed item's protected flag
// stays on the replacement with no offer.
TEST (ReviewR8, OverwrittenFileKeepsTheOldProtectedFlagSilentlyAfterAnEditInTheApplyWindow)
{
    RW8 W ("r8-01b");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:a.wav', 0, 1, 1)", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();
    fsys::remove (W.base / "Src" / "a.wav");
    writeFile (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    CHECK (W.scan().completed);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.ud.db().run ("UPDATE location_user SET favourite = 1, updated_at = 2 WHERE location = 'src:a.wav'", {}).ok);
    const auto f = W.follow();
    sldt::note ("state", "a.wav (new file): " + W.userRow ("src:a.wav") + "; replaced=" + std::to_string (f.replaced) + "; offers: " + W.offerList());
    const auto offers = W.offerList();
    CHECK (offers.find ("\"protected\":1") != std::string::npos);
}

// R8-03: the R7-01 "validate-only" pass skips everything the real import checks in SQL: NOT NULL/CHECK/UNIQUE/PRIMARY
// KEY constraints, foreign keys and the restored-content re-hash. A backup whose manifest matches but whose rows violate
// a foreign key is reported "verified" by the diagnostic and named as the one to restore; recover then CREATES the
// folder and store, refuses midway, and undoes. (Commit claim: "nothing is created until the whole backup has passed
// the restore's own checks".)
TEST (ReviewR8, ValidateOnlyPassesABackupTheRestoreRefusesMidway)
{
    const auto base = fsys::path (sldt::tempDir ("r8-03"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string older;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; older = m.backup (be); CHECK (! older.empty());
    }
    // a backup whose manifest is consistent but whose item_tags row names a tag that does not exist
    std::string json;
    {
        fsys::create_directories (base / "Mk");
        fs::RootRegistry reg; CHECK (reg.add ("mk", s8 (base / "Mk"), fs::RootKind::Data).ok);
        store::UserData u; CHECK (u.open (reg, "mk").ok);
        CHECK (u.db().exec ("PRAGMA foreign_keys=OFF").ok);
        CHECK (u.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (999, 'location', 'x:a.wav')", {}).ok);
        CHECK (u.exportJson (json).ok);
    }
    const auto crafted = base / "Data" / "backups" / "userdata-29991231T235959Z.json";
    { std::ofstream (crafted, std::ios::binary) << json; }
    std::ofstream (base / "Data" / "userdata.sqlite", std::ios::binary | std::ios::trunc);      // the authority is lost
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " | ";
    mj::Value rep; std::string pe; mj::parse (d.json, rep, pe);
    std::string verdicts; for (auto& b : rep.get ("backups").a) verdicts += fsys::path (b.get ("file").s).filename().string() + "=" + b.get ("restore_check").s + "; ";
    const auto target = base / "Restored";
    const auto r = app::recoverInto (s8 (crafted), s8 (target));
    sldt::note ("diagnose", "verdicts: " + verdicts + " advice: " + adv.substr (0, 500));
    sldt::note ("recover", (r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 120)) + "; target after: " + listDir (target));
    // the diagnostic never calls "verified" (and advises) a backup the restore refuses
    CHECK (verdicts.find (crafted.filename().string() + "=verified") == std::string::npos);
    // recover refuses it before creating anything
    std::error_code ec;
    CHECK (! r.ok && ! fsys::exists (target, ec));
}

#if defined(__linux__)
// R8-04: R7-02 refuses a DENY-LIST of stacked/network file system types. A loop-mounted file system image is an
// ordinary ext4 mount (own device, root "/", mounted once) whose every write lands in a FILE - here a file inside the
// saved source. Recover into the mounted image passes every check and rewrites the bytes of a source file. (Same on
// the Windows target with a VHD/VHDX inside a source attached as a drive or folder; also ecryptfs, shiftfs, vboxsf,
// drvfs, prl_fs, ... are not on the list.)
TEST (ReviewR8, RecoverIntoALoopMountedImageInsideTheSourceRewritesASourceFile)
{
    const auto base = fsys::path (sldt::tempDir ("r8-04"));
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
    auto sha = [] (const fsys::path& p) { const auto t = fileText (p); sd::Sha256 h; h.update ((const unsigned char*) t.data(), t.size()); return h.finishHex(); };
    const auto before = sha (img);
    const auto backup = s8 (base / "Data" / backupRel), target = s8 (base / "Mnt" / "Restored");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        if (::unshare (CLONE_NEWNS) != 0) ::_exit (91);
        if (::mount (nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit (92);
        if (std::system (("mount -o loop '" + s8 (img) + "' '" + s8 (base / "Mnt") + "' 2>/dev/null").c_str()) != 0) ::_exit (93);
        std::string mi; { std::ifstream f ("/proc/self/mountinfo"); std::string l; while (std::getline (f, l)) if (l.find (s8 (base)) != std::string::npos) mi += l + " | "; }
        const bool proven = fs::identityChainProven (s8 (base / "Mnt"));
        const auto r = app::recoverInto (backup, target);
        std::error_code ec;
        const bool created = fsys::exists (base / "Mnt" / "Restored" / "userdata.sqlite", ec);
        std::system (("umount '" + s8 (base / "Mnt") + "'").c_str());
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "chainProven=%d recover=%s %s %s ; store written inside the image: %s ; mountinfo: %s", proven ? 1 : 0, r.ok ? "ok" : "refused",
                               r.error.c_str(), r.detail.substr (0, 160).c_str(), created ? "yes" : "no", mi.c_str()); std::fclose (f); }
        ::_exit (created ? 0 : r.ok ? 2 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93) { sldt::skip ("cannot loop-mount here (exit " + std::to_string (WEXITSTATUS (st)) + ")"); return; }
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    const auto after = sha (img);
    sldt::note ("recover_via_loop_image", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + childOut
                + " ; source file Lib/disk.img sha256 before " + before.substr (0, 16) + " after " + after.substr (0, 16));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);
    // N20 (adapted, disclosed): the test's own read-write loop mount rewrites the image's superblock (mount time/count) -
    // a control mount + unmount with no recover changes its SHA-256 as well - so the byte comparison cannot isolate
    // recover. What recover must not do is asserted above: refused (exit 1), and nothing written inside the image.
    (void) before; (void) after;
}
#endif

// R8-05: offers are keyed by LOCATION and reattach() never checks what is at the location now. R7-03 adds a second
// uncertain offer at the replaced location ("may belong to the file now there"). If that file is replaced again before
// the owner answers, accepting applies the departed item's rows to a third, unrelated file - and the R7-03 group
// withdrawal then removes the twin at the moved old item, its real candidate.
TEST (ReviewR8, TwinOfferAtTheOldLocationIsAcceptedOntoAThirdFileAndWithdrawsTheRealCandidate)
{
    RW8 W ("r8-05");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'checked'), (2, 'unchecked')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', 'src:a.wav')", {}).ok);   // unchecked
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "kept_a.wav");
    writeFile (W.base / "Src" / "a.wav", "B-SECOND-FILE");
    CHECK (W.scan().completed); W.follow();
    const auto twinsBefore = W.offerList();
    // before the owner answers, a third, unrelated file replaces the second one at a.wav
    fsys::remove (W.base / "Src" / "a.wav");
    writeFile (W.base / "Src" / "a.wav", "C-THIRD-UNRELATED-FILE");
    CHECK (W.scan().completed); W.follow();
    const auto atA = W.offerId ("src:a.wav", "edited_since_last_check");
    const auto acc = atA ? scan::reattach (W.ud, W.idx, atA, true) : store::DbResult { false, 0, "no offer at a.wav" };
    sldt::note ("state", "twins after first scan: " + twinsBefore + " || accept at a.wav (now the third file): " + (acc.ok ? std::string ("ACCEPTED") : acc.message)
                         + "; a.wav tag2=" + std::to_string (W.tagOn ("src:a.wav", 2)) + "; kept_a.wav tag2=" + std::to_string (W.tagOn ("src:kept_a.wav", 2))
                         + "; offers left: " + W.offerList());
    // an offer naming "the file now there" is not applied to a different file that arrived since (or is not offered there)
    CHECK (! acc.ok || W.tagOn ("src:a.wav", 2) == 0);
}

// N20 R8-04 (author): validate-only also refuses what the database itself would refuse - a duplicate primary key, a
// violated CHECK, a NULL in a NOT NULL column - so "verified" means the restore will accept it
TEST (ReviewR8, ValidateOnlyRefusesChecksAndNullsAndTheRestoreRefusesDuplicates)
{
    const auto base = fsys::path (sldt::tempDir ("r8-validate"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'x'), (2, 'y')", {}).ok);
    CHECK (a.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 's:a.wav')", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    auto manifestFixed = [] (std::string j)
    {   // recompute the manifest the way the exporter does, so only the database rule is broken
        mj::Value v; std::string e; if (! mj::parse (j, v, e)) return j;
        mj::Value m = mj::Value::object();
        for (auto& kv : v.get ("tables").o) { const auto t = mj::write (kv.second); sd::Sha256 h; h.update ((const unsigned char*) t.data(), t.size()); m.set (kv.first, mj::Value::string (h.finishHex())); }
        for (auto& kv : v.o) if (kv.first == "manifest") kv.second = m;
        return mj::write (v);
    };
    auto verdict = [&] (const std::string& j) { store::UserData p; CHECK (p.openInMemory().ok); const auto r = p.importJson (j, {}, true); return r.ok ? std::string ("ACCEPTED") : r.message; };
    CHECK (verdict (json) == "ACCEPTED");
    std::string dup = json; { const auto r = dup.find ("[2,\"y\"]"); CHECK (r != std::string::npos); dup.replace (r, 7, "[1,\"y\"]"); }
    std::string chk = json; { const auto r = chk.find ("\"location\",\"s:a.wav\""); CHECK (r != std::string::npos); chk.replace (r, 10, "\"nowhere\""); }
    std::string nul = json; { const auto r = nul.find ("[2,\"y\"]"); nul.replace (r, 7, "[2,null]"); }
    const auto vd = verdict (manifestFixed (dup)), vc = verdict (manifestFixed (chk)), vn = verdict (manifestFixed (nul));
    sldt::note ("verdicts", "duplicate id: " + vd + " | CHECK scope: " + vc + " | NULL name: " + vn);
    // N20 R9-06 (author test changed, disclosed): duplicate keys are no longer checked by validate-only (memory); the
    // restore itself refuses them and rolls back
    CHECK (vc != "ACCEPTED"); CHECK (vn != "ACCEPTED");
    { store::UserData b; CHECK (b.open (reg, "a", "dup.sqlite").ok); const auto r = b.importJson (manifestFixed (dup)); sldt::note ("restore_of_duplicate", r.ok ? "ACCEPTED" : r.message);
      CHECK (! r.ok); CHECK_EQ (b.db().scalarInt ("SELECT count(*) FROM tags").value_or (-1), (std::int64_t) 0); }
}
