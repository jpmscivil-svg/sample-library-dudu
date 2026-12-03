// Adversarial review R7 (of 02ca2d5): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <chrono>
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
#if defined(__linux__)
#include <malloc.h>
#include <sys/inotify.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct RW7 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW7 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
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
#ifndef _WIN32
std::string dirStamp (const fsys::path& p)
{
    struct stat st {}; if (::stat (p.c_str(), &st) != 0) return "stat-failed";
    return "mtime=" + std::to_string ((long long) st.st_mtim.tv_sec) + "." + std::to_string (st.st_mtim.tv_nsec) + " ctime=" + std::to_string ((long long) st.st_ctim.tv_sec) + "." + std::to_string (st.st_ctim.tv_nsec);
}
#endif
} // namespace

// R7-01: R6-05 dropped recover's verification BEFORE anything is created and reads the saved roots with
// backupTable(). A backup that does not parse (truncated, damaged) yields NO saved roots, so the "inside a saved root"
// check has nothing to compare and passes; recover then creates the folder and a SQLite store INSIDE THE SOURCE, and
// only afterwards the import refuses the backup and undo() deletes what it wrote. The source directory was written
// (entries created and removed, its LastWrite/ctime changed). 0525f99 refused such a backup before creating anything.
TEST (ReviewR7, RecoverOfADamagedBackupWritesInsideTheSourceBeforeRefusing)
{
    const auto base = fsys::path (sldt::tempDir ("r7-01"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    const auto good = base / "Data" / backupRel;
    const auto json = fileText (good);
    writeFile (base / "damaged.json", json.substr (0, json.size() - 2));      // the last two bytes lost
    // control: the intact backup is refused for this target (it lies in the saved source)
    const auto ctl = app::recoverInto (s8 (good), s8 (base / "Lib" / "Restored"));
#ifndef _WIN32
    const auto before = dirStamp (base / "Lib");
#if defined(__linux__)
    const int in = ::inotify_init1 (IN_NONBLOCK);
    if (in >= 0) ::inotify_add_watch (in, (base / "Lib").c_str(), IN_CREATE | IN_DELETE | IN_MODIFY | IN_ATTRIB);
#endif
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
#endif
    const auto r = app::recoverInto (s8 (base / "damaged.json"), s8 (base / "Lib" / "Restored"));
    std::string events;
#if defined(__linux__)
    if (in >= 0)
    {
        alignas (inotify_event) char buf[8192]; ssize_t n;
        while ((n = ::read (in, buf, sizeof buf)) > 0)
            for (char* p = buf; p < buf + n;) { auto* e = (inotify_event*) p; events += std::string (e->mask & IN_CREATE ? "CREATE " : e->mask & IN_DELETE ? "DELETE " : "OTHER ") + (e->len ? e->name : "") + "; "; p += sizeof (inotify_event) + e->len; }
        ::close (in);
    }
#endif
    std::string after;
#ifndef _WIN32
    after = dirStamp (base / "Lib");
    sldt::note ("source_dir", "before " + before + " / after " + after);
#endif
    sldt::note ("control_intact_backup", ctl.ok ? std::string ("RECOVERED") : ctl.error + " " + ctl.detail.substr (0, 100));
    sldt::note ("damaged_backup", (r.ok ? std::string ("RECOVERED") : r.error + " " + r.detail.substr (0, 100)) + "; inotify on the source: " + (events.empty() ? "(none)" : events));
    CHECK (! ctl.ok && ctl.error == "target_inside_saved_root");
    CHECK (! r.ok);
    // the target cannot be proven outside the saved roots (they cannot be read from this backup): refused before any write
    CHECK (r.error == "target_inside_saved_root" || r.error == "backup_rejected" || r.error == "backup_unreadable");
    CHECK (events.empty());
#ifndef _WIN32
    CHECK_EQ (before, after);
#endif
}

// R7-02: the certainty rule strips from the NEW file an edit the owner made after the library already showed the new
// file. The scan commits the replaced row (Discover shows the new take at a.wav: new content, new facts) long before
// applyIndexEvents runs (the shell applies events only after every root's scan; a kill in between defers them to the
// next start). An owner edit in that window is certainly about the new file, yet takeDeparted() counts it "uncertain"
// (at >= old_checked_at), removes it from a.wav and - because the old take was renamed (continuing move) - offers it
// ONLY at the old take's new name. The new file loses the owner's edit; the only way back is accepting it on the wrong
// item (or re-doing it by hand). Offering at the wrong item is not "offer, never guess".
TEST (ReviewR7, EditOnTheNewFileAfterTheScanShowedItIsTakenOffItAndOfferedOnlyAtTheOldItem)
{
    RW7 W ("r7-02");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'old-take'), (2, 'new-take')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();                                       // checked: tag 1 is the old take's
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "kept_a.wav");
    writeFile (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    const auto r = W.scan(); CHECK (r.completed);
    // the index (what Discover shows) now has the NEW take at a.wav
    std::vector<store::Row> shown; W.idx.db().query ("SELECT content_hash FROM files WHERE rel_path = 'a.wav' AND state = 'present'", {}, shown);
    sd::Sha256 h; const std::string nb = "A-NEW-TAKE-DIFFERENT"; h.update ((const unsigned char*) nb.data(), nb.size());
    const bool showsNew = ! shown.empty() && std::get<std::string> (shown[0][0]) == h.finishHex();
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', 'src:a.wav')", {}).ok);   // on the shown NEW take
    W.follow();
    sldt::note ("state", std::string ("index shows the new take at a.wav before the edit: ") + (showsNew ? "yes" : "no") + "; moved=" + std::to_string (r.moved)
                         + "; new a.wav: tag2=" + std::to_string (W.tagOn ("src:a.wav", 2)) + " tag1=" + std::to_string (W.tagOn ("src:a.wav", 1))
                         + "; kept_a.wav: tag1=" + std::to_string (W.tagOn ("src:kept_a.wav", 1)) + " tag2=" + std::to_string (W.tagOn ("src:kept_a.wav", 2)) + "; offers: " + W.offerList());
    CHECK (showsNew);
    CHECK_EQ (W.tagOn ("src:kept_a.wav", 1), (std::int64_t) 1);
    // the owner's edit on the shown new take stays on it (or, at the very least, is offered AT THE NEW TAKE)
    const auto offers = W.offerList();
    // N20 R9 (adapted, disclosed): R8 established that the library still shows the departed item at a.wav until events
    // are applied, and R9 requires that the moved item can still receive such an edit - so the edit is ambiguous (N01:
    // offer, never guess): it is offered at the new take AND at the moved old take, as one group (accepting one withdraws
    // the other). This test's requirement "never offered at the old item" therefore no longer holds; the requirement that
    // the edit is offered at the new take does. (The former search also matched "[2]" inside the other offer.)
    const auto atNew = offers.find ("src:a.wav/edited_since_last_check");
    const bool offeredAtNew = atNew != std::string::npos && offers.find ("\"tags\":[2]", atNew) != std::string::npos;
    CHECK (W.tagOn ("src:a.wav", 2) == 1 || offeredAtNew);
}

// R7-03: a continuing move whose departed item has BOTH certain rows (checked) and uncertain rows (edited since the
// check) restores the certain rows at the target and offers the uncertain ones there ("edited_since_last_check").
// reattach() refuses to accept any offer at a location that has data of its own - which the app itself just put
// there - so the owner can never accept the uncertain rows onto the item; the only choices are decline (lost) or
// first deleting the item's other data by hand. The author's own scenario (UncheckedEditsAreOfferedAtTheMovedItem).
TEST (ReviewR7, UncertainOfferAtTheMovedItemCanNeverBeAccepted)
{
    RW7 W ("r7-03");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'checked'), (2, 'unchecked')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', 'src:a.wav')", {}).ok);
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "kept_a.wav");
    writeFile (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    CHECK (W.scan().completed); W.follow();
    // N20 R8 (adapted, disclosed): the uncertain rows are now offered where the owner made them (a.wav, the new file). The
    // defect's essence is kept: the target location already has data of its own, and accepting must still work (merge).
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:a.wav', 1, 0, 1)", {}).ok);
    const auto id = W.offerId ("src:a.wav", "edited_since_last_check");
    CHECK (id > 0);
    const auto acc = scan::reattach (W.ud, W.idx, id, true);
    sldt::note ("accept", std::string (acc.ok ? "ok" : "REFUSED: " + acc.message) + "; a.wav: tag2=" + std::to_string (W.tagOn ("src:a.wav", 2))
                          + "; kept_a.wav: tag1=" + std::to_string (W.tagOn ("src:kept_a.wav", 1)) + "; offers: " + W.offerList());
    CHECK (acc.ok);
    CHECK_EQ (W.tagOn ("src:a.wav", 2), (std::int64_t) 1);
    CHECK_EQ (W.tagOn ("src:kept_a.wav", 1), (std::int64_t) 1);
}

