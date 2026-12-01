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
    auto r = req ("hash"); r.set ("path", mj::Value::string ((e.src / "big.bin").string()));
    auto h = w->call (r, 0);
    CHECK_EQ (std::string (kindName (h.kind)), std::string ("ok"));
    CHECK_EQ (h.result.get ("sha256").s, expect);
    CHECK (h.result.get ("stable").b);
    auto p = req ("preflight"); p.set ("path", mj::Value::string ((e.src / "tone.wav").string()));
    auto pr = w->call (p, 10000);
    CHECK (pr.result.get ("supported").b); CHECK_EQ (pr.result.get ("frames").i, (std::int64_t) 100);
    // links are never followed by the worker
    std::error_code ec; fsys::create_symlink (e.src / "big.bin", e.src / "link.bin", ec);
    if (! ec)
    {
        auto l = req ("hash"); l.set ("path", mj::Value::string ((e.src / "link.bin").string()));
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
    WorkerPool pool (kTestWorker, (e.data / "scratch").string());
    Dispatcher d (pool, q);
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
    WorkerPool pool (kTestWorker, (e.data / "scratch").string());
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
    WorkerPool pool (kTestWorker, (e.data / "scratch").string(), {}, 5);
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
    const auto scratch = (e.data / "scratch" / "t").string();
    std::string err;
    CHECK (makeScratchDir (scratch, err));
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
    auto r = req ("hash"); r.set ("path", mj::Value::string ((e.src / "s.wav").string())); r.set ("test_hold_ms", mj::Value::integer (1500));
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
