// SLD-G2a-001 (N25 §3): the quit/close deadline is end-to-end and the WAL of a source removal is bounded. Every test
// measures ELAPSED time against the stated deadline (not only the returned bool), and checks what survives a reopen.
// Synthetic files only.
#include "T.h"
#include "JuceUtil.h"
#include "AppModel.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "store/Db.h"
#include "worker/WorkerHost.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <tlhelp32.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
using Clock = std::chrono::steady_clock;
// threads of this process (no leaked thread after a close: the count returns to what it was before the model existed)
int threadCount()
{
#ifdef _WIN32
    int n = 0; const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot (TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    THREADENTRY32 t {}; t.dwSize = sizeof t;
    for (BOOL ok = Thread32First (snap, &t); ok; ok = Thread32Next (snap, &t)) if (t.th32OwnerProcessID == pid) ++n;
    CloseHandle (snap); return n;
#else
    int n = 0; std::error_code ec;
    for (auto it = fsys::directory_iterator ("/proc/self/task", ec); ! ec && it != fsys::directory_iterator(); it.increment (ec)) ++n;
    return n;
#endif
}
long long msSince (Clock::time_point a) { return (long long) std::chrono::duration_cast<std::chrono::milliseconds> (Clock::now() - a).count(); }

// a library with one real sample (with a favourite = an acknowledged owner edit) and `rows` synthetic index rows
struct Big
{
    fsys::path base; app::AppModel m; std::string root, err;
    explicit Big (const char* name, int rows) : base (sldt::tempDir (name))
    {
        sldj::writeAudio (jf (base / "Src" / "a.wav"), { sldj::noise (4000, 3) }, 48000, 16);
        CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
        CHECK (m.addSource (s8 (base / "Src")).ok);
        for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
        CHECK (m.scanSource (root).completed);
        auto rowsA = m.discoverPage ({}, 0, 10);
        CHECK (rowsA.size() == 1);
        if (! rowsA.empty()) CHECK (m.tagItems (rowsA, "owner-edit", true).ok == 1);   // an acknowledged owner edit
        CHECK (m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < ?)"
                                   " INSERT INTO files (root_id, rel_path, generation, state, content_hash, pcm_id, size, format)"
                                   " SELECT ?, 'syn/' || x || '.wav', 1, 'present', lower (hex (randomblob (32))), lower (hex (randomblob (16))), 1000 + x, 'wav' FROM c",
                                   { (std::int64_t) rows, root }).ok);
        CHECK (m.index().db().exec ("PRAGMA wal_checkpoint(TRUNCATE)").ok);   // a finished scan leaves a checkpointed index
    }
};

// starts a removal on the model's thread and returns once it is inside its batches
std::atomic<bool> gRemovalInterrupted { false };
bool startRemovalAndWaitForBatches (Big& B, std::atomic<int>& batches)
{
    gRemovalInterrupted = false;
    app::AppModel::testRemovalPhase = [&] (const char* p) { if (std::strcmp (p, "batch") == 0) ++batches; else if (std::strcmp (p, "rows_interrupted") == 0) gRemovalInterrupted = true; };
    if (! B.m.startRemoveSource (B.root, {})) return false;
    for (int i = 0; i < 4000 && batches.load() < 3; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (2));
    return batches.load() >= 3;
}