#if defined(__linux__)
// R7-04: R6-03's rule (every mount crossed mounts a whole file system that is mounted nowhere else) is about DEVICE
// numbers. A stacked file system has its own device and root "/" and is mounted once, but writes land in a directory
// of another file system: overlayfs (upperdir), and likewise bindfs/mergerfs (FUSE) or an NFS/SMB loop-back export.
// Here the overlay's upperdir is a folder of the saved source: the ".." walk from the overlay never meets the
// source's identity, the mount rule passes, and recover writes the restored store into the source.
TEST (ReviewR7, RecoverThroughAnOverlayWhoseUpperDirIsInsideTheSourceWritesIntoTheSource)
{
    const auto base = fsys::path (sldt::tempDir ("r7-04"));
    fsys::create_directories (base / "Lib" / "up"); fsys::create_directories (base / "Lib" / "work");
    writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "Low"); fsys::create_directories (base / "Mnt");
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
        const std::string opts = "lowerdir=" + s8 (base / "Low") + ",upperdir=" + s8 (base / "Lib" / "up") + ",workdir=" + s8 (base / "Lib" / "work");
        if (::mount ("overlay", (base / "Mnt").c_str(), "overlay", 0, opts.c_str()) != 0) ::_exit (93);
        std::string mi; { std::ifstream f ("/proc/self/mountinfo"); std::string l; while (std::getline (f, l)) if (l.find (s8 (base)) != std::string::npos) mi += l + " | "; }
        const bool proven = fs::identityChainProven (s8 (base / "Mnt"));
        const auto r = app::recoverInto (backup, target);
        std::error_code ec;
        const bool created = fsys::exists (base / "Lib" / "up" / "Restored" / "userdata.sqlite", ec);
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "chainProven=%d recover=%s %s %s ; store inside the source (Lib/up/Restored): %s ; mountinfo: %s", proven ? 1 : 0, r.ok ? "ok" : "refused",
                               r.error.c_str(), r.detail.substr (0, 160).c_str(), created ? "yes" : "no", mi.c_str()); std::fclose (f); }
        ::_exit (created ? 0 : r.ok ? 2 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 93)
    {
        sldt::skip ("cannot set up the overlay mount here (exit " + std::to_string (WEXITSTATUS (st)) + ")");
        return;
    }
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    std::error_code ec;
    sldt::note ("recover_via_overlay", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + childOut
                + " ; after the namespace is gone, Lib/up/Restored/userdata.sqlite exists on disk: " + (fsys::exists (base / "Lib" / "up" / "Restored" / "userdata.sqlite", ec) ? "yes" : "no"));
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);
    CHECK (! fsys::exists (base / "Lib" / "up" / "Restored", ec));
}
#endif

