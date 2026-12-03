// Adversarial review R6 (of 0525f99): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "sd/Sha256.h"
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
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace scanfx;
#if defined(__linux__)
#include <malloc.h>
// N20 R6-08 (author): a forked child inherits the suite's freed-but-resident heap, which a measurement would reuse
// without its RSS growing (under-reporting). Return it to the OS and reset the high-water mark before measuring.
static void sldt_resetPeak()
{
    ::malloc_trim (0);
    if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
}
#else
static void sldt_resetPeak() {}
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
// the real FakeIdentifier, with the ChangeTime it reports shifted by `skewMs` (what a file written by a machine whose
// clock differs - a NAS/SMB/NFS server, another PC writing an external drive, or this PC before a clock step - reports)
struct SkewedIdentifier : FakeIdentifier
{
    std::int64_t skewMs = 0;
    scan::IdentifyResult identify (const scan::IdentifyRequest& q) override
    {
        auto r = FakeIdentifier::identify (q);
        if (r.ctimeNs) r.ctimeNs += skewMs * 1000000;
        return r;
    }
};
struct RW6 : World
{
    store::UserData ud;
    SkewedIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW6 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 64 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    std::int64_t tagOn (const std::string& loc, int tag) { return ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE scope = 'location' AND key = ? AND tag_id = ?", { loc, (std::int64_t) tag }).value_or (-1); }
    std::string lu (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT favourite, protected FROM location_user WHERE location = ?", { loc }, r);
        if (r.empty()) return "none";
        return "fav=" + std::to_string (std::get<std::int64_t> (r[0][0])) + " prot=" + std::to_string (std::get<std::int64_t> (r[0][1]));
    }
    std::string offerList()
    {
        std::vector<store::Row> pay; ud.db().query ("SELECT id, location, reason, payload FROM reattach_offers ORDER BY id", {}, pay);
        std::string s; for (auto& p : pay) s += std::to_string (std::get<std::int64_t> (p[0])) + ":" + std::get<std::string> (p[1]) + "/" + std::get<std::string> (p[2]) + "=" + std::get<std::string> (p[3]) + " ";
        return s.empty() ? "(none)" : s;
    }
    std::string events()
    {
        std::vector<store::Row> ev; idx.db().query ("SELECT id || ' ' || kind || ' ' || coalesce(from_rel_path,'-') || '->' || rel_path || ' checked=' || coalesce(old_checked_at,'null') || ' from_event=' || coalesce(from_event,'-') FROM index_events ORDER BY id", {}, ev);
        std::string s; for (auto& e : ev) s += std::get<std::string> (e[0]) + "; ";
        return s;
    }
};
void replaceAtomically (const fsys::path& p, const std::string& bytes)
{
    const auto tmp = p.parent_path() / (".tmp-" + p.filename().string());
    writeFile (tmp, bytes); fsys::rename (tmp, p);
}
} // namespace

// R6-01: location_edits is per ROW, and location_user is ONE row holding two independent owner facts (favourite and
// protected). The owner protected the old take long ago; the take is replaced on disk; while the library still shows
// the location, the owner marks it favourite (an UPDATE of that row, after the new file appeared). takeDeparted then
// keeps the WHOLE row - including the old take's `protected` - on the new file, and offers nothing. Variant b: the
// old take was kept under another name (continuing move): it silently loses its protection as well.
TEST (ReviewR6, OldItemsProtectedFlagStaysOnTheNewFileWhenAnotherFieldOfTheRowIsEdited)
{
    RW6 W ("r6-01");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE"); writeFile (W.base / "Src" / "b.wav", "B-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    // long before the replacement: the owner protects both old takes (not favourite)
    for (auto k : { "src:a.wav", "src:b.wav" })
        CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 0, 1, 1)", { std::string (k) }).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (60));
    // a.wav: replaced (old take gone). b.wav: old take kept as kept_b.wav, a new take recorded at b.wav
    replaceAtomically (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    fsys::rename (W.base / "Src" / "b.wav", W.base / "Src" / "kept_b.wav");
    writeFile (W.base / "Src" / "b.wav", "B-NEW-TAKE-DIFFERENT");
    std::this_thread::sleep_for (std::chrono::milliseconds (60));
    // the owner marks both locations favourite (UPDATE of the existing row: only `favourite` changes)
    for (auto k : { "src:a.wav", "src:b.wav" })
        CHECK (W.ud.db().run ("UPDATE location_user SET favourite = 1, updated_at = 2 WHERE location = ?", { std::string (k) }).ok);
    const auto r = W.scan(); W.follow();
    sldt::note ("events", W.events());
    sldt::note ("state", "a.wav(new)=" + W.lu ("src:a.wav") + "; b.wav(new)=" + W.lu ("src:b.wav") + "; kept_b.wav(old take)=" + W.lu ("src:kept_b.wav")
                         + "; offers: " + W.offerList());
    CHECK (r.completed);
    // the old takes' protection was set BEFORE the replacement: it is never silently kept on the new files ...
    CHECK (W.lu ("src:a.wav").find ("prot=1") == std::string::npos);
    CHECK (W.lu ("src:b.wav").find ("prot=1") == std::string::npos);
    // ... and it is not lost: offered for a.wav's departed take, and following the kept take (or offered) for b.wav
    CHECK (W.offerList().find ("src:a.wav/replaced") != std::string::npos);
    CHECK (W.lu ("src:kept_b.wav").find ("prot=1") != std::string::npos || W.offerList().find ("\"protected\":1") != std::string::npos);
}

