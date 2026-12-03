// Adversarial review R20 (of 9d4b460): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "audition/Audition.h"
#include "sqlite3.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#ifndef _WIN32
#include <csignal>
#include <malloc.h>
#include <unistd.h>
#include <sys/wait.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct RW20 : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit RW20 (const std::string& tag, const fsys::path& existing = {}) : World (tag, existing)
    {
        fsys::create_directories (base / "SrcB");
        CHECK (reg.add ("srcb", s8 (base / "SrcB"), fs::RootKind::Source).ok);
        CHECK (ud.open (reg, "data").ok);
    }
    scan::ScanReport scan (const std::string& root, std::function<void (const char*)> point = {}, const std::atomic<bool>* cancel = nullptr)
    {
        scan::ScanOptions o; o.threads = 2; o.batchSize = 64; o.testPoint = std::move (point); o.externalCancel = cancel;
        return sc.scanRoot (root, o);
    }
    scan::FollowReport follow() { scan::FollowReport f; const auto r = scan::applyIndexEvents (ud, idx, f); CHECK (r.ok); if (! r.ok) sldt::note ("follow_error", r.message); return f; }
    std::string userRow (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT favourite, protected FROM location_user WHERE location = ?", { loc }, r);
        if (r.empty()) return "(none)";
        return "fav=" + std::to_string (std::get<std::int64_t> (r[0][0])) + " prot=" + std::to_string (std::get<std::int64_t> (r[0][1]));
    }
    std::string offersAt (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT reason FROM reattach_offers WHERE location = ? ORDER BY id", { loc }, r);
        std::string s; for (auto& x : r) s += std::get<std::string> (x[0]) + " ";
        return s.empty() ? "(none)" : s;
    }
    std::string eventSummary (std::int64_t from)
    {
        std::vector<store::Row> ev; idx.db().query ("SELECT id, kind, root_id, rel_path, scan_root, generation FROM index_events WHERE id >= ? ORDER BY id", { from }, ev);
        std::string s;
        for (auto& e : ev) s += std::to_string (std::get<std::int64_t> (e[0])) + ":" + std::get<std::string> (e[1]) + " " + std::get<std::string> (e[2]) + ":" + std::get<std::string> (e[3])
                                + " (scan " + std::get<std::string> (e[4]) + "/" + std::to_string (std::get<std::int64_t> (e[5])) + ") | ";
        return s;
    }
};
} // namespace