// R7-05: the author's StreamingImportRefusesMalformedBackups "keys_reordered (non-canonical: manifest no longer
// matches)" case replaces 38 characters of a 40-character span, leaving "]]" behind: it is refused as a PARSE error,
// not for the reason it claims. A correctly reordered table object is ACCEPTED (spans are looked up by name and the
// manifest hashes rows, not text), so that check proves nothing about canonical form.
TEST (ReviewR7, AuthorsReorderedKeysCaseIsRefusedOnlyBecauseItsSpliceIsMalformed)
{
    const auto base = fsys::path (sldt::tempDir ("r7-05"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'x')", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    const std::string span = "\"columns\":[\"id\",\"name\"],\"rows\":[[1,\"x\"]]";
    const auto at = json.find (span); CHECK (at != std::string::npos);
    const std::string authors = std::string (json).replace (at, 38, "\"rows\":[[1,\"x\"]],\"columns\":[\"id\",\"name\"]");
    const std::string proper = std::string (json).replace (at, span.size(), "\"rows\":[[1,\"x\"]],\"columns\":[\"id\",\"name\"]");
    store::UserData b; CHECK (b.open (reg, "a", "b.sqlite").ok);
    const auto ra = b.importJson (authors);
    store::UserData c; CHECK (c.open (reg, "a", "c.sqlite").ok);
    const auto rp = c.importJson (proper);
    sldt::note ("spans", "span length " + std::to_string (span.size()) + ", author replaced 38; author's text: " + (ra.ok ? std::string ("ACCEPTED") : ra.message.substr (0, 80))
                         + "; properly reordered: " + (rp.ok ? std::string ("ACCEPTED") : rp.message.substr (0, 80)));
    // N20 (adapted, disclosed): this asserted the author's former claim ("refused: manifest mismatch"), which R7-09 showed
    // to be wrong; the author's test now asserts what is true - a correctly reordered table is the same data and is
    // accepted, as by the former whole-document parse. The malformed splice is still refused.
    CHECK (rp.ok);
    CHECK (! ra.ok);
}

// R7-06: the R6-04 advice names any newer backup above the diagnostic's 256 MiB verification limit as "the one to
// restore first ... (the recovery verifies it before writing anything)". Above RestoreLimits.maxBytes (448 MiB) recover
// can never read it: it answers "backup_unreadable" with no reason; and since R6-05 recover no longer verifies before
// writing (it creates the folder and store first), so the advice's promise is false as well.
TEST (ReviewR7, DiagnoseAdvisesFirstABackupThatRecoverCanNeverRead)
{
    const auto base = fsys::path (sldt::tempDir ("r7-06"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string older;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; older = m.backup (be); CHECK (! older.empty());
    }
    // a newer file in backups/ above the restore limit (sparse: no disk use)
    const auto big = base / "Data" / "backups" / "userdata-29991231T235959Z.json";
    { std::ofstream (big, std::ios::binary) << "{"; }
    std::error_code ec; fsys::resize_file (big, (std::uintmax_t) 460 << 20, ec); CHECK (! ec);
    std::ofstream (base / "Data" / "userdata.sqlite", std::ios::binary | std::ios::trunc);      // the authority is lost
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " | ";
    const auto r = app::recoverInto (s8 (big), s8 (base / "Restored"));
    sldt::note ("advice", adv.substr (0, 700));
    sldt::note ("recover_of_the_advised_backup", r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 120));
    const auto atBig = adv.find (big.filename().string()), atOlder = adv.find (fsys::path (older).filename().string());
    // a backup recover cannot read is never the one the owner is told to restore first
    CHECK (atBig == std::string::npos || (atOlder != std::string::npos && atOlder < atBig));
}

#if defined(__linux__)
namespace
{
long long statusKb7 (const char* key)
{
    std::ifstream f ("/proc/self/status"); std::string line; const std::string k (key);
    while (std::getline (f, line)) if (line.rfind (k, 0) == 0) return std::stoll (line.substr (k.size()));
    return -1;
}
void resetPeak7()
{
    ::malloc_trim (0);
    if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
}
// a backup of location-scoped data (the shape a large library has): `locs` locations x (3 tags + 1 location_user row)
std::size_t makeLocationBackup (const fsys::path& dir, const fsys::path& out, long long locs)
{
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (dir), fs::RootKind::Data).ok);
    std::string json;
    {
        store::UserData a; CHECK (a.open (reg, "a").ok);
        CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3')", {}).ok);
        const std::string n = std::to_string (locs - 1);
        CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < " + n + ")"
                            " INSERT INTO item_tags (tag_id, scope, key) SELECT t.id, 'location', 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav' FROM n, tags t;"
                            " WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < " + n + ")"
                            " INSERT INTO location_user (location, favourite, protected, updated_at) SELECT 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav', 1, 0, 1700000000000 FROM n; COMMIT;").ok);
        CHECK (a.exportJson (json).ok);
    }
    fsys::create_directories (out.parent_path());
    { std::ofstream f (out, std::ios::binary); f << json; }
    const auto bytes = json.size();
    std::string().swap (json);
    ::malloc_trim (0);
    return bytes;
}
template <class F> std::string measureChild (F&& f, long long& peakAbsMb, long long& peakAboveMb, int& ok)
{
    int pfd[2]; CHECK (::pipe (pfd) == 0);
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close (pfd[0]);
        resetPeak7();
        const long long s0 = statusKb7 ("VmRSS:");
        const bool good = f();
        const long long hw = statusKb7 ("VmHWM:");
        char buf[128]; const int n = std::snprintf (buf, sizeof buf, "%d %lld %lld", good ? 1 : 0, s0, hw);
        ssize_t ig = ::write (pfd[1], buf, (size_t) n); (void) ig;
        ::_exit (0);
    }
    ::close (pfd[1]);
    char buf[128] = {}; ssize_t n = ::read (pfd[0], buf, sizeof buf - 1); (void) n; ::close (pfd[0]);
    int st = 0; ::waitpid (pid, &st, 0);
    long long s0 = 0, hw = 0; ok = 0; std::sscanf (buf, "%d %lld %lld", &ok, &s0, &hw);
    peakAbsMb = hw / 1024; peakAboveMb = (hw - s0) / 1024;
    return "start " + std::to_string (s0 / 1024) + " MB, VmHWM " + std::to_string (hw / 1024) + " MB";
}
}

