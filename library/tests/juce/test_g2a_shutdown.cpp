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
                                   " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c",
                                   { (std::int64_t) rows, root }).ok);
        CHECK (m.index().db().exec ("PRAGMA wal_checkpoint(TRUNCATE)").ok);   // a finished scan leaves a checkpointed index
    }
};

// starts a removal on the model's thread and returns once it is inside its batches
bool startRemovalAndWaitForBatches (Big& B, std::atomic<int>& batches)
{
    app::AppModel::testRemovalPhase = [&] (const char* p) { if (std::strcmp (p, "batch") == 0) ++batches; };
    if (! B.m.startRemoveSource (B.root, {})) return false;
    for (int i = 0; i < 4000 && batches.load() < 3; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (2));
    return batches.load() >= 3;
}

void reopenAndCheck (const fsys::path& base, const std::string& root)
{
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    bool removed = false; for (auto& x : m.roots()) if (x.id == root) removed = x.state == "removed";
    CHECK (removed);                                                         // the removal itself is durable
    CHECK (m.discoverCount ({}) == 0);                                       // its leftover rows are hidden meanwhile
    CHECK (m.userData().db().scalarInt ("SELECT count(*) FROM tags WHERE name = 'owner-edit'").value_or (0) == 1);   // the owner's edit survived
    // the next indexing run finishes the removal (B5-05) under the same WAL bound, and the index is coherent afterwards
    auto done = std::make_shared<std::atomic<bool>> (false);
    CHECK (m.startScan ({ root }, {}, [done] (const std::string&) { done->store (true); }));
    for (int i = 0; i < 12000 && ! done->load(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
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
        CHECK (startRemovalAndWaitForBatches (B, batches));
        const auto t0 = Clock::now();
        const bool ok = B.m.close (deadline);
        const auto ms = msSince (t0);
        app::AppModel::testRemovalPhase = nullptr;
        const auto o = B.m.lastClose();
        sldt::note ("deadline_" + std::to_string (deadline) + "_elapsed_ms", std::to_string (ms) + " (" + o.phase + ", batches " + std::to_string (batches.load()) + ")");
        CHECK (ok);
        CHECK (o.complete);
        CHECK (ms <= deadline + 250);
        const auto walLeft = [&] { std::error_code ec; return fsys::exists (B.base / "Data" / "index.sqlite-wal", ec) ? (long long) fsys::file_size (B.base / "Data" / "index.sqlite-wal", ec) : 0LL; }();
        sldt::note ("index_wal_left_bytes", std::to_string (walLeft));       // committed, not checkpointed at close (a cache)
        reopenAndCheck (B.base, B.root);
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

// a removal that runs to the end keeps WAL+SHM within its bound (8 MiB and 25 % of the index)
TEST (G2a001, RemovalWalStaysWithinItsBound)
{
    Big B ("g2a1-wal", 300000);
    std::error_code ec;
    const auto idxBytes = (std::uint64_t) fsys::file_size (B.base / "Data" / "index.sqlite", ec);
    const auto bound = std::max<std::uint64_t> (1u << 20, std::min<std::uint64_t> (app::AppModel::kRemovalWalBound, idxBytes / 4));
    const auto st = B.m.removeSource (B.root);
    sldt::note ("index_bytes", std::to_string (idxBytes));
    sldt::note ("bound_bytes", std::to_string (bound));
    sldt::note ("removal_wal_shm_peak_bytes", std::to_string (B.m.removalWalPeak()));
    sldt::note ("removal", st.ok ? (st.detail.empty() ? std::string ("complete") : st.detail) : st.error);
    CHECK (st.ok && st.detail.empty());
    CHECK (B.m.removalWalPeak() > 0);
    CHECK (B.m.removalWalPeak() <= bound);                                   // checkpointed BEFORE a batch would cross it
    CHECK (B.m.removalWalPeak() <= idxBytes / 4);                            // L-P7: WAL+SHM <= 25 % of the index
    CHECK (B.m.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { B.root }).value_or (-1) == 0);
    CHECK (B.m.close (10000));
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
    const auto ms = msSince (tCancel);
    if (canceller.joinable()) canceller.join();
    sldt::note ("ms_from_cancel_to_return", std::to_string (ms));
    sldt::note ("result", r.ok ? "ok" : (r.issues.empty() ? std::string ("failed") : r.issues[0].code + " " + r.issues[0].detail));
    CHECK (! r.ok);
    CHECK (ms <= 500);
    bool visible = false; for (auto& e : fsys::directory_iterator (exp1)) visible |= e.path().filename().string().rfind ("Collected", 0) == 0;
    CHECK (! visible);                                                       // nothing published
}