// R6-02: new_since is the ChangeTime the FILE SYSTEM reports (the writer's clock), location_edits.at is THIS process's
// wall clock; they are compared with a fixed 20 ms slack and an edit "after" new_since is silently KEPT on the new file.
// When the replacement was written by a clock that is behind (SMB/NFS server, another PC writing an external drive,
// or this PC's clock stepped back by time sync after the edit), an edit the owner made on the OLD item before the
// replacement is attributed to the new file and never offered. Here the writer's clock is 5 minutes behind; the owner
// tagged the old item 1 s before it was replaced.
TEST (ReviewR6, OldItemsTagIsKeptOnTheNewFileWhenTheWritersClockIsBehind)
{
    RW6 W ("r6-02");
    W.id.skewMs = -5 * 60 * 1000;
    writeFile (W.base / "Src" / "a.wav", "A-OLD");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'old-item-only')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);   // on the OLD item
    std::this_thread::sleep_for (std::chrono::milliseconds (1000));
    replaceAtomically (W.base / "Src" / "a.wav", "A-NEW-DIFFERENT");                                                // then replaced
    const auto r = W.scan(); W.follow();
    std::vector<store::Row> le; W.ud.db().query ("SELECT at FROM location_edits WHERE location = 'src:a.wav'", {}, le);
    sldt::note ("events", W.events());
    sldt::note ("state", "edit at=" + (le.empty() ? std::string ("-") : std::to_string (std::get<std::int64_t> (le[0][0]))) + "; old-item tag on the NEW a.wav="
                         + std::to_string (W.tagOn ("src:a.wav", 1)) + "; offers: " + W.offerList());
    CHECK (r.completed);
    CHECK_EQ (W.tagOn ("src:a.wav", 1), (std::int64_t) 0);                          // never kept on the new file
    CHECK (W.offerList().find ("src:a.wav/replaced") != std::string::npos);          // offered
}

// R6-02b: the same rule without any clock difference. The file was replaced (e.g. on the owner's other PC, on the
// external drive), then the drive was away: the source root is OFFLINE. Meanwhile the owner tags the location - the
// library can only show the OLD item (the new file is not even reachable). The edit is "after new_since", so when the
// drive returns it is silently kept on the new file: time is not the identity the owner edited.
TEST (ReviewR6, EditMadeWhileTheRootWasOfflineIsKeptOnTheReplacement)
{
    RW6 W ("r6-02b");
    writeFile (W.base / "Src" / "a.wav", "A-OLD");
    CHECK (W.scan().completed); W.follow();
    std::this_thread::sleep_for (std::chrono::milliseconds (60));
    replaceAtomically (W.base / "Src" / "a.wav", "A-NEW-DIFFERENT");                    // replaced elsewhere
    fsys::rename (W.base / "Src", W.base / "Src-away");                                  // the drive is away
    const auto off = W.scan();
    std::this_thread::sleep_for (std::chrono::milliseconds (60));
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'tagged-while-offline')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);   // only the old item is visible
    fsys::rename (W.base / "Src-away", W.base / "Src");                                  // the drive is back
    const auto r = W.scan(); W.follow();
    sldt::note ("events", W.events());
    sldt::note ("state", std::string ("scan while away: offline=") + (off.offline ? "1" : "0") + " error=" + off.error + "; tag on the NEW a.wav=" + std::to_string (W.tagOn ("src:a.wav", 1))
                         + "; offers: " + W.offerList());
    CHECK (off.offline);
    CHECK (r.completed);
    CHECK_EQ (W.tagOn ("src:a.wav", 1), (std::int64_t) 0);
    CHECK (W.offerList().find ("src:a.wav/replaced") != std::string::npos);
}