void reopenAndCheck (const fsys::path& base, const std::string& root, const std::vector<std::string>& acknowledged = {}, bool finish = true)
{
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    bool removed = false; for (auto& x : m.roots()) if (x.id == root) removed = x.state == "removed";
    CHECK (removed);                                                         // the removal itself is durable
    CHECK (m.discoverCount ({}) == 0);                                       // its leftover rows are hidden meanwhile
    CHECK (m.userData().db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'owner-edit'").value_or (0) == 1);   // the owner's edit survived
    for (auto& t : acknowledged)                                             // every edit acknowledged during the close survived
        CHECK (m.userData().db().scalarInt ("SELECT count(*) FROM tags WHERE name = ?", { t }).value_or (0) == 1);
    if (! finish) { CHECK (m.close (10000)); return; }
    // the next indexing run finishes the removal (B5-05) under the same WAL bound, and the index is coherent afterwards
    auto done = std::make_shared<std::atomic<bool>> (false);
    CHECK (m.startScan ({ root }, {}, [done] (const std::string&) { done->store (true); }));
    const auto tp = Clock::now();
    for (int i = 0; i < 60000 && ! done->load(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    sldt::note ("purge_of_the_rest_s", std::to_string (msSince (tp) / 1000));
    CHECK (done->load());
    CHECK (m.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { root }).value_or (-1) == 0);
    { std::vector<store::Row> qc; CHECK (m.index().db().query ("PRAGMA quick_check", {}, qc).ok && qc.size() == 1 && std::get<std::string> (qc[0][0]) == "ok"); }
    CHECK (m.removalWalPeak() <= app::AppModel::kRemovalWalBound);
    CHECK (m.close (10000));
}
} // namespace

// close(1000) and close(5000) during the removal of a 600k-row source: each returns within its deadline (+250 ms for the
// stores to close), complete, and the removal is durable, hidden and finished later; the owner's edit is kept
TEST (G2a001, CloseMeetsItsDeadlineDuringALargeRemoval)
{
    // the process-wide worker spawner thread (WorkerHost.cpp Spawner::get: one per process, never destroyed) starts with the
    // first worker; it is started here so the baseline includes it and any further thread is a leak
    worker::warmSpawnerForTests();
    for (int deadline : { 1000, 5000 })
    {
        const int threadsBefore = threadCount();
        auto Bp = std::make_unique<Big> (deadline == 1000 ? "g2a1-close1" : "g2a1-close5", 600000);
        auto& B = *Bp;
        std::atomic<int> batches { 0 };
        app::AppModel::DiscoverFilter aWav; aWav.text = "a.wav";
        const auto row = B.m.discoverPage (aWav, 0, 1);                       // before the removal hides it
        CHECK (row.size() == 1);
        CHECK (startRemovalAndWaitForBatches (B, batches));
        // owner edits in flight while the close runs: every one acknowledged (ok) must survive the reopen
        std::vector<std::string> acknowledged; std::mutex ackMu; std::atomic<bool> editing { true };
        std::thread editor ([&]
        {
            for (int i = 0; editing.load() && i < 1000; ++i)
            {
                const auto tag = "close-edit-" + std::to_string (i);
                if (row.size() == 1 && B.m.tagItems (row, tag, true).ok == 1) { std::lock_guard<std::mutex> g (ackMu); acknowledged.push_back (tag); }
            }
        });
        std::atomic<int> acked { 0 };
        {   // the close starts once at least one edit has been acknowledged (edits are really in flight)
            for (int i = 0; i < 1000 && acked.load() == 0; ++i)
            {
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
                std::lock_guard<std::mutex> g (ackMu); acked = (int) acknowledged.size();
            }
        }
        const auto t0 = Clock::now();
        const bool ok = B.m.close (deadline);
        const auto ms = msSince (t0);
        editing = false; editor.join();
        app::AppModel::testRemovalPhase = nullptr;
        sldt::note ("edits_acknowledged_during_close", std::to_string (acknowledged.size()));
        CHECK (gRemovalInterrupted.load());                                   // the close really interrupted the removal
        CHECK (! acknowledged.empty());                                       // edits were really in flight
        const auto o = B.m.lastClose();
        sldt::note ("deadline_" + std::to_string (deadline) + "_elapsed_ms", std::to_string (ms) + " (" + o.phase + ", batches " + std::to_string (batches.load()) + ")");
        CHECK (ok);
        CHECK (o.complete);
        CHECK (ms <= deadline + 250);
        const auto walLeft = [&] { std::error_code ec; return fsys::exists (B.base / "Data" / "index.sqlite-wal", ec) ? (long long) fsys::file_size (B.base / "Data" / "index.sqlite-wal", ec) : 0LL; }();
        sldt::note ("index_wal_left_bytes", std::to_string (walLeft));       // committed, not checkpointed at close (a cache)
        reopenAndCheck (B.base, B.root, acknowledged, false);   // finishing it: the next test (a removal of real-key rows is
                                                                  // I/O-bound - minutes at 600k on a Windows CI disk)
        const auto base = B.base;
        Bp.reset();
        // no leaked thread: the closed model (and the reopened one) left none behind (the OS may take a moment to reap)
        int threadsAfter = threadCount();
        for (int i = 0; i < 200 && threadsAfter > threadsBefore; ++i) { std::this_thread::sleep_for (std::chrono::milliseconds (10)); threadsAfter = threadCount(); }
        sldt::note ("threads_before_after", std::to_string (threadsBefore) + " / " + std::to_string (threadsAfter));
        CHECK (threadsBefore > 0 && threadsAfter <= threadsBefore);
        std::error_code ec; fsys::remove_all (base, ec);
    }
}

// a removal interrupted by close(1000) is durable and hidden, and the next indexing finishes it under the WAL bound
// (smaller than the close test so that the finish fits CI time on Windows; same mechanism)
TEST (G2a001, AnInterruptedRemovalIsFinishedByTheNextIndexing)
{
    auto Bp = std::make_unique<Big> ("g2a1-finish", 60000);
    auto& B = *Bp;
    std::atomic<int> batches { 0 };
    CHECK (startRemovalAndWaitForBatches (B, batches));
    const auto t0 = Clock::now();
    CHECK (B.m.close (1000));
    sldt::note ("close_ms", std::to_string (msSince (t0)));
    app::AppModel::testRemovalPhase = nullptr;
    CHECK (gRemovalInterrupted.load());
    const auto base = B.base; const auto root = B.root;
    Bp.reset();
    {   // G2P-06: the finish keeps WAL+SHM within THIS index's bound (25 %, or the 1 MiB floor)
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
        std::error_code ec;
        const auto idxBytes = (std::uint64_t) fsys::file_size (base / "Data" / "index.sqlite", ec);
        const auto bound = std::max<std::uint64_t> (app::AppModel::kRemovalWalFloor, std::min<std::uint64_t> (app::AppModel::kRemovalWalBound, idxBytes / 4));
        auto done = std::make_shared<std::atomic<bool>> (false);
        CHECK (m.startScan ({ root }, {}, [done] (const std::string&) { done->store (true); }));
        for (int i = 0; i < 120000 && ! done->load(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
        CHECK (done->load());
        sldt::note ("finish_wal_peak_bytes / bound / index", std::to_string (m.removalWalPeak()) + " / " + std::to_string (bound) + " / " + std::to_string (idxBytes));
        CHECK (m.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { root }).value_or (-1) == 0);
        CHECK (m.removalWalPeak() > 0 && m.removalWalPeak() <= bound);
        CHECK (m.index().db().scalarInt ("PRAGMA synchronous").value_or (-1) == 2);   // FULL again after the removal
        CHECK (m.close (10000));
    }
    std::error_code ec; fsys::remove_all (base, ec);
}

// G2P-06: a quit's interrupt really cuts off a running INDEX statement (seconds of work stop within milliseconds), is
// sticky (a later index statement and checkpoint are refused, so nothing computed from a failed read can commit), and
// never reaches the user data; the next session's index is fully usable
TEST (G2a001, AQuitInterruptsTheIndexWriterOnlyAndStickily)
{
    Big B ("g2a1-interrupt", 1000);
    std::atomic<bool> finished { false }; store::DbResult r; Clock::time_point tEnd;
    std::thread slow ([&]
    {
        std::vector<store::Row> rows;
        r = B.m.index().db().query ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 400000000) SELECT count(*) FROM c", {}, rows);
        tEnd = Clock::now(); finished = true;
    });
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
    CHECK (! finished.load());                                               // it is running
    const auto t0 = Clock::now();
    B.m.requestStop();
    slow.join();
    const auto ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds> (tEnd - t0).count();
    sldt::note ("statement_stopped_after_ms", std::to_string (ms));
    CHECK (! r.ok && r.code == 9);                                            // SQLITE_INTERRUPT
    CHECK (ms <= 250);
    CHECK (! B.m.index().db().scalarInt ("SELECT 1").has_value());           // sticky: refused
    CHECK (B.m.index().db().checkpointBounded (10).rc == 9);
    CHECK (B.m.userData().db().scalarInt ("SELECT 1").value_or (0) == 1);   // the user data is untouched by it
    CHECK (B.m.close (10000));
    app::AppModel m; std::string err;                                       // next session: the index works
    CHECK (m.open (s8 (B.base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.index().db().scalarInt ("SELECT count(*) FROM files").value_or (0) > 1000);
    CHECK (m.index().db().run ("INSERT INTO meta (key, value) VALUES ('g2p-probe', '1')", {}).ok);
    CHECK (m.close (10000));
}

// a removal that runs to the end keeps WAL+SHM within its bound (32 MiB and 25 % of the index; 1 MiB for an index under
// 4 MiB, where a commit's fixed cost would otherwise force one-row batches - disclosed)
TEST (G2a001, RemovalWalStaysWithinItsBound)
{
  for (int rows : { 300000, 3000 })                                          // a large index, and one under 4 MiB (the floor)
  {
    Big B (rows > 10000 ? "g2a1-wal" : "g2a1-wal-small", rows);
    std::error_code ec;
    const auto idxBytes = (std::uint64_t) fsys::file_size (B.base / "Data" / "index.sqlite", ec);
    const auto bound = std::max<std::uint64_t> (app::AppModel::kRemovalWalFloor, std::min<std::uint64_t> (app::AppModel::kRemovalWalBound, idxBytes / 4));
    const auto st = B.m.removeSource (B.root);
    sldt::note ("index_bytes", std::to_string (idxBytes));
    sldt::note ("bound_bytes", std::to_string (bound));
    sldt::note ("removal_wal_shm_peak_bytes", std::to_string (B.m.removalWalPeak()));
    sldt::note ("removal", st.ok ? (st.detail.empty() ? std::string ("complete") : st.detail) : st.error);
    CHECK (st.ok && st.detail.empty());
    CHECK (B.m.removalWalPeak() > 0);
    CHECK (B.m.removalWalPeak() <= bound);                                   // checkpointed BEFORE a batch would cross it
    if (idxBytes / 4 >= app::AppModel::kRemovalWalFloor) CHECK (B.m.removalWalPeak() <= idxBytes / 4);   // L-P7: <= 25 % of the index
    CHECK (B.m.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { B.root }).value_or (-1) == 0);
    CHECK (B.m.index().db().scalarInt ("PRAGMA synchronous").value_or (-1) == 2);   // G2P-06: FULL again after the removal
    CHECK (B.m.close (10000));
  }
}

// a large collected export is cancelled mid-copy: it returns within 500 ms of the cancel, publishes nothing
TEST (G2a001, ALargeCopyStopsWithinACancel)
{
    const fsys::path base (sldt::tempDir ("g2a1-copy"));
    const auto app = base / "App", src = base / "Samples", data = base / "AppData", exp1 = base / "Exports";
    for (auto& d : { app, src, data, exp1 }) fsys::create_directories (d);
    const fsys::path exe (SLD_PRODUCT_EXE);
    fsys::copy_file (exe, app / exe.filename());
    fs::RootRegistry reg;
    CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
    CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
    CHECK (reg.add ("exp1", s8 (exp1), fs::RootKind::Export).ok);
    fs::SafeWriter w (reg);
    worker::WorkerPool pool (s8 (app / exe.filename()), &w, "data", worker::WorkerLimits {}, 2);
    store::UserData ud; CHECK (ud.open (reg, "data").ok);
    std::int64_t did = 0; std::string err; std::vector<kit::DraftIssue> iss;
    CHECK (kit::Draft::create (ud, "Big", did, err));
    kit::Draft d; CHECK (d.load (ud, did, iss, err));
    const int frames = 48000 * 240;                                          // one 4-minute 24-bit sample (~34 MB)
    sldj::writeAudio (jf (src / "long.wav"), { sldj::noise (frames, 9, 0.5f, 1.0, 48000) }, 48000, 24);
    kit::SampleChoice c; c.rootId = "src"; c.rel = "long.wav"; c.absPath = kit::absPathIn (reg, "src", c.rel); c.role = "Kick";
    const auto id = kit::identify (pool, reg, c.absPath, true);
    CHECK (id.ok);
    c.contentHash = id.contentHash; c.pcmId = id.pcmId; c.rate = 48000; c.channels = 1; c.frames = frames;
    CHECK (d.assign (0, -1, c).empty());
    std::vector<kit::DraftIssue> bi; const auto k = d.build (reg, bi);
    std::atomic<bool> cancel { false };
    kit::Exporter ex (reg, w, pool, "data");
    ex.wait = { &cancel, 30000 };
    Clock::time_point tCancel; std::thread canceller;
    ex.testHook = [&] (const std::string& stage, const std::string&)
    {
        if (stage == "validated") canceller = std::thread ([&] { std::this_thread::sleep_for (std::chrono::milliseconds (15)); tCancel = Clock::now(); cancel.store (true); });
    };
    const auto r = ex.collected (k, "exp1", "Collected");
    const auto tReturn = Clock::now();
    if (canceller.joinable()) canceller.join();                              // G2S-09: tCancel is read only after the join
    const auto ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds> (tReturn - tCancel).count();
    sldt::note ("ms_from_cancel_to_return", std::to_string (ms));
    sldt::note ("result", r.ok ? "ok" : (r.issues.empty() ? std::string ("failed") : r.issues[0].code + " " + r.issues[0].detail));
    CHECK (! r.ok);
    CHECK (ms <= 500);
    bool visible = false; for (auto& e : fsys::directory_iterator (exp1)) visible |= e.path().filename().string().rfind ("Collected", 0) == 0;
    CHECK (! visible);                                                       // nothing published
}
