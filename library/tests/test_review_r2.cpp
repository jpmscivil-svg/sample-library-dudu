// Adversarial review R2: each test asserts the REQUIRED behaviour; a failure = defect.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/WorkerIdentifier.h"
#include "worker/WorkerHost.h"
#include "audition/Audition.h"
#include "AppModel.h"
#include "Diagnose.h"
#include <thread>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif
#if defined(__SANITIZE_ADDRESS__)
extern "C" size_t __sanitizer_get_current_allocated_bytes();
#define R2_HAVE_SAN_ALLOC 1
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct Flaky2 : scan::Identifier
{
    FakeIdentifier inner; std::atomic<bool> busy { false };
    scan::IdentifyResult identify (const scan::IdentifyRequest& q) override
    {
        if (busy.load()) { scan::IdentifyResult r; r.status = scan::IdentifyResult::Busy; r.detail = "busy"; return r; }
        return inner.identify (q);
    }
};
struct RW2 : World
{
    store::UserData ud;
    Flaky2 id;
    scan::Scanner sc { idx, reg, id };
    explicit RW2 (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan() { return sc.scanRoot ("src", { 2, 4 }); }
    scan::FollowReport follow() { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx, f).ok); return f; }
    void give (const std::string& loc) { CHECK (ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc }).ok); }
    std::int64_t fav (const std::string& loc) { return ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { loc }).value_or (-1); }
    std::int64_t offers() { return ud.db().scalarInt ("SELECT count(*) FROM reattach_offers").value_or (-1); }
    std::int64_t events (const char* kind) { return idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE kind = ?", { std::string (kind) }).value_or (-1); }
    std::string summary (const scan::ScanReport& r) { return "moved=" + std::to_string (r.moved) + " replaced_events=" + std::to_string (events ("replaced")) + " offers=" + std::to_string (offers()); }
};
// atomic-save style replacement: the new file exists before it takes the name (guaranteed new inode)
void replaceAtomically (const fsys::path& p, const std::string& bytes)
{
    const auto tmp = p.parent_path() / (p.filename().string() + ".tmp~");
    writeFile (tmp, bytes); fsys::rename (tmp, p);
}
} // namespace

// R2-01: "save with backup" - the indexed file is RENAMED away (kick.wav -> kick_old.wav, same FsInstanceId and bytes)
// and a new file takes the old name. N01 §5.2: rename -> user data follows (to kick_old.wav).
TEST (ReviewR2, RenameAwayThenNewFileAtOldNameDataFollows)
{
    RW2 W ("r2-01");
    writeFile (W.base / "Src" / "kick.wav", "KICK-ORIGINAL-TAKE");
    CHECK (W.scan().completed);
    W.give ("src:kick.wav");
    // N20 R6 (test adapted, disclosed): the library checks the files once after the owner's edits, before they change on
    // disk. Edits made since the last check are uncertain (the file may already have been replaced) and are OFFERED, not
    // followed - see ReviewR6.UncheckedEditsAreOfferedAtTheMovedItem for that case.
    std::this_thread::sleep_for (std::chrono::milliseconds (5)); CHECK (W.scan().completed);
    fsys::rename (W.base / "Src" / "kick.wav", W.base / "Src" / "kick_old.wav");
    writeFile (W.base / "Src" / "kick.wav", "KICK-NEW-TAKE-DIFFERENT-BYTES");
    const auto r = W.scan(); CHECK (r.completed);
    W.follow();
    sldt::note ("rename_away", W.summary (r) + " fav_old_name_now_new_file=" + std::to_string (W.fav ("src:kick.wav")) + " fav_at_renamed=" + std::to_string (W.fav ("src:kick_old.wav")));
    CHECK_EQ (r.moved, 1);
    CHECK_EQ (W.fav ("src:kick_old.wav"), 1);
}