// R20-01: applyIndexEvents takes the next 2000 events (ORDER BY id LIMIT 2000) and then "extends to the end of the last
// scan's events": every later event of the scan that owns event #2000 (same scan_root + generation, id > #2000) is
// appended. Events of OTHER scans whose ids lie between #2000 and those appended events are NOT in the chunk - but the
// chunk's exactly-once marker is set to ev.back() (the highest appended id), so those events are skipped for ever.
// A scan's events are not contiguous whenever a generation is RESUMED after another root's scan has written events
// (a scan stopped by an offline drive, a disk-full error or a kill, then resumed in a later pass) and the events of
// both are applied together (the apply at the end of the earlier pass did not complete, e.g. SQLITE_FULL on the same
// disk - Main.cpp ignores the apply's result). The skipped 'replaced' event leaves the departed item's favourite /
// protected flag on the NEW file, silently and permanently (hard property 2); a skipped 'moved' event strands the data.
// Sequence: root A has 2000 replaced files in A/a and one in A/b; root B has z.wav (owner data: favourite + protected).
//   pass 1: A is scanned through A/a (2000 'replaced' events, ids 1..2000) and stops before A/b (cancelled here, as an
//           interrupted scan); B is scanned (z.wav replaced: event 2001). The apply of pass 1 does not complete.
//   pass 2: A resumes its open generation: A/b's file is replaced (event 2002). Apply.
// Required: B:z.wav's old data is offered (or at least not on the new file) - every event is applied exactly once.
TEST (ReviewR20, ChunkExtensionSkipsAnotherScansEventsForEver)
{
    RW20 W ("r20-01");
    const int N = 2000;
    for (int i = 0; i < N; ++i) writeFile (W.base / "Src" / "a" / ("s" + std::to_string (i) + ".wav"), "ORIGINAL-A-" + std::to_string (i));
    writeFile (W.base / "Src" / "b" / "q.wav", "ORIGINAL-Q");
    writeFile (W.base / "SrcB" / "z.wav", "ORIGINAL-Z");
    CHECK (W.scan ("src").completed); CHECK (W.scan ("srcb").completed); W.follow();
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('srcb:z.wav', 1, 1, 1)", {}).ok);   // the OLD z.wav: favourite + protected
    std::this_thread::sleep_for (std::chrono::milliseconds (30));
    // the owner replaces the files (new files under the same names - e.g. an updated sample pack)
    for (int i = 0; i < N; ++i) { const auto p = W.base / "Src" / "a" / ("s" + std::to_string (i) + ".wav"); fsys::remove (p); writeFile (p, "UPDATED-A-" + std::to_string (i)); }
    { const auto p = W.base / "Src" / "b" / "q.wav"; fsys::remove (p); writeFile (p, "UPDATED-Q"); }
    { const auto p = W.base / "SrcB" / "z.wav"; fsys::remove (p); writeFile (p, "A-DIFFERENT-TAKE-Z"); }
    const auto firstNew = W.idx.db().scalarInt ("SELECT coalesce (max (id), 0) FROM index_events").value_or (0) + 1;
    // pass 1: A stops before A/b (third directory listed: '', 'a', 'b')
    std::atomic<bool> stop { false }; int lists = 0;
    const auto r1 = W.scan ("src", [&] (const char* p) { if (std::string (p) == "before_list" && ++lists == 3) stop.store (true); }, &stop);
    sldt::note ("pass1_A", std::string (r1.completed ? "completed" : r1.cancelled ? "interrupted" : "other: " + r1.error));
    CHECK (r1.cancelled);
    CHECK (W.scan ("srcb").completed);
    // (the apply at the end of pass 1 did not complete)
    // pass 2
    const auto r2 = W.scan ("src");
    CHECK (r2.completed);
    CHECK (W.scan ("srcb").completed);
    W.follow();
    sldt::note ("events_after_the_first_2000", W.eventSummary (firstNew + N - 2));
    sldt::note ("user_at_new_z", W.userRow ("srcb:z.wav"));
    sldt::note ("offers_at_z", W.offersAt ("srcb:z.wav"));
    std::vector<store::Row> mk; W.ud.db().query ("SELECT value FROM settings WHERE key = 'index_events_applied'", {}, mk);
    sldt::note ("marker", mk.empty() ? std::string ("(none)") : std::get<std::string> (mk[0][0]));
    CHECK_EQ (W.userRow ("srcb:z.wav"), std::string ("(none)"));                 // never silently on the replacement
    CHECK (W.offersAt ("srcb:z.wav").find ("replaced") != std::string::npos);    // offered instead
}