#ifndef _WIN32
// R6-03: R5-01's fix only requires the mount CONTAINING the target to mount "a whole filesystem" (mountinfo root "/").
// A file system mounted INSIDE a source (scanned: listBeneath crosses mount points) and bind-mounted - or mounted a
// second time - elsewhere also has root "/" there. The ".." walk from that second place never passes the source root,
// so recover "proves" a target that is inside the source (Lib/Sub/Restored) and writes the store there. Child process
// in a private mount namespace (nothing leaks to the host); the tmpfs content is checked from inside the child.
TEST (ReviewR6, RecoverThroughASecondMountOfAFileSystemInsideTheSourceWritesIntoTheSource)
{
    const auto base = fsys::path (sldt::tempDir ("r6-03"));
    fsys::create_directories (base / "Lib" / "Sub"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    fsys::create_directories (base / "Mnt");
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
        // a file system mounted inside the source (e.g. a second drive mounted into the library folder) ...
        if (::mount ("tmpfs", (base / "Lib" / "Sub").c_str(), "tmpfs", 0, "size=64m") != 0) ::_exit (93);
        writeFile (base / "Lib" / "Sub" / "inner.wav", "RIFF-inner");
        // ... and the same file system also visible elsewhere (bind of its root = mountinfo root "/")
        if (::mount ((base / "Lib" / "Sub").c_str(), (base / "Mnt").c_str(), nullptr, MS_BIND, nullptr) != 0) ::_exit (94);
        std::string mi; { std::ifstream f ("/proc/self/mountinfo"); std::string l; while (std::getline (f, l)) if (l.find (s8 (base)) != std::string::npos) mi += l + " | "; }
        const bool proven = fs::identityChainProven (s8 (base / "Mnt"));
        const auto r = app::recoverInto (backup, target);
        std::error_code ec;
        const bool created = fsys::exists (base / "Lib" / "Sub" / "Restored" / "userdata.sqlite", ec);
        std::FILE* f = std::fopen ((base / "child.txt").c_str(), "w");
        if (f) { std::fprintf (f, "chainProven=%d recover=%s %s %s ; store inside the source (Lib/Sub/Restored): %s ; mountinfo: %s", proven ? 1 : 0, r.ok ? "ok" : "refused",
                               r.error.c_str(), r.detail.substr (0, 160).c_str(), created ? "yes" : "no", mi.c_str()); std::fclose (f); }
        ::_exit (created ? 0 : r.ok ? 2 : 1);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    if (WIFEXITED (st) && WEXITSTATUS (st) >= 91 && WEXITSTATUS (st) <= 94)
    {   // N20 (disclosed): unprivileged CI cannot create mount namespaces; exercised as root (local evidence), skipped here
        sldt::skip ("cannot set up the mounts here (exit " + std::to_string (WEXITSTATUS (st)) + ": needs CAP_SYS_ADMIN)");
        return;
    }
    std::string childOut; { std::ifstream in (base / "child.txt"); std::getline (in, childOut); }
    sldt::note ("recover_via_second_mount", "child exit=" + std::to_string (WIFEXITED (st) ? WEXITSTATUS (st) : -1) + " " + childOut);
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 1);        // refused (91..94 = the test could not set up the mounts)
}
#endif