// R2-02: two files swap names in one scan (a.wav <-> b.wav). Both are renames: each item's data follows it.
TEST (ReviewR2, SwapNamesDataFollowsBoth)
{
    RW2 W ("r2-02");
    writeFile (W.base / "Src" / "a.wav", "AAAA-content");
    writeFile (W.base / "Src" / "b.wav", "BBBBBBBB-content");
    CHECK (W.scan().completed);
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:a.wav', 1, 0, 1)", {}).ok);
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:b.wav', 0, 1, 1)", {}).ok);
    // N20 R6 (test adapted, disclosed): the library checks the files once after the owner's edits, before they change on
    // disk. Edits made since the last check are uncertain (the file may already have been replaced) and are OFFERED, not
    // followed - see ReviewR6.UncheckedEditsAreOfferedAtTheMovedItem for that case.
    std::this_thread::sleep_for (std::chrono::milliseconds (5)); CHECK (W.scan().completed);
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "t.tmp");
    fsys::rename (W.base / "Src" / "b.wav", W.base / "Src" / "a.wav");
    fsys::rename (W.base / "Src" / "t.tmp", W.base / "Src" / "b.wav");
    const auto r = W.scan(); CHECK (r.completed);
    W.follow();
    // a's data (favourite=1) must now be at b.wav (where AAAA lives)
    const auto favB = W.ud.db().scalarInt ("SELECT favourite FROM location_user WHERE location = 'src:b.wav'").value_or (-1);
    const auto protA = W.ud.db().scalarInt ("SELECT protected FROM location_user WHERE location = 'src:a.wav'").value_or (-1);
    sldt::note ("swap", W.summary (r) + " favourite_at_b(expect 1)=" + std::to_string (favB) + " protected_at_a(expect 1)=" + std::to_string (protA));
    CHECK_EQ (favB, 1);
    CHECK_EQ (protA, 1);
}

// R2-03: chain of renames in one scan: b.wav -> c.wav, then a.wav -> b.wav. b's item now lives at c.wav.
TEST (ReviewR2, ChainedRenamesDataFollows)
{
    RW2 W ("r2-03");
    writeFile (W.base / "Src" / "a.wav", "AAAA-content");
    writeFile (W.base / "Src" / "b.wav", "BBBBBBBB-content");
    CHECK (W.scan().completed);
    W.give ("src:b.wav");
    // N20 R6 (test adapted, disclosed): the library checks the files once after the owner's edits, before they change on
    // disk. Edits made since the last check are uncertain (the file may already have been replaced) and are OFFERED, not
    // followed - see ReviewR6.UncheckedEditsAreOfferedAtTheMovedItem for that case.
    std::this_thread::sleep_for (std::chrono::milliseconds (5)); CHECK (W.scan().completed);
    fsys::rename (W.base / "Src" / "b.wav", W.base / "Src" / "c.wav");
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "b.wav");
    const auto r = W.scan(); CHECK (r.completed);
    W.follow();
    sldt::note ("chain", W.summary (r) + " fav_at_c(expect 1)=" + std::to_string (W.fav ("src:c.wav")) + " fav_at_b=" + std::to_string (W.fav ("src:b.wav")));
    CHECK_EQ (W.fav ("src:c.wav"), 1);
}