// R20-02: N20 R19-02 turned SQLite's cache spilling OFF on every store connection, so every page a transaction changes
// stays in the UI process's page cache until COMMIT ("transactions are bounded: 2000-event chunks, scan batches"). Two
// product transactions are NOT bounded by anything but the library size:
//  - the scan's completion transaction (Scanner.cpp "before_complete"): every move of the scan is paired, recorded as an
//    index event and its rows updated in ONE transaction - a renamed top folder of a source = one event per file;
//  - applyIndexEvents: a chunk is extended to the END of the last scan's events (disclosed), so the same rename is
//    applied to the user data in ONE transaction (all location rows removed and re-inserted), plus the in-memory
//    `moves` vector holding every moved location's data.
// Both run in the UI process (scan thread / message thread; budget 800 MB). Measured in a forked child at the stated
// L0b scale (100 000 files; R20_N / R20_TAGS override) for an owner who tagged the files (location-scoped data, as the
// R19 reviewer's own fixture: favourite + tags per file - 10 tags keep the store at ~240 MB, below the 256 MB bootstrap
// limit), with the UI process's audition cache full (256 MB, as after auditioning in Discover - the apply runs in the
// same process); the same run with spilling ON as the control. The JUCE window itself is NOT included (bare child).
// Required: the UI-process peak of each step stays within 800 MB.
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
namespace
{
long long statusKb20 (const char* key)
{
    std::FILE* f = std::fopen ("/proc/self/status", "r"); if (! f) return -1;
    char line[256]; long long v = -1; const size_t kl = std::strlen (key);
    while (std::fgets (line, sizeof line, f)) if (std::strncmp (line, key, kl) == 0) { v = std::atoll (line + kl); break; }
    std::fclose (f); return v;
}
void resetPeak20() { ::malloc_trim (0); if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); } }
// runs in a forked child: scan of the renamed source, then the apply; prints "scanMB applyMB rssStartMB moved"
std::string measureRename (const fsys::path& base, const std::string& dataDir, bool spillOn)
{
    const auto out = base / ("measure-" + std::string (spillOn ? "on" : "off") + ".txt");
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        fs::RootRegistry reg;
        if (! reg.add ("data", s8 (base / dataDir), fs::RootKind::Data).ok || ! reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok) ::_exit (2);
        store::Index idx; store::UserData ud;
        if (! idx.open (reg, "data").ok || ! ud.open (reg, "data").ok) ::_exit (3);
        if (spillOn) { idx.db().exec ("PRAGMA cache_spill=ON"); ud.db().exec ("PRAGMA cache_spill=ON"); }
        FakeIdentifier id; scan::Scanner sc (idx, reg, id);
        resetPeak20(); const long long s0 = statusKb20 ("VmRSS:");
        scan::ScanOptions o; o.threads = 2; o.batchSize = 256;
        const auto r = sc.scanRoot ("src", o);
        const long long hwScan = statusKb20 ("VmHWM:");
        // the UI process's audition cache as the owner leaves it after auditioning in Discover: full (its 256 MB budget)
        audition::Cache cache;
        for (int k = 0; cache.bytes() + (300u << 10) < cache.budget(); ++k)
        {
            auto c = std::make_shared<audition::Chunk>(); c->rate = 48000; c->channels = 2; c->frames = audition::kChunkFrames; c->totalFrames = 1 << 20;
            c->pcm.assign ((size_t) audition::kChunkFrames * 2, 0.25f);
            cache.put ("content-" + std::to_string (k), 0, c);
        }
        resetPeak20(); const long long a0 = statusKb20 ("VmRSS:");
        static std::chrono::steady_clock::time_point lastCommit;
        sqlite3_commit_hook (ud.db().raw(), [] (void*) -> int { lastCommit = std::chrono::steady_clock::now(); return 0; }, nullptr);
        const auto t0 = std::chrono::steady_clock::now();
        scan::FollowReport f; const auto ar = scan::applyIndexEvents (ud, idx, f);
        const auto t1 = std::chrono::steady_clock::now();
        const long long hwApply = statusKb20 ("VmHWM:");
        std::error_code ec; const auto walMb = (long long) (fsys::file_size (base / dataDir / "userdata.sqlite-wal", ec) >> 20);
        std::ofstream (out) << hwScan / 1024 << " " << hwApply / 1024 << " " << s0 / 1024 << " " << a0 / 1024 << " " << r.moved << " " << f.moved << " " << (ar.ok ? "ok" : ar.message) << " " << (r.completed ? "completed" : r.error)
                            << " apply_ms=" << std::chrono::duration_cast<std::chrono::milliseconds> (t1 - t0).count()
                            << " last_commit_write_ms=" << std::chrono::duration_cast<std::chrono::milliseconds> (t1 - lastCommit).count() << " userdata_wal_mb_after=" << walMb << " audition_cache_mb=" << (cache.bytes() >> 20) << "\n";
        ::_exit (0);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    std::ifstream in (out); std::string l; std::getline (in, l);
    return l.empty() ? "child failed (status " + std::to_string (st) + ")" : l;
}
} // namespace
#endif