// R6-04: the diagnostic now skips backups above 48 MiB ("not_verified_here") but still picks "the newest VERIFIED
// backup" for its recovery advice - which is then an OLDER backup. The owner who follows the advice restores stale
// user data although a newer, valid (recover verifies it) backup exists: everything done between the two is lost.
TEST (ReviewR6, DiagnoseAdvisesAnOlderBackupWhenTheNewestIsAbove48MiB)
{
    const auto base = fsys::path (sldt::tempDir ("r6-04"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string older, newer;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        CHECK (m.userData().db().run ("INSERT INTO tags (name) VALUES ('made-before-the-older-backup')", {}).ok);
        std::string be; older = m.backup (be); CHECK (! older.empty());
        std::this_thread::sleep_for (std::chrono::milliseconds (1100));                 // backup names have 1 s resolution
        // a library's worth of history (26k entries x 2 KB) and a later owner edit, then the newest backup (> 48 MiB)
        CHECK (m.userData().db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 25999)"
                                       " INSERT INTO history (at, kind, payload) SELECT 1700000000000 + i, 'edit', printf ('%.2000c', 'x') FROM n; COMMIT;").ok);
        CHECK (m.userData().db().run ("INSERT INTO tags (name) VALUES ('made-after-the-older-backup')", {}).ok);
        newer = m.backup (be); CHECK (! newer.empty());
    }
    std::error_code ec;
    const auto newerBytes = fsys::file_size (base / "Data" / newer, ec);
    std::ofstream (base / "Data" / "userdata.sqlite", std::ios::binary | std::ios::trunc);   // the authority is lost
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " | ";
    sldt::note ("backups", "older=" + older + " newer=" + newer + " (" + std::to_string (newerBytes) + " bytes)");
    sldt::note ("advice", adv.substr (0, 600));
    CHECK (newerBytes > (48u << 20));
    // the advice never presents an older backup as "the newest verified backup" while a newer one exists
    // N20 (test adapted, disclosed): the advice names the NEWER backup first as the one to restore; the older verified
    // backup may follow only as the explicit fallback ("only if that fails - it lacks your later changes")
    const auto atNewer = adv.find (fsys::path (newer).filename().string()), atOlder = adv.find (fsys::path (older).filename().string());
    CHECK (atNewer != std::string::npos);
    CHECK (atOlder == std::string::npos || (atOlder > atNewer && adv.find ("only if that fails") != std::string::npos && adv.find ("only if that fails") < atOlder));
#if ! defined(__SANITIZE_ADDRESS__)
    // the newer backup is valid: recover verifies and restores it (Release only: slow under ASan)
    const auto r = app::recoverInto (s8 (base / "Data" / newer), s8 (base / "Restored"));
    sldt::note ("recover_newer", r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 120));
    CHECK (r.ok);
#endif
}