#ifndef _WIN32
// R2-04: a file with two names (hard links). The owner tags kept.wav; then the OTHER name is deleted and kept.wav is
// renamed. The rename must carry kept.wav's data; pairing picks the lowest row id among identical missing rows instead.
TEST (ReviewR2, HardLinkedSourceRowsAmbiguousMovePicksWrongName)
{
    RW2 W ("r2-04");
    writeFile (W.base / "Src" / "gone.wav", "HL-CONTENT-123");
    CHECK (W.scan().completed);
    fsys::create_hard_link (W.base / "Src" / "gone.wav", W.base / "Src" / "kept.wav");
    CHECK (W.scan().completed);
    W.give ("src:kept.wav");
    fsys::remove (W.base / "Src" / "gone.wav");
    fsys::rename (W.base / "Src" / "kept.wav", W.base / "Src" / "renamed.wav");
    const auto r = W.scan(); CHECK (r.completed);
    W.follow();
    std::vector<store::Row> mv; W.idx.db().query ("SELECT from_rel_path, rel_path FROM index_events WHERE kind='moved'", {}, mv);
    std::string pairs; for (auto& m : mv) pairs += std::get<std::string> (m[0]) + "->" + std::get<std::string> (m[1]) + " ";
    sldt::note ("hardlink_move", "moved_events=" + pairs + " fav_at_renamed(expect 1)=" + std::to_string (W.fav ("src:renamed.wav")) + " fav_left_at_missing_kept=" + std::to_string (W.fav ("src:kept.wav")));
    // N20 (fix of R2-09; expectation adapted - disclosed): which NAME was renamed cannot be known (both were one file).
    // Nothing moves silently; kept.wav's data is OFFERED at renamed.wav, and is no longer stranded at a missing name.
    CHECK_EQ (W.fav ("src:renamed.wav"), 0);
    CHECK_EQ (W.fav ("src:kept.wav"), 0);
    std::vector<store::Row> of; W.ud.db().query ("SELECT location, reason FROM reattach_offers", {}, of);
    std::string offers; for (auto& o : of) offers += std::get<std::string> (o[0]) + " [" + std::get<std::string> (o[1]) + "] ";
    sldt::note ("offers", offers);
    CHECK (offers.find ("src:renamed.wav [ambiguous_move (from src:kept.wav") != std::string::npos);
}
#endif

// R2-05: a location first seen while BUSY (never verified; its FsInstanceId is recorded) is later replaced by another
// file (new FsInstanceId, other bytes). N01 §5.2: replacement -> data offered, never applied to the new item.
TEST (ReviewR2, ReplacementOfANeverVerifiedLocationIsOffered)
{
    RW2 W ("r2-05");
    writeFile (W.base / "Src" / "snare.wav", "SNARE-BEING-RECORDED");
    W.id.busy = true;
    CHECK (W.scan().completed);                                      // row: busy, fs id recorded, no lv
    W.id.busy = false;
    W.give ("src:snare.wav");
    replaceAtomically (W.base / "Src" / "snare.wav", "A-DIFFERENT-FILE-ALTOGETHER");
    const auto r = W.scan(); CHECK (r.completed);
    W.follow();
    sldt::note ("never_verified", W.summary (r) + " fav_on_new_file=" + std::to_string (W.fav ("src:snare.wav")));
    CHECK_EQ (W.events ("replaced"), 1);
    CHECK_EQ (W.fav ("src:snare.wav"), 0);
}