TEST (ReviewR20, UnboundedTransactionsWithSpillingOffExceedTheUiBudget)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const int N = std::getenv ("R20_N") ? std::atoi (std::getenv ("R20_N")) : 100000;
    const int K = std::getenv ("R20_TAGS") ? std::atoi (std::getenv ("R20_TAGS")) : 10;
    const auto base = fsys::path (sldt::tempDir ("r20-02"));
    auto rel = [] (int i) { return "Pack/d" + std::to_string (i / 100) + "/f" + std::to_string (i) + ".wav"; };
    for (int i = 0; i < N; ++i) writeFile (base / "Src" / rel (i), "SAMPLE-" + std::to_string (i));
    {
        RW20 W ("unused", base);
        scan::ScanOptions o; o.threads = 2; o.batchSize = 256;
        CHECK (W.sc.scanRoot ("src", o).completed); W.follow();
        auto& u = W.ud.db();
        CHECK (u.exec ("BEGIN").ok);
        for (int t = 1; t <= K; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
        for (int i = 0; i < N; ++i)
        {
            const std::string loc = "src:" + rel (i);
            u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
            for (int t = 1; t <= K; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
        }
        CHECK (u.exec ("COMMIT").ok);
        W.ud.db().checkpoint(); W.idx.db().checkpoint();
    }
    std::error_code ec;
    sldt::note ("userdata_mb", std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20));
    sldt::note ("index_mb", std::to_string (fsys::file_size (base / "Data" / "index.sqlite", ec) >> 20));
    fsys::rename (base / "Src" / "Pack", base / "Src" / "Pack (2026)");                 // the owner renames the top folder
    fsys::copy (base / "Data", base / "DataCtl", fsys::copy_options::recursive, ec);    // the same state for the control
    const auto off = measureRename (base, "Data", false);
    const auto on = measureRename (base, "DataCtl", true);
    sldt::note ("product_spill_off", "scanHWM_MB applyHWM_MB rssBeforeScan rssBeforeApply moves followed: " + off);
    sldt::note ("control_spill_on", "scanHWM_MB applyHWM_MB rssBeforeScan rssBeforeApply moves followed: " + on);
    long long scanMb = 0, applyMb = 0; std::sscanf (off.c_str(), "%lld %lld", &scanMb, &applyMb);
    CHECK (scanMb > 0 && applyMb > 0);
    CHECK (scanMb <= 800);
    CHECK (applyMb <= 800);
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux measurement (forked child, VmHWM)");
#endif
}

// R20-03: audition::Player::deviceRate_ is a plain double. prepare() writes it - called from
// AuditionOut::audioDeviceAboutToStart, i.e. whenever JUCE (re)starts the audio device: the owner switches the output
// device or its sample rate, headphones are plugged in - while the feeder thread reads it in feedLoop
// (ratio_.store (c.rate / deviceRate_)) for the item being started. No lock or atomic orders the two: a data race
// (undefined behaviour; at best the item plays at the old device's ratio). prepare() also re-assigns scratch_ without
// synchronisation. The child plays items from the cache (no worker needed) with an audio thread rendering, while the
// main thread re-prepares the player as a device restart does. Required: no data race (ThreadSanitizer is silent).
#ifndef _WIN32
namespace
{
int (*prevR20Child) (int, char**) = nullptr;
int r20Child (int argc, char** argv)
{
    if (argc >= 3 && std::string (argv[2]) == "r20-prepare-while-feeding")
    {
        worker::WorkerPool pool (SLD_TEST_WORKER_EXE);
        audition::Cache cache; audition::Auditioner a (pool, cache);
        audition::Player p (a);
        p.prepare (48000, 512);
        audition::Item it; it.contentHash = std::string (64, 'c'); it.rootId = "src"; it.rel = "x.wav"; it.size = 1000; it.mtimeNs = 1;
        auto ch = std::make_shared<audition::Chunk>(); ch->rate = 44100; ch->channels = 2; ch->frames = 256; ch->totalFrames = 256; ch->start = 0;
        ch->pcm.assign (512, 0.1f);
        cache.put (audition::cacheKey (it), 0, ch);
        std::atomic<bool> stop { false };
        std::thread audio ([&] { float l[512], r[512]; float* o[2] = { l, r }; while (! stop.load()) { p.render (o, 2, 512); std::this_thread::sleep_for (std::chrono::microseconds (200)); } });
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds (1500);
        int n = 0;
        while (std::chrono::steady_clock::now() < until)
        {
            p.play (it);                                                     // the owner arrows through Discover
            std::this_thread::sleep_for (std::chrono::milliseconds (3));
            p.prepare ((n++ % 2) ? 44100 : 48000, 512);                      // the device restarts (new rate)
        }
        stop.store (true); audio.join();
        std::fprintf (stderr, "R20-CHILD: plays=%d state=%s\n", n, p.status().state.c_str());
        return 0;
    }
    return prevR20Child ? prevR20Child (argc, argv) : 64;
}
struct InstallR20Child { InstallR20Child() { prevR20Child = sldt::childEntry; sldt::childEntry = &r20Child; } } installR20Child;
} // namespace
#endif