#ifndef _WIN32
// R6-05: R5-08 "fixed" by letting recover read up to RestoreLimits.maxBytes (512 MiB) while verification + restore keep
// the whole parsed JSON tree and an in-memory store (~13.5x the file, by the author's measurement). Peak of one
// recover of the 340k-location library's backup (the R5-08 shape, ~71.5 MB) in a forked child vs the 800 MB UI budget
// (recover runs in the product executable: SampleLibraryDudu --recover).
namespace
{
long long statusKb6 (const char* key)
{
    std::ifstream f ("/proc/self/status"); std::string line; const std::string k (key);
    while (std::getline (f, line)) if (line.rfind (k, 0) == 0) return std::stoll (line.substr (k.size()));
    return -1;
}
}
TEST (ReviewR6, RecoverPeakMemoryOfABackupWithinTheNewLimit)
{
#if defined(__SANITIZE_ADDRESS__)
    sldt::skip ("Release measurement (memory figures under ASan are meaningless; minutes long)");
    return;
#endif
    const auto base = fsys::path (sldt::tempDir ("r6-05"));
    fsys::create_directories (base / "A");
    std::string json;
    {
        fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
        store::UserData a; CHECK (a.open (reg, "a").ok);
        CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3')", {}).ok);
        CHECK (a.db().exec ("BEGIN; WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 339999)"
                            " INSERT INTO item_tags (tag_id, scope, key) SELECT t.id, 'location', 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav' FROM n, tags t;"
                            " WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 339999)"
                            " INSERT INTO location_user (location, favourite, protected, updated_at) SELECT 'src:Drums/Kit' || (i / 100) || '/Snare_' || i || '.wav', 1, 0, 1700000000000 FROM n; COMMIT;").ok);
        CHECK (a.exportJson (json).ok);
    }
    { std::ofstream f (base / "big-backup.json", std::ios::binary); f << json; }
    const auto bytes = json.size(); std::string().swap (json);
    int pfd[2]; CHECK (::pipe (pfd) == 0);
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::close (pfd[0]);
        sldt_resetPeak();   // N20 R6-08: freed heap inherited from the suite returned to the OS, VmHWM reset
            const long long s0 = statusKb6 ("VmRSS:");
        const auto r = app::recoverInto (s8 (base / "big-backup.json"), s8 (base / "Restored"));
        const long long hw = statusKb6 ("VmHWM:");
        char buf[256]; const int n = std::snprintf (buf, sizeof buf, "%d %lld %lld", r.ok ? 1 : 0, s0, hw);
        ssize_t ig = ::write (pfd[1], buf, (size_t) n); (void) ig;
        ::_exit (0);
    }
    ::close (pfd[1]);
    char buf[256] = {}; ssize_t n = ::read (pfd[0], buf, sizeof buf - 1); (void) n; ::close (pfd[0]);
    int st = 0; ::waitpid (pid, &st, 0);
    int ok = 0; long long s0 = 0, hw = 0; std::sscanf (buf, "%d %lld %lld", &ok, &s0, &hw);
    const long long peakMb = (hw - s0) / 1024, mib = (long long) (bytes >> 20);
    sldt::note ("recover_peak", std::to_string (bytes) + " byte backup: recovered=" + (ok ? std::string ("yes") : std::string ("no")) + " peak +" + std::to_string (peakMb)
                                + " MB above start (start " + std::to_string (s0 / 1024) + " MB); UI budget 800 MB; RestoreLimits.maxBytes "
                                + std::to_string (store::RestoreLimits {}.maxBytes >> 20) + " MiB (~" + std::to_string (mib ? peakMb * (long long) (store::RestoreLimits {}.maxBytes >> 20) / mib : 0)
                                + " MB at the limit, same shape)");
    CHECK (ok == 1);
    CHECK (peakMb < 800);
}
#endif