// R2-06: recoverInto must never write inside a saved source root. The guard compares the backup's root PATHS only; when
// the saved source is reachable under another path (drive letter changed / folder renamed: same identity, which the
// backup records), the target is accepted and the store is created inside the source.
TEST (ReviewR2, RecoverNeverWritesIntoARenamedSavedSourceRoot)
{
    const auto base = fsys::path (sldt::tempDir ("r2-06"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF....");
    std::string backupRel;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        std::string be; backupRel = m.backup (be); CHECK (! backupRel.empty());
    }
    fsys::rename (base / "Lib", base / "LibNowF");                     // the same folder (identity) under another path
    const auto before = sourceFingerprint (base / "LibNowF");
    const auto r = app::recoverInto (s8 (base / "Data" / backupRel), s8 (base / "LibNowF" / "Restored"));
    std::string inside; std::error_code ec;
    for (auto& e : fsys::directory_iterator (base / "LibNowF" / "Restored", ec)) inside += s8 (e.path().filename()) + " ";
    sldt::note ("recover_into_renamed_source", (r.ok ? std::string ("ok") : r.error) + "; written inside the source: " + inside);
    CHECK (! r.ok);
    CHECK (sourceFingerprint (base / "LibNowF") == before);
}

// R2-07: a saved source whose path now holds ANOTHER folder ("replaced by another folder (both protected)") stays in the
// registry under the old root id: roots() lists it as "ok" (the shell scans it), Discover offers it, and a scan indexes
// the foreign folder under the old root id - old rows go missing, same-named files become "replacements".
TEST (ReviewR2, ReplacedRootFolderIsNotScannedUnderTheOldRootId)
{
    const auto base = fsys::path (sldt::tempDir ("r2-07"));
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF-old-a"); writeFile (base / "Lib" / "b.wav", "RIFF-old-b");
    std::string id;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8 (base / "Lib")).ok);
        for (auto& r : m.roots()) if (r.kind == "source") id = r.id;
        m.beginIndexing(); const auto s = m.scanSource (id);
        sldt::note ("first_scan", std::string (s.completed ? "completed" : "not completed ") + s.error + " files=" + std::to_string (s.files));
    }
    fsys::rename (base / "Lib", base / "LibElsewhere");
    fsys::create_directories (base / "Lib"); writeFile (base / "Lib" / "a.wav", "RIFF-another-library");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    std::string states; int okRows = 0;
    for (auto& r : m.roots()) { states += r.id + "=" + r.state + "; "; okRows += r.id == id && r.state == "ok"; }
    m.beginIndexing(); const auto s = m.scanSource (id);
    sldt::note ("roots_after_replacement", states);
    sldt::note ("scan_of_old_id", std::string (s.completed ? "completed" : s.offline ? "offline" : "stopped:" + s.error) + " files=" + std::to_string (s.files) + " missing=" + std::to_string (s.missing));
    CHECK_EQ (okRows, 0);                                              // the replaced root must not be offered as an ok source
    CHECK (! s.completed);                                             // and must not be indexed under the old id
}