TEST (ReviewR20, PlayerDeviceRateIsWrittenAndReadWithoutSynchronisation)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r20-03"));
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r20-prepare-while-feeding 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    std::string summary, race; { std::ifstream f (log); std::string l; while (std::getline (f, l)) { if (l.find ("R20-CHILD:") != std::string::npos || l.find ("SUMMARY:") != std::string::npos) summary += l + " | "; if (race.empty() && l.find ("Audition.cpp") != std::string::npos) race = l; } }
    sldt::note ("child_exit", std::to_string (rc));
    sldt::note ("child_summary", summary.empty() ? std::string ("(none)") : summary);
    sldt::note ("first_audition_frame", race.empty() ? std::string ("(none)") : race);
    CHECK (summary.find ("ThreadSanitizer") == std::string::npos);
#if defined(__SANITIZE_THREAD__)
    CHECK (rc == 0);
#endif
#else
    sldt::skip ("POSIX child fixture");
#endif
}

// R20-04: R19-02 keeps uncommitted pages out of the WAL until COMMIT and discloses "a kill during the commit write
// itself" as a narrow remaining case. With spilling OFF the commit of applyIndexEvents writes EVERY changed page of the
// transaction at once - and that transaction is unbounded (a chunk extends to the end of the last scan's events): after
// an ordinary top-folder rename at the stated scale it is ~1.1-1.5 s of frame writes (R20-02 measured
// last_commit_write_ms=1156..1551 at 100 000 files), while the whole apply holds the MESSAGE thread for ~27-34 s (the
// window freezes; on Windows it is flagged "Not responding" and the owner's natural reaction is "End task"). A kill in
// that commit write leaves a WAL ending in frames without a commit, which the bootstrap refuses at every start
// (wal_unverifiable); diagnose then says "keep the folder and ask for help". The owner is locked out of an intact
// library by a kill the app's own freeze invites. Here: the same rename at 40 000 files; the process is killed 100 ms
// into the commit of the apply. Required: the app starts with the committed user data (SQLite itself recovers it).
#ifndef _WIN32
TEST (ReviewR20, KillDuringTheLongCommitOfALargeApplyLocksTheOwnerOut)
{
    const int N = std::getenv ("R20_KILL_N") ? std::atoi (std::getenv ("R20_KILL_N")) : 40000, K = 10;
    const auto base = fsys::path (sldt::tempDir ("r20-04"));
    auto rel = [] (int i) { return "Pack/d" + std::to_string (i / 100) + "/f" + std::to_string (i) + ".wav"; };
    for (int i = 0; i < N; ++i) writeFile (base / "Src" / rel (i), "SAMPLE-" + std::to_string (i));
    std::string srcId;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Src")).ok);
        for (auto& r : m.roots()) if (r.kind == "source") srcId = r.id;
    }
    auto openReg = [&] (fs::RootRegistry& reg) { return reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok && reg.add (srcId, s8 (base / "Src"), fs::RootKind::Source).ok; };
    {
        fs::RootRegistry reg; CHECK (openReg (reg));
        store::Index idx; store::UserData ud; CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok);
        FakeIdentifier id; scan::Scanner sc (idx, reg, id);
        scan::ScanOptions o; o.threads = 2; o.batchSize = 256;
        CHECK (sc.scanRoot (srcId, o).completed);
        { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); }
        auto& u = ud.db();
        CHECK (u.exec ("BEGIN").ok);
        for (int t = 1; t <= K; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
        for (int i = 0; i < N; ++i)
        {
            const std::string loc = srcId + ":" + rel (i);
            u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
            for (int t = 1; t <= K; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
        }
        CHECK (u.exec ("COMMIT").ok);
        u.checkpoint();
        fsys::rename (base / "Src" / "Pack", base / "Src" / "Pack (2026)");           // the owner renames the top folder
        CHECK (sc.scanRoot (srcId, o).completed);                                     // the pass; its apply follows (below)
        idx.db().checkpoint();
    }
    const pid_t pid = ::fork();
    if (pid == 0)
    {   // the UI process applying the pass's events; killed 100 ms into the COMMIT
        fs::RootRegistry reg; if (! openReg (reg)) ::_exit (2);
        store::Index idx; store::UserData ud; if (! idx.open (reg, "data").ok || ! ud.open (reg, "data").ok) ::_exit (3);
        sqlite3_commit_hook (ud.db().raw(), [] (void*) -> int
        {
            std::thread ([] { std::this_thread::sleep_for (std::chrono::milliseconds (100)); ::kill (::getpid(), SIGKILL); }).detach();
            return 0;
        }, nullptr);
        scan::FollowReport f; (void) scan::applyIndexEvents (ud, idx, f);
        ::_exit (4);                                                                  // the commit finished within 100 ms
    }
    int st = 0; ::waitpid (pid, &st, 0);
    sldt::note ("child", WIFSIGNALED (st) ? "killed by signal " + std::to_string (WTERMSIG (st)) : "exited " + std::to_string (WEXITSTATUS (st)) + " (the commit was faster than 100 ms)");
    std::error_code ec;
    sldt::note ("userdata_wal_bytes_after_kill", std::to_string ((long long) fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec)));
    {   // what SQLite itself recovers (a copy): the last committed state
        fsys::create_directories (base / "Sq"); for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal" }) fsys::copy_file (base / "Data" / f, base / "Sq" / f, ec);
        sqlite3* db = nullptr; std::string n = "?";
        if (sqlite3_open_v2 (s8 (base / "Sq" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
        { sqlite3_stmt* s = nullptr; if (sqlite3_prepare_v2 (db, "SELECT (SELECT count(*) FROM location_user) || ' locations, integrity ' || (SELECT * FROM pragma_quick_check)", -1, &s, nullptr) == SQLITE_OK && sqlite3_step (s) == SQLITE_ROW) n = (const char*) sqlite3_column_text (s, 0); sqlite3_finalize (s); }
        sqlite3_close (db);
        sldt::note ("sqlite_recovers", n);
    }
    const auto diag = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : diag.advice) adv += a + " || ";
    sldt::note ("diagnose_advice", adv);
    app::AppModel m; std::string err;
    const bool opened = m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err);
    sldt::note ("open", opened ? std::string ("opened") : "refused: " + err);
    CHECK (WIFSIGNALED (st));
    CHECK (opened);                                                                   // the committed library, not a lock-out
    fsys::remove_all (base, ec);
}
#endif