// R7-07: diagnose verifies backups up to 256 MiB in an IN-MEMORY store ("~600 MB, within the 800 MB budget", measured
// on a history-shaped backup). A backup of location-scoped data (many small rows, indexed) is the shape of a large
// library. One diagnostic verification of a ~250 MiB such backup, measured in a forked child (Release only).
TEST (ReviewR7, DiagnoseVerificationPeakOfALocationShapedBackupJustBelowItsLimit)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("Release measurement"); return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r7-07"));
    fsys::create_directories (base / "A"); fsys::create_directories (base / "D");
    const auto bytes = makeLocationBackup (base / "A", base / "D" / "backups" / "userdata-20261202T000000Z.json", 1'150'000);
    long long abs = 0, above = 0; int ok = 0;
    std::string verdict;
    const auto info = measureChild ([&] { const auto d = app::diagnose (s8 (base / "D"), 1); return d.json.find ("\"restore_check\":\"verified\"") != std::string::npos; }, abs, above, ok);
    sldt::note ("diagnose_peak", std::to_string (bytes) + " byte (" + std::to_string (bytes >> 20) + " MiB) backup: verified=" + (ok ? std::string ("yes") : std::string ("no"))
                                 + "; " + info + "; peak above start +" + std::to_string (above) + " MB; budget 800 MB");
    CHECK (bytes < ((std::size_t) 256 << 20));
    CHECK (ok == 1);
    CHECK (abs < 800);
}

