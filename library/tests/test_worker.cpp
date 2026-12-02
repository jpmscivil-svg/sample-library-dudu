// Worker boundary (G1a): restricted token + Low integrity + Job Object (Windows), crash / limit / watchdog / timeout /
// protocol kills, quarantine keyed by FsInstanceId + size + LastWrite, cap of 2 workers, deny-write stable reads.
#include "T.h"
#include "sd/Sha256.h"
#include "store/Stores.h"
#include "worker/Dispatcher.h"
#include <filesystem>
#include <fstream>
#include <thread>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;
using namespace sld::worker;

namespace
{
const std::string kProduct = SLD_PRODUCT_EXE;
const std::string kTestWorker = SLD_TEST_WORKER_EXE;

std::string writeFile (const fsys::path& p, size_t bytes, unsigned seed = 1)
{
    std::string s (bytes, '\0');
    for (size_t i = 0; i < bytes; ++i) s[i] = (char) ((i * 2654435761u + seed) >> 13);
    std::ofstream (p, std::ios::binary) << s;
    sd::Sha256 h; h.update (s.data(), s.size()); return h.finishHex();
}
void writeWav (const fsys::path& p)
{
    std::string v = "RIFF"; auto le = [&] (std::uint32_t x, int n) { for (int i = 0; i < n; ++i) v += (char) (x >> (8 * i)); };
    le (36 + 400, 4); v += "WAVEfmt "; le (16, 4); le (1, 2); le (2, 2); le (44100, 4); le (44100 * 4, 4); le (4, 2); le (16, 2);
    v += "data"; le (400, 4); v.append (400, '\0');
    std::ofstream (p, std::ios::binary) << v;
}
mj::Value req (const std::string& op) { mj::Value r = mj::Value::object(); r.set ("op", mj::Value::string (op)); return r; }
// a request for a file, opened by the worker beneath its folder (the folder acts as the root)
mj::Value reqFor (const std::string& op, const fsys::path& file)
{
    auto r = req (op);
    for (auto& kv : sourceRefIn (file.parent_path().string(), file.filename().string()).o) r.set (kv.first, kv.second);
    return r;
}
std::string snapshot (const fsys::path& root)
{
    std::string s;
    for (auto& e : fsys::recursive_directory_iterator (root))
    {
        s += e.path().string() + "|";
        if (e.is_regular_file()) { std::ifstream f (e.path(), std::ios::binary); std::string b { std::istreambuf_iterator<char> (f), {} }; sd::Sha256 h; h.update (b.data(), b.size()); s += h.finishHex(); }
        s += "\n";
    }
    return s;
}
struct Env
{
    fsys::path base, src, data;
    fs::RootRegistry reg;
    explicit Env (const std::string& tag)
    {
        base = sldt::tempDir (tag); src = base / "Samples"; data = base / "AppData";
        fsys::create_directories (src); fsys::create_directories (data / "scratch");
        CHECK (reg.add ("src", src.string(), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", data.string(), fs::RootKind::Data).ok);
    }
};
} // namespace

TEST (Worker, ProductExeSelfcheckHashAndPreflight)
{
    Env e ("w-product");
    const auto expect = writeFile (e.src / "big.bin", (3u << 20) + 17);
    writeWav (e.src / "tone.wav");
    const auto before = snapshot (e.src);
    std::string err;
    auto w = Worker::spawn (kProduct, "scan", {}, (e.data / "scratch").string(), err);
    CHECK_EQ (err, std::string());
    if (! w) return;
    auto sc = w->call (req ("selfcheck"), 10000);
    CHECK_EQ (std::string (kindName (sc.kind)), std::string ("ok"));
#ifdef _WIN32
    CHECK_EQ (sc.result.get ("integrity_rid").i, (std::int64_t) 0x1000);             // Low integrity
    CHECK (sc.result.get ("in_job").b);
    CHECK_EQ (sc.result.get ("job_memory_limit").i, (std::int64_t) (512ll << 20));
    CHECK_EQ (sc.result.get ("active_process_limit").i, (std::int64_t) 1);
    CHECK (sc.result.get ("kill_on_close").b);
    CHECK (! sc.result.get ("breakaway_ok").b);
    CHECK (sc.result.get ("privileges").i <= 1);                                         // DISABLE_MAX_PRIVILEGE: SeChangeNotify only
    sldt::note ("privileges", std::to_string (sc.result.get ("privileges").i));
#else
    sldt::note ("token", "Linux CI: no integrity levels; NO_NEW_PRIVS + PDEATHSIG + RSS-enforced limit");
#endif
    auto r = reqFor ("hash", e.src / "big.bin");
    auto h = w->call (r, 0);
    CHECK_EQ (std::string (kindName (h.kind)), std::string ("ok"));
    CHECK_EQ (h.result.get ("sha256").s, expect);
    CHECK (h.result.get ("stable").b);
    auto p = reqFor ("preflight", e.src / "tone.wav");
    auto pr = w->call (p, 10000);
    CHECK (pr.result.get ("supported").b); CHECK_EQ (pr.result.get ("frames").i, (std::int64_t) 100);
    // links are never followed by the worker
    std::error_code ec; fsys::create_symlink (e.src / "big.bin", e.src / "link.bin", ec);
    if (! ec)
    {
        auto l = reqFor ("hash", e.src / "link.bin");
        auto lr = w->call (l, 10000);
        CHECK_EQ (lr.detail, std::string ("link"));
        fsys::remove (e.src / "link.bin");
    }
    // the audition role does not accept scan operations
    auto a = Worker::spawn (kProduct, "audition", {}, "", err);
    if (a) { auto ar = a->call (r, 10000); CHECK_EQ (ar.detail, std::string ("unknown_op_for_role")); }
    // the product exe has no test ops
    auto t = w->call (req ("test_crash"), 10000);
    CHECK_EQ (t.detail, std::string ("unknown_op_for_role"));
    CHECK (w->alive());
    CHECK_EQ (snapshot (e.src), before);
}

TEST (Worker, CrashQuarantinesUntilTheFileChanges)
{
    Env e ("w-crash");
    writeFile (e.src / "evil.wav", 1000);
    store::Index idx; CHECK (idx.open (e.reg, "data").ok);
    Quarantine q (idx.db());
    fs::SafeWriter sw (e.reg);
    WorkerPool pool (kTestWorker, &sw, "data");
    Dispatcher d (pool, q, e.reg);
    const auto path = (e.src / "evil.wav").string();
    auto r1 = d.run ("test_crash", path, "src:evil.wav", 10000);
    CHECK_EQ ((int) r1.status, (int) ItemResult::Quarantined);
    CHECK_EQ (r1.detail, std::string ("crashed"));
    CHECK_EQ (q.count(), (std::int64_t) 1);
    CHECK_EQ (pool.liveCount(), 0);                                                         // crashed worker retired
    auto r2 = d.run ("test_crash", path, "src:evil.wav", 10000);
    CHECK_EQ ((int) r2.status, (int) ItemResult::Skipped);                                // same key: not retried
    { std::ofstream f (path, std::ios::binary | std::ios::app); f << "x"; }                // size + LastWrite change
    auto r3 = d.run ("hash", path, "src:evil.wav", 10000);
    CHECK_EQ ((int) r3.status, (int) ItemResult::Done);                                   // retried automatically
    CHECK_EQ (q.count(), (std::int64_t) 0);
    auto r4 = d.run ("test_crash", path, "src:evil.wav", 10000);
    CHECK_EQ ((int) r4.status, (int) ItemResult::Quarantined);
    q.release (plat::statNoFollow (path));                                                 // manual retry
    auto r5 = d.run ("hash", path, "src:evil.wav", 10000);
    CHECK_EQ ((int) r5.status, (int) ItemResult::Done);
}

TEST (Worker, MemoryLimitKillsTheWorker)
{
    Env e ("w-mem");
    writeFile (e.src / "a.wav", 100);
    store::Index idx; CHECK (idx.open (e.reg, "data").ok);
    Quarantine q (idx.db());
    fs::SafeWriter sw (e.reg);
    WorkerPool pool (kTestWorker, &sw, "data");
    std::string err;
    Worker* w = pool.get ("scan", err);
    CHECK (w != nullptr); if (! w) return;
    auto little = req ("test_alloc"); little.set ("mb", mj::Value::integer (64));
    CHECK_EQ (std::string (kindName (w->call (little, 20000).kind)), std::string ("ok"));
    auto big = req ("test_alloc"); big.set ("mb", mj::Value::integer (900));
    auto r = w->call (big, 60000);
    CHECK_EQ (std::string (kindName (r.kind)), std::string ("limit"));
    sldt::note ("limit_detail", r.detail);
    CHECK (! w->alive());
}

TEST (Worker, WatchdogAndTotalTimeout)
{
    Env e ("w-watchdog");
    WorkerLimits lim; lim.stallMs = 500;
    std::string err;
    auto w = Worker::spawn (kTestWorker, "scan", lim, "", err);
    CHECK (w != nullptr); if (! w) return;
    const auto t0 = plat::nowMs();
    auto r = w->call (req ("test_hang"));
    const auto ms = plat::nowMs() - t0;
    CHECK_EQ (std::string (kindName (r.kind)), std::string ("stalled"));
    CHECK (ms >= 450 && ms < 5000);
    sldt::note ("stall_kill_ms", std::to_string (ms));
    CHECK (! w->alive());
    // a worker that keeps reporting progress is not stalled, but a total limit (analysis: 30 s) still stops it
    WorkerLimits lim2; lim2.stallMs = 500;
    auto w2 = Worker::spawn (kTestWorker, "scan", lim2, "", err);
    CHECK (w2 != nullptr); if (! w2) return;
    auto r2 = w2->call (req ("test_spin"), 1500);
    CHECK_EQ (std::string (kindName (r2.kind)), std::string ("timeout"));
}

TEST (Worker, ProtocolViolationsKillTheWorker)
{
    std::string err;
    auto w = Worker::spawn (kTestWorker, "scan", {}, "", err);
    CHECK (w != nullptr); if (! w) return;
    auto r = w->call (req ("test_garbage"), 10000);
    CHECK_EQ (std::string (kindName (r.kind)), std::string ("protocol"));
    CHECK_EQ (r.detail, std::string ("oversized_frame"));
    CHECK (! w->alive());
    auto w2 = Worker::spawn (kTestWorker, "scan", {}, "", err);
    CHECK (w2 != nullptr); if (! w2) return;
    auto r2 = w2->call (req ("test_badjson"), 10000);
    CHECK_EQ (std::string (kindName (r2.kind)), std::string ("protocol"));
    // unexpected exit is reported as a crash, never as success
    auto w3 = Worker::spawn (kTestWorker, "scan", {}, "", err);
    CHECK (w3 != nullptr); if (! w3) return;
    auto ex = req ("test_exit"); ex.set ("code", mj::Value::integer (0));
    auto r3 = w3->call (ex, 10000);
    CHECK_EQ (std::string (kindName (r3.kind)), std::string ("crashed"));
}

TEST (Worker, AtMostTwoWorkersInTotal)
{
    Env e ("w-cap");
    fs::SafeWriter sw (e.reg);
    WorkerPool pool (kTestWorker, &sw, "data", {}, 5);
    CHECK_EQ (pool.maxWorkers(), 2);                                                        // owner budget: 2 x 512 MB
    std::string err;
    CHECK (pool.get ("scan", err) != nullptr);
    CHECK (pool.get ("audition", err) != nullptr);
    CHECK (pool.get ("render", err) == nullptr);
    CHECK_EQ (err, std::string ("worker_cap_reached"));
    CHECK_EQ (pool.liveCount(), 2);
    pool.retire (pool.get ("audition", err));
    CHECK (pool.get ("render", err) != nullptr);
    CHECK_EQ (pool.liveCount(), 2);
}

TEST (Worker, LowIntegrityWorkerCannotWriteOwnerFolders)
{
#ifndef _WIN32
    sldt::skip ("Windows-only: integrity levels do not exist on Linux (CI evidence is the Windows job)");
#else
    Env e ("w-lowil");
    fs::SafeWriter sw (e.reg);
    const auto sd = sw.makePrivateDir ("data", "scratch/t", true);
    CHECK (sd.status.ok);
    const auto scratch = sd.absPath;
    std::string err;
    auto w = Worker::spawn (kTestWorker, "scan", {}, scratch, err);
    CHECK (w != nullptr); if (! w) return;
    auto tw = [&] (const fsys::path& p) { auto r = req ("test_trywrite"); r.set ("path", mj::Value::string (p.string())); return w->call (r, 10000); };
    auto src = tw (e.src / "planted.txt");
    CHECK (! src.result.get ("created").b); CHECK_EQ (src.result.get ("error").i, (std::int64_t) ERROR_ACCESS_DENIED);
    auto data = tw (e.data / "planted.txt");
    CHECK (! data.result.get ("created").b);
    auto ok = tw (fsys::path (scratch) / "ok.txt");
    CHECK (ok.result.get ("created").b);
    CHECK (! fsys::exists (e.src / "planted.txt")); CHECK (! fsys::exists (e.data / "planted.txt"));
#endif
}

TEST (Worker, StableReadDeniesOrDetectsConcurrentWrites)
{
    Env e ("w-stable");
    writeFile (e.src / "s.wav", 1 << 20);
    std::string err;
    auto w = Worker::spawn (kTestWorker, "scan", {}, "", err);
    CHECK (w != nullptr); if (! w) return;
    auto r = reqFor ("hash", e.src / "s.wav"); r.set ("test_hold_ms", mj::Value::integer (1500));
    std::int64_t id = 0; CHECK (w->post (r, id));
    auto holding = w->wait (id, 10000, true);
    CHECK (holding.result.get ("holding").b);
#ifdef _WIN32
    HANDLE h = CreateFileW ((e.src / "s.wav").wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    const DWORD le = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    if (h != INVALID_HANDLE_VALUE) CloseHandle (h);
    CHECK_EQ ((std::int64_t) le, (std::int64_t) ERROR_SHARING_VIOLATION);                  // writer refused while the worker reads
    auto done = w->wait (id, 10000);
    CHECK (done.result.get ("stable").b);
#else
    { std::ofstream f (e.src / "s.wav", std::ios::binary | std::ios::in | std::ios::out); f.seekp (10); f << "CHANGED"; }
    auto done = w->wait (id, 10000);
    CHECK (! done.result.get ("stable").b);                                                 // Linux: detected, not prevented
    CHECK (! done.result.get ("write_denied_during_read").b);
#endif
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-006
TEST (Worker, N09_006_FloodsAndMalformedFramesCannotBypassDeadlines)
{
    std::string err;
    auto run = [&] (const std::string& op, WorkerLimits lim, int total, mj::Value extra = mj::Value::object())
    {
        auto w = Worker::spawn (kTestWorker, "scan", lim, "", err);
        CallResult r; if (! w) return r;
        auto q = req (op); for (auto& kv : extra.o) q.set (kv.first, kv.second);
        const auto t0 = plat::nowMs();
        r = w->call (q, total);
        sldt::note (op, std::string (kindName (r.kind)) + " " + r.detail + " after " + std::to_string (plat::nowMs() - t0) + " ms");
        CHECK (! w->alive());
        return r;
    };
    WorkerLimits fast; fast.stallMs = 300;
    // continuous stale frames never count as progress: the stall watchdog or the stale limit ends the call
    { auto r = run ("test_flood_stale", fast, 5000); CHECK (r.kind == CallResult::Stalled || (r.kind == CallResult::Protocol && r.detail == "stale_frame_flood")); }
    { WorkerLimits l = fast; l.maxStaleFrames = 1u << 30; auto r = run ("test_flood_stale", l, 5000); CHECK_EQ ((int) r.kind, (int) CallResult::Stalled); }
    // repeated identical progress is not progress
    { auto r = run ("test_flood_same_progress", fast, 5000); CHECK_EQ ((int) r.kind, (int) CallResult::Stalled); }
    // the host never queues more than its byte budget
    { WorkerLimits l; l.stallMs = 5000; l.maxQueuedBytes = 40u << 20; auto r = run ("test_flood_big", l, 20000); CHECK (r.kind == CallResult::Protocol || r.kind == CallResult::Stalled); }
    // unknown frame kinds and frames for requests that were never sent are protocol violations
    CHECK_EQ ((int) run ("test_unknown_frame", fast, 5000).kind, (int) CallResult::Protocol);
    CHECK_EQ ((int) run ("test_future_id", fast, 5000).kind, (int) CallResult::Protocol);
    // a partial frame then exit is a crash, never a result
    CHECK_EQ ((int) run ("test_partial_then_exit", fast, 5000).kind, (int) CallResult::Crashed);
}

TEST (Worker, N09_006_OneCallerPerWorker)
{
    Env e ("w-lease");
    fs::SafeWriter sw (e.reg);
    WorkerPool pool (kTestWorker, &sw, "data");
    std::string err;
    Worker* w = pool.get ("scan", err);
    CHECK (w != nullptr); if (! w) return;
    auto slow = req ("test_slow_ok"); slow.set ("ms", mj::Value::integer (400));
    std::int64_t id = 0;
    CHECK (w->post (slow, id));
    CHECK (w->busy());
    CHECK (pool.get ("scan", err) == nullptr); CHECK_EQ (err, std::string ("worker_busy"));     // no second caller
    std::int64_t id2 = 0; CHECK (! w->post (req ("selfcheck"), id2));
    auto r = w->wait (id, 5000);
    CHECK_EQ ((int) r.kind, (int) CallResult::Ok);
    CHECK (! w->busy());
    CHECK (pool.get ("scan", err) == w);
    // the scratch directory is private, inside the data root, and removed when the worker is retired
    const auto scratch = pool.scratchOf (w);
    CHECK (! scratch.empty()); CHECK (fsys::exists (fsys::path (scratch)));
    pool.retire (w);
    CHECK (! fsys::exists (fsys::path (scratch)));
}

TEST (Worker, N09_006_BlockedPeerAndExitDuringSendAreBounded)
{
    Env e ("w-send");
    fs::SafeWriter sw (e.reg);
    WorkerLimits lim; lim.sendTimeoutMs = 300;
    WorkerPool pool (kTestWorker, &sw, "data", lim);
    std::string err;
    // a worker that answers and then never reads again: a request larger than the pipe buffer cannot be delivered
    Worker* w = pool.get ("scan", err);
    CHECK (w != nullptr); if (! w) return;
    CHECK_EQ ((int) w->call (req ("test_stop_reading"), 5000).kind, (int) CallResult::Ok);
    auto big = req ("selfcheck"); big.set ("pad", mj::Value::string (std::string (900000, 'p')));
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = w->call (big, 5000);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
    sldt::note ("blocked_peer", std::string (kindName (r.kind)) + " " + r.detail + " after " + std::to_string (ms) + " ms");
    CHECK_EQ ((int) r.kind, (int) CallResult::Timeout); CHECK_EQ (r.detail, std::string ("send_timeout"));
    CHECK (ms < 3000);
    CHECK (! w->alive());
    pool.retire (w);
    // a worker that exits while the host is sending: the send fails (no SIGPIPE, no hang) and is reported
    Worker* w2 = pool.get ("scan", err);
    CHECK (w2 != nullptr); if (! w2) return;
    auto ex = req ("test_partial_then_exit");
    std::int64_t id = 0; CHECK (w2->post (ex, id));
    const auto r2 = w2->wait (id, 5000);
    CHECK (r2.fatal());
    const auto r3 = w2->call (big, 5000);
    sldt::note ("exit_during_send", std::string (kindName (r3.kind)) + " " + r3.detail);
    CHECK (r3.kind != CallResult::Ok);
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-002
TEST (Worker, N09_002_ScratchNeverFollowsALinkIntoASource)
{
    Env e ("w-scratchlink");
    // R-002: data/scratch is a link to the source root
    fsys::remove_all (e.data / "scratch");
    std::error_code ec; fsys::create_directory_symlink (e.src, e.data / "scratch", ec);
#if defined(_WIN32)
    if (ec) { const std::string cmd = "cmd /c mklink /J \"" + (e.data / "scratch").string() + "\" \"" + e.src.string() + "\" >NUL 2>&1"; ec.clear(); if (std::system (cmd.c_str()) != 0) ec = std::make_error_code (std::errc::not_supported); }
#endif
    if (ec) { sldt::skip ("cannot create a directory link here"); return; }
    const auto before = snapshot (e.src);
    fs::SafeWriter sw (e.reg);
    WorkerPool pool (kTestWorker, &sw, "data");
    std::string err;
    Worker* w = pool.get ("scan", err);
    CHECK (w == nullptr);
    CHECK (err.find ("scratch_refused") == 0);
    sldt::note ("refusal", err);
    CHECK_EQ (snapshot (e.src), before);
    // a pre-created name is refused too (never adopted)
    fsys::remove (e.data / "scratch");
    fsys::create_directories (e.data / "scratch" / "taken");
    CHECK_EQ (sw.makePrivateDir ("data", "scratch/taken").status.error, std::string ("exists"));
    // cleanup never follows a link planted inside our own scratch
    auto d = sw.makePrivateDir ("data", "scratch/mine");
    CHECK (d.status.ok);
    fsys::create_directory_symlink (e.src, fsys::path (d.absPath) / "evil", ec);
    std::ofstream (fsys::path (d.absPath) / "f.tmp") << "x";
    {   // N13/N15 SLD-G1a-019/021: a planted link and a file the app did not create (written here with ofstream) are
        // foreign content - retained and reported, never followed
        const auto r = sw.removeOwnedTree ("data", "scratch/mine", d.identity, d.token);
        sldt::note ("planted_link_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
        CHECK (! r.ok); CHECK_EQ (r.error, std::string ("foreign_residue_retained"));
        CHECK (fsys::exists (fsys::path (d.absPath) / "f.tmp"));
        CHECK (fsys::is_symlink (fsys::path (d.absPath) / "evil") == ! ec);
    }
    CHECK_EQ (snapshot (e.src), before);
    // and never removes a directory that is not the one we created
    auto d2 = sw.makePrivateDir ("data", "scratch/other");
    CHECK (d2.status.ok); sldt::note ("d2", d2.absPath + " " + d2.status.error);
    std::error_code rmEc; fsys::remove_all (fsys::path (d2.absPath), rmEc); fsys::create_directory (fsys::path (d2.absPath), rmEc);
    { std::ofstream (fsys::path (d2.absPath) / "keep.txt") << "someone else's"; }
    sldt::note ("recreate", rmEc.message() + " exists=" + std::to_string (fsys::exists (fsys::path (d2.absPath))));
    sldt::note ("keep_before", std::to_string (fsys::exists (fsys::path (d2.absPath) / "keep.txt")));
    const auto rr = sw.removeOwnedTree ("data", "scratch/other", d2.identity, d2.token);
    sldt::note ("remove", rr.error + " | " + rr.detail);
    CHECK (rr.error.rfind ("not_owned", 0) == 0);
    CHECK (fsys::exists (fsys::path (d2.absPath) / "keep.txt"));
}


// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-008
TEST (Worker, N09_008_WorkerOpensBeneathTheRootByHandles)
{
    Env e ("w-beneath");
    std::ofstream (e.src / "a.wav") << "RIFF....";
    fsys::create_directories (e.base / "Elsewhere"); std::ofstream (e.base / "Elsewhere" / "secret.wav") << "SECRET";
    std::string err;
    auto w = Worker::spawn (kProduct, "scan", {}, "", err);
    CHECK (w != nullptr); if (! w) return;
    // a bare path is no longer accepted
    { auto r = req ("hash"); r.set ("path", mj::Value::string ((e.src / "a.wav").string())); CHECK_EQ (w->call (r, 10000).detail, std::string ("bad_request")); }
    // a parent redirect: a directory link inside the root pointing outside it is never followed
    std::error_code ec; fsys::create_directory_symlink (e.base / "Elsewhere", e.src / "redirect", ec);
    if (! ec)
    {
        auto r = req ("hash"); for (auto& kv : sourceRefIn (e.src.string(), "redirect/secret.wav").o) r.set (kv.first, kv.second);
        CHECK_EQ (w->call (r, 10000).detail, std::string ("link"));
    }
    // a swapped root (same path, different folder) is refused
    {
        auto r = reqFor ("hash", e.src / "a.wav");
        fsys::rename (e.src, e.base / "SamplesOld"); fsys::create_directories (e.src); std::ofstream (e.src / "a.wav") << "OTHER";
        CHECK_EQ (w->call (r, 10000).detail, std::string ("root_swapped"));
    }
    // "..", absolute and device names in rel are refused
    for (const std::string bad : { "../Elsewhere/secret.wav", "/etc/passwd", "a/../../x" })
    {
        auto r = req ("hash"); for (auto& kv : sourceRefIn (e.src.string(), bad).o) r.set (kv.first, kv.second);
        CHECK (w->call (r, 10000).kind == CallResult::Error);
    }
}

// L0b WP6 finding (synthetic corpus through real workers: valid files quarantined, "crashed signal 9", ~1 run in 2).
// Linux PR_SET_PDEATHSIG fires when the THREAD that forked the worker exits, not the process. The scanner leases
// workers from short-lived per-chunk threads; a worker forked by one chunk thread was SIGKILLed when that thread ended,
// while the next chunk's thread was already using it. A leased worker must outlive the thread that spawned it.
TEST (Worker, L0b_WorkerOutlivesTheThreadThatSpawnedIt)
{
    Env e ("w-thread");
    fs::SafeWriter sw (e.reg);
    WorkerPool pool (kTestWorker, &sw, "data");
    std::uint64_t serial = 0; bool spawned = false;
    std::thread t ([&] { std::string err; auto l = pool.lease ("scan", err, 5000); spawned = (bool) l; if (l) serial = l.serial(); });
    t.join();                                                                     // the spawning thread has ended
    CHECK (spawned);
    std::this_thread::sleep_for (std::chrono::milliseconds (300));
    std::string err; auto l = pool.lease ("scan", err, 5000);
    CHECK ((bool) l);
    if (l)
    {
        CHECK_EQ (l.serial(), serial);                                            // the same worker, still alive
        mj::Value q = mj::Value::object(); q.set ("op", mj::Value::string ("test_slow_ok")); q.set ("ms", mj::Value::integer (50));
        const auto r = l.get()->call (q, 10000);
        sldt::note ("call", std::string (r.kind == CallResult::Ok ? "ok" : "not ok: ") + r.detail);
        CHECK (r.kind == CallResult::Ok);
    }
}

// N20 (found while making the worker-peak figure honest): before exec, a forked worker still carries a copy of the
// parent's memory. Sampling it then charged the UI's memory to the worker's 512 MB limit: with a large UI, a valid file
// could be quarantined as "over limit". The spawn must return only after exec: the process it hands back is already the
// worker image, never a copy of this one. Checked directly (/proc/<pid>/exe) right after each spawn, with a large heap.
TEST (Worker, N20_SpawnReturnsOnlyAfterExec)
{
#ifdef _WIN32
    sldt::skip ("POSIX fork/exec");
#else
    std::vector<char> big ((size_t) 600 << 20);
    for (size_t i = 0; i < big.size(); i += 4096) big[i] = (char) (i >> 12);              // resident in THIS process
    const std::string workerReal = std::filesystem::canonical (kTestWorker).string();
    int preExec = 0, bigChild = 0;
    for (int i = 0; i < 20; ++i)
    {
        std::string err; WorkerLimits lim;
        auto w = Worker::spawn (kTestWorker, "scan", lim, "", err);
        CHECK ((bool) w); if (! w) break;
        char buf[4096]; const ssize_t n = ::readlink (("/proc/" + std::to_string (w->pid()) + "/exe").c_str(), buf, sizeof buf - 1);
        const std::string exe = n > 0 ? std::string (buf, (size_t) n) : std::string();
        if (exe != workerReal) ++preExec;
        std::ifstream st ("/proc/" + std::to_string (w->pid()) + "/status"); std::string line;
        while (std::getline (st, line)) if (line.rfind ("VmRSS:", 0) == 0 && std::stoll (line.substr (6)) > 256 * 1024) ++bigChild;
        w->kill();
    }
    sldt::note ("spawns_seen_before_exec", std::to_string (preExec));
    sldt::note ("children_over_256MB_rss", std::to_string (bigChild));
    sldt::note ("parent_heap", std::to_string (big.size()) + " bytes touched (" + std::to_string ((int) big[8192]) + ")");
    CHECK_EQ (preExec, 0);
    CHECK_EQ (bigChild, 0);
#endif
}