#ifndef _WIN32
// R2-08: a get()-made worker that dies is reaped (destroyed) by ANY other pool call, while its get() caller still holds
// the raw pointer (and may still be inside call()) - retire() is never reached first. ASan reports the use after free.
TEST (ReviewR2, DeadGetMadeWorkerIsNotFreedUnderItsCaller)
{
    worker::WorkerPool pool (SLD_TEST_WORKER_EXE, nullptr, "", {}, 2);
    std::string err;
    worker::Worker* w = pool.get ("render", err);
    CHECK (w != nullptr); if (! w) return;
    const int pid = w->pid();
    ::kill (pid, SIGKILL);
    for (int i = 0; i < 200 && w->alive(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    std::thread other ([&] { std::string e; auto l = pool.lease ("audition", e, 0); });   // e.g. the audition prefetcher
    other.join();
    sldt::note ("after_reap", "about to touch the get() pointer; ASan reports heap-use-after-free if it was destroyed");
    CHECK_EQ (w->pid(), pid);                                           // the caller's pointer must still be valid
    pool.retire (w);
}
#endif

// R2-09: R1-16 says cache entries cost their key and node overhead; kEntryOverhead is defined but never used, so the
// accounted bytes are the PCM + sizeof(Chunk) only. Many small chunks with real (long) keys exceed the budget.
TEST (ReviewR2, AuditionCacheAccountsKeysAndNodes)
{
    const std::size_t budget = 4u << 20;
    audition::Cache c (budget);
#ifdef R2_HAVE_SAN_ALLOC
    const auto heap0 = __sanitizer_get_current_allocated_bytes();
#endif
    audition::Item it; it.contentHash = std::string (64, 'a'); it.size = 123456; it.mtimeNs = 1700000000123456789LL;
    std::size_t puts = 0;
    for (int i = 0; i < 200000; ++i)
    {
        it.fileId = { 0x1234567890ULL, (std::uint64_t) i, (std::uint64_t) i * 7919 };
        auto ch = std::make_shared<audition::Chunk>(); ch->pcm.resize (2);   // a 1-frame stereo chunk (tiny one-shot / tail)
        c.put (audition::cacheKey (it), 0, ch); ++puts;
    }
    const auto st = c.stats();
    const auto entries = puts - st.evictions;
    std::size_t keyBytes = audition::cacheKey (it).size();
    std::string heap = "n/a";
#ifdef R2_HAVE_SAN_ALLOC
    const auto heap1 = __sanitizer_get_current_allocated_bytes();
    heap = std::to_string ((heap1 - heap0) >> 10) + " KiB";
#endif
    sldt::note ("cache", "budget=" + std::to_string (budget >> 10) + " KiB accounted=" + std::to_string (c.bytes() >> 10) + " KiB entries=" + std::to_string (entries)
                         + " key_len=" + std::to_string (keyBytes) + " real_heap=" + heap);
#ifdef R2_HAVE_SAN_ALLOC
    CHECK (heap1 - heap0 <= budget + (budget / 4));
#else
    // N20 (test change, disclosed): without the sanitizer's heap counter, check that the ACCOUNTING covers the hidden
    // per-entry cost (two key copies + nodes) and stays within the budget. The original line added that estimate on top
    // of bytes(), which (since R1-16 was really applied) already includes it - so it counted it twice.
    CHECK (c.bytes() <= budget);
    CHECK (c.bytes() >= entries * (2 * keyBytes + 128));
#endif
}

// R2-10: the scanner's "periodic checkpoint" is TRUNCATE with a 5 s busy timeout: it does not skip while a reader holds a
// snapshot, it WAITS (busy handler) up to 5 s per attempt. A Discover-style reader stalls indexing.
TEST (ReviewR2, PeriodicCheckpointDoesNotStallIndexingWhileAReaderIsActive)
{
    auto run = [] (bool reader, const char* tag)
    {
        World W (tag);
        for (int i = 0; i < 6; ++i) writeFile (W.base / "Src" / ("f" + std::to_string (i) + ".wav"), "X" + std::to_string (i));
        FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        store::Db rd; CHECK (rd.open (W.reg, "data", "index.sqlite").ok);
        // make WAL content exist, then pin a reader snapshot on it
        CHECK (W.idx.db().run ("INSERT INTO meta (key, value) VALUES ('r2', 'x')", {}).ok);
        if (reader) { CHECK (rd.exec ("BEGIN").ok); std::vector<store::Row> rows; CHECK (rd.query ("SELECT count(*) FROM meta", {}, rows).ok); }
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = sc.scanRoot ("src", { 1, 2 });
        const double ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        if (reader) rd.exec ("COMMIT");
        CHECK (r.completed);
        return ms;
    };
    const double noReader = run (false, "r2-10a"), withReader = run (true, "r2-10b");
    sldt::note ("scan_ms", "6 files: no reader=" + std::to_string (noReader) + " ms, reader holding a snapshot=" + std::to_string (withReader) + " ms");
    CHECK (withReader < noReader + 1000);
}

#ifndef _WIN32
// R2-11: R1-17 audition reserve: shortly after an audition, a scan identification that has to wait for a worker (the other
// scan thread holds one on a long file) is not given the idle audition worker's slot; when its lease wait expires the
// FILE is recorded as 'failed' (no_worker) in the generation - a present, healthy file leaves Discover.
TEST (ReviewR2, AuditionReserveMakesHealthyFilesFailWhenAScanCallIsLong)
{
    World W ("r2-11");
    writeFile (W.base / "Src" / "ok.wav", "RIFF-whatever");
    worker::WorkerPool pool (SLD_TEST_WORKER_EXE, nullptr, "", {}, 2);
    std::string err;
    { auto a = pool.lease ("audition", err, 2000); CHECK ((bool) a); }               // the owner auditions something
    auto longCall = pool.lease ("scan", err, 2000); CHECK ((bool) longCall);          // scan thread 1: hashing a huge file
    scan::WorkerIdentifier wid (pool, 1500);                                         // product: 120 s; shortened here
    scan::Scanner sc (W.idx, W.reg, wid);
    const auto r = sc.scanRoot ("src", { 1, 4 });
    std::vector<store::Row> rows; W.idx.db().query ("SELECT state, coalesce(detail,'') FROM files WHERE rel_path = 'ok.wav'", {}, rows);
    const std::string st = rows.empty() ? "none" : std::get<std::string> (rows[0][0]) + " " + std::get<std::string> (rows[0][1]);
    sldt::note ("file_state", st + " (live workers " + std::to_string (pool.liveCount()) + "/2)");
    // N20 (fix of R2-06; assertion adapted - disclosed): the file must get a worker. The TEST worker has no identify
    // operation, so its outcome is "unknown_op_for_role"; what must never happen is "no worker" because of the reserve.
    CHECK (st.find ("worker_cap_reached") == std::string::npos && st.find ("no_worker") == std::string::npos);
}
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
// R2-12: R1-20 applied O_NOATIME to file opens only; directory listings (and the beneath-walk) still update source
// directories' access times (relatime: when atime is older than 24 h or than mtime).
TEST (ReviewR2, ListingDoesNotUpdateSourceDirectoryAtime)
{
    World W ("r2-12");
    writeFile (W.base / "Src" / "sub" / "x.wav", "XX");
    const auto d = W.base / "Src" / "sub";
    struct timespec ts[2]; ts[0].tv_sec = ::time (nullptr) - 3 * 86400; ts[0].tv_nsec = 0; ts[1].tv_nsec = UTIME_OMIT; ts[1].tv_sec = 0;
    CHECK (::utimensat (AT_FDCWD, d.c_str(), ts, 0) == 0);
    struct stat a {}; ::stat (d.c_str(), &a);
    FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
    CHECK (sc.scanRoot ("src").completed);
    struct stat b {}; ::stat (d.c_str(), &b);
    sldt::note ("dir_atime", std::to_string (a.st_atim.tv_sec) + " -> " + std::to_string (b.st_atim.tv_sec));
    CHECK_EQ (a.st_atim.tv_sec, b.st_atim.tv_sec);
}
#endif

// R2-13 (probe): per-file cancel + resume with a replacement and a rename in the cancelled chunk == uninterrupted
TEST (ReviewR2, PerFileCancelResumeEqualsUninterrupted)
{
    auto build = [] (World& W)
    {
        for (int i = 0; i < 10; ++i) writeFile (W.base / "Src" / ("f" + std::to_string (i) + ".wav"), "content-" + std::to_string (i));
    };
    auto mutate = [] (World& W)
    {
        replaceAtomically (W.base / "Src" / "f3.wav", "NEW-CONTENT-3");
        fsys::rename (W.base / "Src" / "f5.wav", W.base / "Src" / "g5.wav");
        writeFile (W.base / "Src" / "f7.wav", "EDIT-7-in-place-longer");
    };
    World A ("r2-13a"), B ("r2-13b");
    build (A); build (B);
    FakeIdentifier ia; scan::Scanner sa (A.idx, A.reg, ia);
    CHECK (sa.scanRoot ("src", { 1, 4 }).completed);
    mutate (A); CHECK (sa.scanRoot ("src", { 1, 4 }).completed);
    std::atomic<bool> stop { false }; int n = 0;
    FakeIdentifier ib; ib.beforeRead = [&] (const scan::IdentifyRequest&) { if (++n == 2) stop = true; };
    scan::Scanner sb (B.idx, B.reg, ib);
    CHECK (sb.scanRoot ("src", { 1, 4 }).completed);
    mutate (B); n = 0;
    scan::ScanOptions o { 1, 4 }; o.externalCancel = &stop;
    const auto c = sb.scanRoot ("src", o);
    stop = false;
    const auto r = sb.scanRoot ("src", { 1, 4 });
    const auto da = scan::stateDigest (A.idx, "src", false), db = scan::stateDigest (B.idx, "src", false);
    sldt::note ("cancel_resume", std::string ("cancelled=") + (c.cancelled ? "1" : "0") + " resumed_completed=" + (r.completed ? "1" : "0") + " equal=" + (da == db ? "1" : "0"));
    if (da != db) sldt::note ("diff", da.substr (0, 600) + " ||| " + db.substr (0, 600));
    CHECK (c.cancelled); CHECK (r.completed); CHECK (da == db);
}