// R7-08: recover accepts backups up to 448 MiB ("~760 MB"). One recover of a location-shaped backup just below the
// limit, measured in a forked child (Release only).
TEST (ReviewR7, RecoverPeakOfALocationShapedBackupJustBelowTheRestoreLimit)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("Release measurement"); return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r7-08"));
    fsys::create_directories (base / "A");
    const auto bytes = makeLocationBackup (base / "A", base / "big.json", 2'050'000);
    long long abs = 0, above = 0; int ok = 0;
    const auto info = measureChild ([&] { return app::recoverInto (s8 (base / "big.json"), s8 (base / "Restored")).ok; }, abs, above, ok);
    sldt::note ("recover_peak", std::to_string (bytes) + " byte (" + std::to_string (bytes >> 20) + " MiB) backup: recovered=" + (ok ? std::string ("yes") : std::string ("no"))
                                + "; " + info + "; peak above start +" + std::to_string (above) + " MB; budget 800 MB");
    CHECK (bytes < store::RestoreLimits {}.maxBytes);
    CHECK (ok == 1);
    CHECK (abs < 800);
}
#endif

// R7-09: JScan::members() (like mj::parse before it) checks duplicate keys by a linear search per key and collects
// EVERY key before the unknown-key check: an object with n keys costs O(n^2) string compares. A damaged/hostile file in
// backups/ that the read-only diagnostic verifies (up to 256 MiB) or that recover reads (448 MiB) holds the process
// for hours. Here ~1.4 MB (120k keys; 30k under ASan) - time of one importJson.
TEST (ReviewR7, ImportOfAnObjectWithManyKeysIsQuadratic)
{
#if defined(__SANITIZE_ADDRESS__)
    const int n = 30000;
#else
    const int n = 120000;
#endif
    const auto base = fsys::path (sldt::tempDir ("r7-09"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    std::string bad = "{";
    for (int i = 0; i < n; ++i) { bad += "\"k" + std::to_string (i) + "\":0"; bad += i + 1 < n ? "," : "}"; }
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = a.importJson (bad);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
    sldt::note ("many_keys", std::to_string (bad.size()) + " bytes, " + std::to_string (n) + " keys: " + (r.ok ? std::string ("ACCEPTED") : r.message.substr (0, 60)) + " after " + std::to_string (ms) + " ms");
    CHECK (! r.ok);
    CHECK (ms < 2000);
}