// R6-06: streamTable pages with "rowid > ?" starting at INT64_MIN, so a row whose rowid IS INT64_MIN is never read:
// the backup silently omits it (its manifest is computed without it, so the backup "verifies"), and the restore's own
// re-hash skips it too. The former tree writer (SELECT * ... ORDER BY rowid) included it.
TEST (ReviewR6, ExportOmitsARowWhoseRowidIsInt64Min)
{
    const auto base = fsys::path (sldt::tempDir ("r6-06"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.db().run ("INSERT INTO saved_searches (id, name, query, created_at) VALUES (-9223372036854775807 - 1, 'lowest', 'q', 1), (5, 'normal', 'q', 1)", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    sldt::note ("export_has", std::string ("lowest=") + (json.find ("lowest") != std::string::npos ? "yes" : "no") + " normal=" + (json.find ("normal") != std::string::npos ? "yes" : "no"));
    CHECK (json.find ("lowest") != std::string::npos);
}

// N20 R6-05 (author): the streaming import keeps the whole-document parser's strictness
TEST (ReviewR6, StreamingImportRefusesMalformedBackups)
{
    const auto base = fsys::path (sldt::tempDir ("r6-strict"));
    fsys::create_directories (base / "A");
    fs::RootRegistry reg; CHECK (reg.add ("a", s8 (base / "A"), fs::RootKind::Data).ok);
    store::UserData a; CHECK (a.open (reg, "a").ok);
    CHECK (a.db().run ("INSERT INTO tags (id, name) VALUES (1, 'x')", {}).ok);
    std::string json; CHECK (a.exportJson (json).ok);
    int n = 0;
    auto refused = [&] (const std::string& bad, const char* what)
    {
        store::UserData b; CHECK (b.open (reg, "a", "s" + std::to_string (++n) + ".sqlite").ok);
        const auto r = b.importJson (bad);
        sldt::note (what, r.ok ? std::string ("ACCEPTED") : r.message.substr (0, 80));
        return ! r.ok;
    };
    { store::UserData b; CHECK (b.open (reg, "a", "good.sqlite").ok); CHECK (b.importJson (json).ok); }
    const auto at = json.find ("\"tags\":{");
    CHECK (at != std::string::npos);
    CHECK (refused (json + " x", "trailing_text"));
    CHECK (refused ("{\"format\":\"sld-userdata-backup\"," + json.substr (1), "duplicate_top_key"));
    CHECK (refused (std::string (json).insert (json.size() - 1, ",\"extra\":1"), "unknown_top_key"));
    std::string dupTable = json; dupTable.insert (at, "\"tags\":{\"columns\":[],\"rows\":[]},");
    CHECK (refused (dupTable, "duplicate_table"));
    std::string trailingComma = json; { const auto r = trailingComma.find ("\"rows\":[[1,\"x\"]"); CHECK (r != std::string::npos); trailingComma.insert (r + 16, ","); }
    CHECK (refused (trailingComma, "trailing_comma_in_rows"));
    std::string badRow = json; { const auto r = badRow.find ("[1,\"x\"]"); badRow.replace (r, 7, "[1,x]"); }
    CHECK (refused (badRow, "bad_row_token"));
    // N20 R7-09 (corrected): the earlier splice was malformed (refused for that, not for its stated reason). A correctly
    // reordered table ("rows" before "columns") is the same data; like the former whole-document parse, it is accepted.
    std::string reordered = json;
    {
        const auto t0 = reordered.find ("\"tags\":{\"columns\":");
        CHECK (t0 != std::string::npos);
        const auto cb = t0 + 8, ce = reordered.find ("],\"rows\":", cb) + 1;          // "columns":[...]
        const auto rb = ce + 1, re = reordered.find ("]]}", rb) + 2;                   // "rows":[...]
        const std::string cols = reordered.substr (cb, ce - cb), rows = reordered.substr (rb, re - rb);
        reordered.replace (cb, re - cb, rows + "," + cols);
    }
    { store::UserData b; CHECK (b.open (reg, "a", "reordered.sqlite").ok); const auto r = b.importJson (reordered); sldt::note ("keys_reordered", r.ok ? "accepted" : r.message); CHECK (r.ok); }
}

// N20 R6 (author): the rule that replaces R5-02's time split. Rename-away + new file at the old name:
//  - data the library had CHECKED (an edit, then a scan, then the disk change) follows the old item automatically;
//  - data edited after the last check is OFFERED at the moved old item (it may have been meant for the new file);
//  - nothing stays on the new file, nothing is lost.
TEST (ReviewR6, UncheckedEditsAreOfferedAtTheMovedItem)
{
    RW6 W ("r6-rule");
    writeFile (W.base / "Src" / "a.wav", "A-OLD-TAKE");
    CHECK (W.scan().completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO tags (id, name) VALUES (1, 'checked'), (2, 'unchecked')", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', 'src:a.wav')", {}).ok);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.scan().completed); W.follow();                                   // the library checks a.wav: still the old take
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (W.ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (2, 'location', 'src:a.wav')", {}).ok);   // after the check
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "kept_a.wav");
    writeFile (W.base / "Src" / "a.wav", "A-NEW-TAKE-DIFFERENT");
    const auto r = W.scan(); CHECK (r.completed); W.follow();
    sldt::note ("state", "moved=" + std::to_string (r.moved) + " kept: tag1=" + std::to_string (W.tagOn ("src:kept_a.wav", 1)) + " tag2=" + std::to_string (W.tagOn ("src:kept_a.wav", 2))
                         + "; new a.wav: tag1=" + std::to_string (W.tagOn ("src:a.wav", 1)) + " tag2=" + std::to_string (W.tagOn ("src:a.wav", 2)) + "; offers: " + W.offerList());
    CHECK_EQ (r.moved, (std::int64_t) 1);
    CHECK_EQ (W.tagOn ("src:kept_a.wav", 1), (std::int64_t) 1);               // checked: follows
    CHECK_EQ (W.tagOn ("src:kept_a.wav", 2), (std::int64_t) 0);               // unchecked: not applied...
    CHECK (W.offerList().find ("src:a.wav/edited_since_last_check") != std::string::npos);   // ...offered where it was made (N20 R8)
    CHECK (W.offerList().find ("\"tags\":[2]") != std::string::npos);
    CHECK_EQ (W.tagOn ("src:a.wav", 1) + W.tagOn ("src:a.wav", 2), (std::int64_t) 0);   // nothing kept on the new file
}