// R20 probe (UI/background interplay): what the shell's UI thread may do while MainView's scan thread runs
// AppModel::scanSource - Back up user data (enabled during a scan), Discover queries, audition item lookups, prefetch,
// root listing, worker status - all at once, under ThreadSanitizer in a child. Required: no data race, no crash, and
// the scan completes.
#ifndef _WIN32
namespace
{
std::string wav16 (int frames, int seed)
{
    auto le = [] (std::string& s, std::uint32_t v, int n) { for (int i = 0; i < n; ++i) s += (char) ((v >> (8 * i)) & 0xff); };
    std::string s = "RIFF"; le (s, 36 + (std::uint32_t) frames * 4, 4); s += "WAVEfmt "; le (s, 16, 4); le (s, 1, 2); le (s, 2, 2); le (s, 44100, 4); le (s, 44100 * 4, 4); le (s, 4, 2); le (s, 16, 2);
    s += "data"; le (s, (std::uint32_t) frames * 4, 4);
    for (int i = 0; i < frames * 2; ++i) le (s, (std::uint32_t) (std::int16_t) (((i * 37 + seed * 101) % 2000) - 1000), 2);
    return s;
}
int (*prevR20bChild) (int, char**) = nullptr;
int r20bChild (int argc, char** argv)
{
    if (argc >= 4 && std::string (argv[2]) == "r20-ui-during-scan")
    {
        const fsys::path base (argv[3]);
        app::AppModel m; std::string err;
        // the non-JUCE test worker cannot decode; R20_WORKER_EXE names a product worker (e.g. the JUCE build's exe)
        const std::string exe = std::getenv ("R20_WORKER_EXE") ? std::getenv ("R20_WORKER_EXE") : SLD_TEST_WORKER_EXE;
        if (! m.open (s8 (base / "Data"), exe, err)) { std::fprintf (stderr, "R20-CHILD: open %s\n", err.c_str()); return 2; }
        if (! m.addSource (s8 (base / "Src")).ok) return 3;
        std::string id; for (auto& r : m.roots()) if (r.kind == "source") id = r.id;
        std::atomic<bool> done { false }; std::string summary;
        m.beginIndexing();
        auto failedDetails = [&]
        {
            std::string d; sqlite3* db = nullptr;
            if (sqlite3_open_v2 (s8 (base / "Data" / "index.sqlite").c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK)
            {
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2 (db, "SELECT rel_path, state, detail FROM files WHERE state <> 'present'", -1, &st, nullptr) == SQLITE_OK)
                    while (sqlite3_step (st) == SQLITE_ROW) d += std::string ((const char*) sqlite3_column_text (st, 0)) + "=" + (const char*) sqlite3_column_text (st, 1) + " (" + (sqlite3_column_text (st, 2) ? (const char*) sqlite3_column_text (st, 2) : "") + ") ";
                sqlite3_finalize (st);
            }
            sqlite3_close (db);
            return d.empty() ? std::string ("none") : d;
        };
        std::thread scanThread ([&] { for (int pass = 0; pass < 2; ++pass) { const auto r = m.scanSource (id); summary += "not present after pass " + std::to_string (pass + 1) + ": " + failedDetails() + " ; "; summary += std::string (r.completed ? "completed " : "not completed: " + r.error + " ") + std::to_string (r.identified) + " (unchanged " + std::to_string (r.unchanged) + ", unsupported " + std::to_string (r.unsupported) + ", failed " + std::to_string (r.failed) + ", quarantined " + std::to_string (r.quarantined) + ", files " + std::to_string (r.files) + ") | "; } done.store (true); });
        int ui = 0, backups = 0, auditioned = 0;
        while (! done.load())
        {
            app::AppModel::DiscoverFilter f; f.text = std::to_string (ui % 10);
            (void) m.discoverCount (f);
            const auto page = m.discoverPage (f, 0, 20);
            std::vector<audition::Item> next;
            for (auto& d : page) { audition::Item it; std::string e; if (m.auditionItem (d.id, it, e)) next.push_back (it); }
            if (! next.empty()) { m.auditioner().prefetch (next); const auto fr = m.auditioner().fetch (next[0], 0, audition::kFirstChunkFrames, 200); auditioned += fr.status == audition::Fetch::Ok; }
            (void) m.roots();
            if (ui % 25 == 0) { std::string be; backups += ! m.backup (be).empty(); }
            ++ui;
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        scanThread.join();
        const auto fr = m.applyIndexEvents();
        std::fprintf (stderr, "R20-CHILD: ui_iterations=%d backups=%d auditioned=%d scans=%s\n", ui, backups, auditioned, summary.c_str());
        return 0;
    }
    return prevR20bChild ? prevR20bChild (argc, argv) : 64;
}
struct InstallR20bChild { InstallR20bChild() { prevR20bChild = sldt::childEntry; sldt::childEntry = &r20bChild; } } installR20bChild;
} // namespace

TEST (ReviewR20, ProbeUiThreadActionsDuringAScanAreRaceFree)
{
    if (! std::getenv ("R20_WORKER_EXE")) { sldt::skip ("needs R20_WORKER_EXE (a decoding product worker)"); return; }
    const auto base = fsys::path (sldt::tempDir ("r20-probe"));
    for (int i = 0; i < 400; ++i) writeFile (base / "Src" / ("d" + std::to_string (i % 7)) / ("s" + std::to_string (i) + ".wav"), wav16 (2000 + i, i));
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r20-ui-during-scan \"" + s8 (base) + "\" 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    std::string summary; { std::ifstream f (log); std::string l; while (std::getline (f, l)) if (l.find ("R20-CHILD:") != std::string::npos || l.find ("SUMMARY:") != std::string::npos) summary += l + " | "; }
    sldt::note ("child_exit", std::to_string (rc));
    sldt::note ("child_summary", summary.empty() ? std::string ("(none)") : summary);
    CHECK (rc == 0);
    CHECK (summary.find ("Sanitizer") == std::string::npos);
    CHECK (summary.find ("completed 400") != std::string::npos);
}
#endif

// R20 probe 2: indexing while the owner auditions at a human pace (one new sample per `R20_AUD_MS`, default 1000 ms;
// no prefetch storm), versus the same indexing alone. Reports durations and files left failed.
#ifndef _WIN32
TEST (ReviewR20, ProbeIndexingWhileAuditioningAtAHumanPace)
{
    if (! std::getenv ("R20_WORKER_EXE")) { sldt::skip ("needs R20_WORKER_EXE (a decoding product worker)"); return; }
    const std::string exe = std::getenv ("R20_WORKER_EXE");
    const int every = std::getenv ("R20_AUD_MS") ? std::atoi (std::getenv ("R20_AUD_MS")) : 1000;
    const int files = std::getenv ("R20_SCAN_FILES") ? std::atoi (std::getenv ("R20_SCAN_FILES")) : 600;
    const auto base = fsys::path (sldt::tempDir ("r20-probe2"));
    const int audN = std::getenv ("R20_AUD_FILES") ? std::atoi (std::getenv ("R20_AUD_FILES")) : 300;
    for (int i = 0; i < audN; ++i) writeFile (base / "Aud" / ("a" + std::to_string (i) + ".wav"), wav16 (5000 + i, i));
    for (int i = 0; i < files; ++i) writeFile (base / "Src" / ("d" + std::to_string (i % 5)) / ("s" + std::to_string (i) + ".wav"), wav16 (20000 + i, 1000 + i));
    auto run = [&] (const std::string& data, bool audition) -> std::string
    {
        app::AppModel m; std::string err;
        if (! m.open (s8 (base / data), exe, err)) return "open: " + err;
        if (! m.addSource (s8 (base / "Aud")).ok || ! m.addSource (s8 (base / "Src")).ok) return "add";
        std::string aud, src; for (auto& r : m.roots()) if (r.kind == "source") (r.path.find ("Aud") != std::string::npos ? aud : src) = r.id;
        m.beginIndexing(); if (! m.scanSource (aud).completed) return "aud scan";
        app::AppModel::DiscoverFilter f; f.rootId = aud; std::vector<app::AppModel::DiscoverRow> rows;
        for (std::int64_t off = 0;; off += 1000) { auto pg = m.discoverPage (f, off, 1000); if (pg.empty()) break; rows.insert (rows.end(), pg.begin(), pg.end()); }
        std::atomic<bool> done { false }; scan::ScanReport rep;
        const auto t0 = std::chrono::steady_clock::now();
        std::thread th ([&] { rep = m.scanSource (src); done.store (true); });
        int heard = 0, k = 0;
        while (! done.load())
        {
            if (audition && k < (int) rows.size())
            {   // as MainView::auditionRow: the selected row is played, the 4 neighbours the arrow keys reach next are prefetched
                audition::Item it; std::string e;
                if (m.auditionItem (rows[(size_t) k].id, it, e)) heard += m.auditioner().fetch (it, 0, audition::kFirstChunkFrames, 2000).status == audition::Fetch::Ok;
                std::vector<audition::Item> next;
                for (int d : { 1, -1, 2, 3 }) if (k + d >= 0 && k + d < (int) rows.size()) { audition::Item ni; if (m.auditionItem (rows[(size_t) (k + d)].id, ni, e)) next.push_back (ni); }
                m.auditioner().prefetch (next);
                ++k;
            }
            for (int w = 0; w < every / 10 && ! done.load(); ++w) std::this_thread::sleep_for (std::chrono::milliseconds (10));
        }
        th.join();
        const auto s = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
        return "ms=" + std::to_string (s) + " identified=" + std::to_string (rep.identified) + " failed=" + std::to_string (rep.failed) + " auditioned=" + std::to_string (heard);
    };
    const auto alone = run ("DataA", false);
    const auto with = run ("DataB", true);
    sldt::note ("indexing_alone", alone);
    sldt::note ("indexing_while_auditioning_every_" + std::to_string (every) + "ms", with);
    long long ms1 = 0, ms2 = 0; int f2 = -1; std::sscanf (alone.c_str(), "ms=%lld", &ms1); std::sscanf (with.c_str(), "ms=%lld identified=%*d failed=%d", &ms2, &f2);
    CHECK (f2 == 0);                                   // no valid file fails because the owner listens
    CHECK (ms2 <= 3 * ms1 + 10000);                    // indexing is slowed, not stalled
}
#endif

// R20-NIT: diagnose ends every "needs attention" verdict with "Keep the original folder until the restored library has
// been checked." - also when it has just said NOT to restore (index-only damage: "do NOT restore a backup") or that no
// backup can be restored. Required: no restore wording where no restore is advised.
TEST (ReviewR20, DiagnoseMentionsARestoredLibraryWhenItAdvisesAgainstRestoring)
{
    const auto base = fsys::path (sldt::tempDir ("r20-nit"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    std::error_code ec;
    for (const char* f : { "index.sqlite-wal", "index.sqlite-shm" }) fsys::remove (base / "Data" / f, ec);
    { std::ofstream (base / "Data" / "index.sqlite", std::ios::binary | std::ios::trunc) << std::string (4096, 'x'); }   // index damaged; user data intact
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    sldt::note ("advice", adv);
    CHECK (adv.find ("do NOT restore") != std::string::npos);
    CHECK (adv.find ("until the restored library has been checked") == std::string::npos);
}
