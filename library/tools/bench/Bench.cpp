// L0b WP7 - budget measurements on a synthetic library (N01 §10, T-L11; owner budget: 2 workers x 512 MB, UI 800 MB,
// audition cache 256 MB). Everything runs through the product AppModel and real workers (the product exe).
//   sld_bench --exe <SampleLibraryDudu> --dir <empty work folder> [--files 100000] [--queries 200]
// Prints one JSON object. Synthetic material only. Real-PC figures are P-1a; these are CI/build-machine figures.
#include "AppModel.h"
#include "AsyncCount.h"
#include "Corpus.h"
#include "util/Platform.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <psapi.h>
#else
 #include <sys/resource.h>
 #include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;
using Clock = std::chrono::steady_clock;

namespace
{
double msSince (Clock::time_point t) { return std::chrono::duration<double, std::milli> (Clock::now() - t).count(); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::uint64_t rssBytes()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS c {}; GetProcessMemoryInfo (GetCurrentProcess(), &c, sizeof c); return c.WorkingSetSize;
#else
    long pages = 0, rss = 0; std::ifstream f ("/proc/self/statm"); f >> pages >> rss; return (std::uint64_t) rss * (std::uint64_t) sysconf (_SC_PAGESIZE);
#endif
}
std::uint64_t peakRssBytes()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS c {}; GetProcessMemoryInfo (GetCurrentProcess(), &c, sizeof c); return c.PeakWorkingSetSize;
#else
    rusage u {}; getrusage (RUSAGE_SELF, &u); return (std::uint64_t) u.ru_maxrss * 1024;
#endif
}
double cpuSeconds()
{
#ifdef _WIN32
    FILETIME a, b, k, u; GetProcessTimes (GetCurrentProcess(), &a, &b, &k, &u);
    auto t = [] (FILETIME f) { return (double) (((std::uint64_t) f.dwHighDateTime << 32) | f.dwLowDateTime) / 1e7; };
    return t (k) + t (u);
#else
    rusage u {}; getrusage (RUSAGE_SELF, &u);
    return (double) u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6 + (double) u.ru_stime.tv_sec + u.ru_stime.tv_usec / 1e6;
#endif
}
std::string pct (std::vector<double> v)
{
    if (v.empty()) return "null";
    std::sort (v.begin(), v.end());
    auto at = [&] (double q) { return v[std::min (v.size() - 1, (size_t) (q * (double) (v.size() - 1) + 0.5))]; };
    char b[160]; std::snprintf (b, sizeof b, "{\"n\":%zu,\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f}", v.size(), at (0.5), at (0.95), at (0.99), v.back());
    return b;
}
std::vector<double> queries (app::AppModel& m, int n, std::uint64_t seed)
{
    static const char* words[] = { "g", "pad", "tone", "hit", "voice", "drone", "bell", "-near", "renamed", "g1/g2", "g3 pad", "x", "click 7", "swell" };
    static const char* facts[] = { "", "", "", "digital_silence", "float", "identical_channels", "grid_below_container" };
    std::vector<double> ms;
    std::uint64_t r = seed;
    for (int i = 0; i < n; ++i)
    {
        r = r * 6364136223846793005ull + 1442695040888963407ull;
        app::AppModel::DiscoverFilter f;
        f.text = words[(r >> 33) % 14]; f.fact = facts[(r >> 40) % 7]; f.duplicatesOnly = ((r >> 50) & 7) == 0; f.format = ((r >> 54) & 3) == 0 ? "aiff" : "";
        const auto t0 = Clock::now();
        const auto total = m.discoverCount (f);
        const auto offset = total > 200 ? (std::int64_t) ((r >> 20) % (std::uint64_t) (total - 200)) : 0;
        m.discoverPage (f, offset, 200);
        ms.push_back (msSince (t0));
    }
    return ms;
}
} // namespace

int main (int argc, char** argv)
{
    std::string exe, dir; int files = 100000, nq = 200;
    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--exe") exe = v; else if (k == "--dir") dir = v; else if (k == "--files") files = std::stoi (v); else if (k == "--queries") nq = std::stoi (v);
    }
    if (exe.empty() || dir.empty()) { std::fprintf (stderr, "usage: sld_bench --exe <product> --dir <empty folder> [--files N] [--queries N]\n"); return 2; }
    const fsys::path base = fsys::u8path (dir);
    fsys::create_directories (base / "Src"); fsys::create_directories (base / "Src2"); fsys::create_directories (base / "Src3");
    std::map<std::string, std::string> out;
    auto put = [&] (const std::string& k, const std::string& v) { out[k] = v; std::fprintf (stderr, "%s = %s\n", k.c_str(), v.c_str()); };
    auto num = [] (double d) { char b[64]; std::snprintf (b, sizeof b, "%.3f", d); return std::string (b); };

    // corpus
    sldc::Spec sp; sp.files = files; sp.depth = 3; sp.fanout = 10; sp.perDir = 120;
    sldc::Manifest man; std::string e;
    auto t = Clock::now();
    if (! sldc::synthetic (s8 (base / "Src"), sp, man, e)) { std::fprintf (stderr, "corpus: %s\n", e.c_str()); return 1; }
    put ("corpus_files", std::to_string (files)); put ("corpus_bytes", std::to_string (man.totalBytes)); put ("corpus_digest", "\"" + man.digest() + "\"");
    put ("corpus_generate_s", num (msSince (t) / 1000));
    sldc::Spec sp2 = sp; sp2.files = std::max (2000, files / 5); sp2.seed = 77;
    sldc::Manifest man2; if (! sldc::synthetic (s8 (base / "Src2"), sp2, man2, e)) return 1;
    sldc::Spec sp3 = sp2; sp3.seed = 78; sldc::Manifest man3; if (! sldc::synthetic (s8 (base / "Src3"), sp3, man3, e)) return 1;   // never indexed before the cancel test

    std::string src1, src2, src3;
    {
        app::AppModel m; std::string err;
        t = Clock::now();
        if (! m.open (s8 (base / "Data"), exe, err)) { std::fprintf (stderr, "open: %s\n", err.c_str()); return 1; }
        put ("open_first_ms", num (msSince (t)));
        for (auto d : { "Src", "Src2", "Src3" }) { const auto a = m.addSource (s8 (base / d)); put (std::string ("add_") + d, a.ok ? "\"ok\"" : "\"" + a.error + "\""); }
        for (auto& r : m.roots()) if (r.kind == "source") (r.path.find ("Src2") != std::string::npos ? src2 : r.path.find ("Src3") != std::string::npos ? src3 : src1) = r.id;
        // L-P5 indexing rate (real workers, 2 max)
        t = Clock::now();
        const auto rep = m.scanSource (src1);
        const double secs = msSince (t) / 1000;
        put ("scan_completed", rep.completed ? "true" : "false");
        put ("scan_identified", std::to_string (rep.identified));
        put ("scan_s", num (secs)); put ("LP5_files_per_s", num ((double) rep.identified / secs));
        m.applyIndexEvents();
        put ("worker_cap", std::to_string (m.pool().maxWorkers()));
        // L-P2 idle
        put ("LP2_filter_idle_ms", pct (queries (m, nq, 1)));
        // L-P2 while indexing: the second source is indexed while queries run
        std::atomic<bool> done { false };
        std::thread idx ([&] { m.scanSource (src2); done = true; });
        std::vector<double> during; std::uint64_t walPeak = 0;
        auto walNow = [&] { std::uint64_t n = 0; std::error_code e2; for (auto f : { "index.sqlite-wal", "index.sqlite-shm" }) { const auto z = fsys::file_size (base / "Data" / f, e2); if (! e2) n += z; } return n; };
        while (! done) { auto q = queries (m, 10, (std::uint64_t) during.size() + 7); during.insert (during.end(), q.begin(), q.end()); walPeak = std::max (walPeak, walNow()); }
        idx.join();
        m.applyIndexEvents();
        put ("LP2_filter_while_indexing_ms", pct (during));
        put ("LP7_wal_shm_peak_while_indexing_bytes", std::to_string (walPeak));          // N20 R1-10: the peak, not only the end state
        // L-P4 audition: cold (never decoded) and prefetched
        app::AppModel::DiscoverFilter all;
        const auto page = m.discoverPage (all, 5000 % std::max<std::int64_t> (1, m.discoverCount (all)), 60);
        std::vector<audition::Item> items;
        for (auto& r : page) { audition::Item it; std::string ie; if (m.auditionItem (r.id, it, ie)) items.push_back (it); }
        std::vector<double> cold, pre;
        if (items.size() >= 60)
        {
            put ("LP4_first_audition_after_start_ms", num (m.auditioner().fetch (items[0], 0, audition::kFirstChunkFrames).ms));   // includes the audition worker's start
            for (int i = 1; i < 30; ++i) cold.push_back (m.auditioner().fetch (items[(size_t) i], 0, audition::kFirstChunkFrames).ms);
            m.auditioner().prefetch (std::vector<audition::Item> (items.begin() + 30, items.end()));
            std::this_thread::sleep_for (std::chrono::seconds (3));
            for (size_t i = 30; i < items.size(); ++i) pre.push_back (m.auditioner().fetch (items[i], 0, audition::kFirstChunkFrames).ms);
        }
        put ("LP4_audition_cold_ms", pct (cold)); put ("LP4_audition_prefetched_ms", pct (pre));
        put ("audition_cache_bytes", std::to_string (m.auditionCache().bytes())); put ("audition_cache_budget", std::to_string (m.auditionCache().budget()));
        // L-P12 cancel: indexing of a root never indexed before is cancelled after 300 ms
        {
            std::atomic<bool> fin { false }; Clock::time_point cancelAt; scan::ScanReport cr;
            std::thread s ([&] { cr = m.scanSource (src3); fin = true; });
            std::this_thread::sleep_for (std::chrono::milliseconds (300));
            cancelAt = Clock::now(); m.cancelScan(); const double signalled = msSince (cancelAt);
            s.join(); put ("LP12_cancel_signalled_ms", num (signalled)); put ("LP12_cancel_quiescent_ms", num (msSince (cancelAt)));
            put ("LP12_cancel_was_running", fin && cr.cancelled ? "true" : "false"); put ("LP12_files_before_cancel", std::to_string (cr.identified));
            m.beginIndexing();                                                              // N20 R1-12: a cancel persists until the next indexing
        }
        // L-P13 idle CPU over 5 s with the session open (prefetcher and pool idle)
        const double c0 = cpuSeconds(); std::this_thread::sleep_for (std::chrono::seconds (5));
        put ("LP13_idle_cpu_percent", num ((cpuSeconds() - c0) / 5.0 * 100.0));
        // L-P8 UI process memory (this process holds the session, Discover connection, cache)
        put ("LP8_ui_rss_mb", num ((double) rssBytes() / 1048576.0)); put ("LP8_ui_peak_rss_mb", num ((double) peakRssBytes() / 1048576.0));
        // L-P7 index size per file
        std::error_code ec;
        const auto db = (double) fsys::file_size (base / "Data" / "index.sqlite", ec);
        const auto total = (double) m.discoverCount (all);
        put ("indexed_files", num (total));
        put ("LP7_index_bytes_per_file", num (db / std::max (1.0, total)));
        std::uint64_t side = 0; for (auto& n : { "index.sqlite-wal", "index.sqlite-shm" }) { const auto s = fsys::file_size (base / "Data" / n, ec); if (! ec) side += s; }
        put ("LP7_wal_shm_bytes", std::to_string (side));
        // ---- L0c/L0d (D5), after the L-P7/L-P8 figures so they keep their L0b meaning: Organise two-phase queries at scale (B1-10: 50k tagged), similarity on real descriptors (L-P3,
        // L-P7 vectors), the facts upgrade and descriptor rates
        {
            app::AppModel::DiscoverFilter allRows;
            const auto n = m.discoverCount (allRows);
            std::vector<app::AppModel::DiscoverRow> batch; int tagged = 0;
            t = Clock::now();
            for (std::int64_t off = 0; off < n && tagged < 50000; off += 1000)
            {   // pages of 1000 (the API's maximum; a larger page is refused and tagged nothing)
                batch = m.discoverPage (allRows, off, 1000);
                std::vector<app::AppModel::DiscoverRow> half; for (size_t i = 0; i < batch.size(); i += 2) half.push_back (batch[i]);
                tagged += m.tagItems (half, "bench", true).ok;
            }
            put ("organise_tagged", std::to_string (tagged)); put ("organise_tag_s", num (msSince (t) / 1000));
            std::vector<double> rq;
            const char* rules[] = { R"({"f":"tag","op":"has","v":"bench"})", R"({"all":[{"f":"tag","op":"has","v":"bench"},{"f":"format","op":"=","v":"wav"}]})",
                                    R"({"not":{"f":"tag","op":"has","v":"bench"}})", R"({"f":"family","op":"in","v":["drums","keys"]})" };
            std::vector<double> coldRule;
            for (int i = 0; i < 120; ++i)
            {
                app::AppModel::DiscoverFilter f; f.rule = rules[i % 4];
                const auto t0 = Clock::now(); std::string re;
                (void) m.discoverCount (f, &re); (void) m.discoverPage (f, (i * 37) % 1000, 100, &re);
                (i < 4 ? coldRule : rq).push_back (msSince (t0));
            }
            // the first query of each rule after the user data changed is "cold" (key sets and the count computed); later
            // queries of the same view reuse them (paging, returning to a view). Both are reported; p95 is over the warm ones
            put ("LP2_rule_query_50k_tagged_ms", pct (rq));
            put ("LP2_rule_query_cold_ms", pct (coldRule));
            // SLD-G2a (N25): the Discover view as the shell runs it - the FIRST PAGE at once, the exact count in the background
            // (app::AsyncCounter). Measured apart: first-page response (cold = first after a user-data change) and count
            // completion; rapid filter changes; owner edits and indexing while counting
            {
                std::mutex mu; std::condition_variable cv; std::vector<app::AsyncCounter::Result> got;
                app::AsyncCounter counter (m, [&] (const app::AsyncCounter::Result& r) { { std::lock_guard<std::mutex> g (mu); got.push_back (r); } cv.notify_all(); });
                auto waitResult = [&] (std::uint64_t gen, int ms)
                {
                    std::unique_lock<std::mutex> g (mu);
                    cv.wait_for (g, std::chrono::milliseconds (ms), [&] { for (auto& r : got) if (r.gen == gen) return true; return false; });
                    for (auto& r : got) if (r.gen == gen) return r;
                    return app::AsyncCounter::Result {};
                };
                std::vector<double> firstCold, countDone; int exact = 0, wrong = 0;
                const auto edit = m.discoverPage (allRows, 1, 1);
                for (int i = 0; i < 8; ++i)
                {
                    (void) m.tagItems (edit, "bench-edit-" + std::to_string (i), true);   // a user-data change: the next view is cold
                    app::AppModel::DiscoverFilter f; f.rule = rules[i % 4];
                    const auto t0 = Clock::now();
                    const auto page = m.discoverPage (f, 0, 200);
                    firstCold.push_back (msSince (t0));
                    const auto gen = counter.request (f);
                    const auto r = waitResult (gen, 60000);
                    countDone.push_back (msSince (t0));
                    if (r.gen == gen && r.count.state == app::AppModel::ExactCount::Exact) { ++exact; if (r.count.n != m.discoverCount (f)) ++wrong; }
                }
                put ("LP2_async_first_page_cold_ms", pct (firstCold));
                put ("LP2_async_count_completion_cold_ms", pct (countDone));
                put ("LP2_async_count_exact", std::to_string (exact)); put ("LP2_async_count_wrong", std::to_string (wrong));
                // rapid filter changes: 30 views 10 ms apart; every page measured; only the newest count is delivered
                { std::lock_guard<std::mutex> g (mu); got.clear(); }
                const auto st0 = counter.stats();
                std::vector<double> pagesRapid; std::uint64_t lastGen = 0;
                for (int i = 0; i < 30; ++i)
                {
                    app::AppModel::DiscoverFilter f; f.rule = rules[i % 4]; f.text = (i % 3 == 0) ? "g" : "";
                    const auto t0 = Clock::now(); (void) m.discoverPage (f, 0, 200); pagesRapid.push_back (msSince (t0));
                    lastGen = counter.request (f);
                    std::this_thread::sleep_for (std::chrono::milliseconds (10));
                }
                (void) waitResult (lastGen, 60000);
                std::this_thread::sleep_for (std::chrono::milliseconds (200));
                const auto st1 = counter.stats();
                put ("LP2_async_rapid_page_ms", pct (pagesRapid));
                {   // a result is delivered only while it is the newest request (older ones are dropped); the last one arrives
                    std::lock_guard<std::mutex> g (mu);
                    bool newest = false, increasing = true; std::uint64_t prev = 0;
                    for (auto& r : got) { newest |= r.gen == lastGen; increasing &= r.gen > prev; prev = r.gen; }
                    put ("LP2_async_rapid_delivered", std::to_string (got.size()));
                    put ("LP2_async_rapid_newest_delivered", newest ? "true" : "false");
                    put ("LP2_async_rapid_in_order", increasing ? "true" : "false");
                }
                put ("LP2_async_rapid_started", std::to_string (st1.started - st0.started));
                // owner edits and indexing while counting: pages stay responsive; a count is delivered exact or labelled stale
                { std::lock_guard<std::mutex> g (mu); got.clear(); }
                std::atomic<bool> busyDone { false };
                std::thread editor ([&] { for (int i = 0; i < 40; ++i) { (void) m.tagItems (edit, "bench-busy-" + std::to_string (i), true); std::this_thread::sleep_for (std::chrono::milliseconds (15)); } busyDone = true; });
                std::atomic<bool> indexing { true };
                std::thread indexer ([&] { (void) m.scanSource (src2); m.applyIndexEvents(); indexing = false; });
                std::vector<double> pagesBusy; int pagesWhileIndexing = 0;
                for (int i = 0; ! busyDone.load() && i < 2000; ++i)
                {   // the view changes every ~20 ms while the owner edits and a source is indexed; pages are measured
                    app::AppModel::DiscoverFilter f; f.rule = rules[i % 4];
                    const bool idxNow = indexing.load();
                    const auto t0 = Clock::now(); (void) m.discoverPage (f, 0, 200); pagesBusy.push_back (msSince (t0));
                    pagesWhileIndexing += idxNow && indexing.load();      // G2N-10: the sample really overlapped indexing
                    (void) counter.request (f);
                    std::this_thread::sleep_for (std::chrono::milliseconds (20));
                }
                editor.join(); indexer.join();
                int delivered = 0, stale = 0, exactBusy = 0;
                { std::lock_guard<std::mutex> g (mu); for (auto& r : got) { ++delivered; stale += r.count.state == app::AppModel::ExactCount::Stale; exactBusy += r.count.state == app::AppModel::ExactCount::Exact; } }
                put ("LP2_async_busy_page_ms", pct (pagesBusy));
                put ("LP2_async_busy_pages_while_indexing", std::to_string (pagesWhileIndexing));
                put ("LP2_async_busy_delivered", std::to_string (delivered)); put ("LP2_async_busy_exact", std::to_string (exactBusy)); put ("LP2_async_busy_stale", std::to_string (stale));
                // once the data is still, the count of the view is exact and equals the synchronous count
                app::AppModel::DiscoverFilter fin; fin.rule = rules[0];
                const auto gen = counter.request (fin);
                const auto r = waitResult (gen, 60000);
                put ("LP8_ui_peak_rss_after_async_mb", num ((double) peakRssBytes() / 1048576.0));   // G2N-10: incl. the count connection
                put ("LP2_async_after_busy_exact_correct", (r.gen == gen && r.count.state == app::AppModel::ExactCount::Exact && r.count.n == m.discoverCount (fin)) ? "true" : "false");
            }
            auto& idb = m.index().db();
            const auto pc0 = idb.scalarInt ("PRAGMA page_count").value_or (0), fl0 = idb.scalarInt ("PRAGMA freelist_count").value_or (0);
            t = Clock::now();
            const auto d = m.describe (1000000);
            put ("describe_analysed", std::to_string (d.described)); put ("describe_s", num (msSince (t) / 1000));
            put ("describe_per_s", num ((double) d.described / std::max (0.001, msSince (t) / 1000)));
            // B3-11: L-P7 is the STORED cost - pages the descriptors took (net of free pages reused), per descriptor
            const auto nDesc = idb.scalarInt ("SELECT count(*) FROM audio_descriptors").value_or (0);
            const auto pages = (idb.scalarInt ("PRAGMA page_count").value_or (0) - pc0) - (fl0 - idb.scalarInt ("PRAGMA freelist_count").value_or (0));
            put ("describe_errors", d.error.empty() ? std::string ("\"none\"") : "\"error\""); put ("describe_failed", std::to_string (d.failed)); put ("describe_remaining", std::to_string (d.remaining)); put ("descriptors_stored", std::to_string (nDesc));
            put ("LP7_vector_bytes_per_audio", num ((double) pages * (double) idb.scalarInt ("PRAGMA page_size").value_or (4096) / (double) std::max<std::int64_t> (1, nDesc)));
            // B3-16: the cold query (the in-memory index rebuild that follows every scan) is reported and gated too, and every
            // query must succeed with k hits
            std::vector<double> sq; const auto pageS = m.discoverPage (allRows, 0, 300); int simErrors = 0, simShort = 0; double cold = -1;
            for (int i = 0; i < 150 && ! pageS.empty(); ++i)
            {
                app::AppModel::SimilarQuery q; q.k = 50; q.sameFamily = i % 3 == 1;
                const auto t0 = Clock::now(); std::string se; const auto hits = m.similarTo (pageS[(size_t) i % pageS.size()], q, &se);
                if (i == 0) cold = msSince (t0); else sq.push_back (msSince (t0));
                if (! se.empty()) ++simErrors; else if (! q.sameFamily && (int) hits.size() != q.k) ++simShort;
            }
            put ("LP3_similar_ms", pct (sq)); put ("LP3_similar_cold_ms", num (cold));
            put ("similar_errors", std::to_string (simErrors)); put ("similar_short_results", std::to_string (simShort));
            m.index().db().run ("UPDATE container_facts SET facts_version = 1 WHERE rowid % 10 = 0", {});
            t = Clock::now(); const auto u = m.upgradeFacts (1000000);
            put ("facts_upgrade_rows", std::to_string (u.upgraded)); put ("facts_upgrade_per_s", num ((double) u.upgraded / std::max (0.001, msSince (t) / 1000)));
        }
        // L-P12 shutdown: the session is destroyed at the end of this scope
        t = Clock::now();
    }
    put ("LP12_shutdown_ms", num (msSince (t)));

    // L-P5 with realistic file sizes: 300 files of ~0.75-2.25 MB (one-shots and loops), indexed by real workers
    {
        const fsys::path big = base / "Big"; fsys::create_directories (big);
        sldc::Spec bs; bs.files = 300; bs.seed = 31; bs.minFrames = 200000; bs.maxFrames = 600000; bs.byteCopies = bs.renamedCopies = bs.crossContainer = bs.nearNeighbours = 0;
        sldc::Manifest bm; if (! sldc::synthetic (s8 (big), bs, bm, e)) return 1;
        app::AppModel m; std::string err; m.open (s8 (base / "Data"), exe, err);
        m.addSource (s8 (big)); std::string bid; for (auto& r : m.roots()) if (r.path.find ("Big") != std::string::npos) bid = r.id;
        t = Clock::now(); const auto rep = m.scanSource (bid); const double secs = msSince (t) / 1000;
        put ("LP5_large_files", std::to_string (rep.identified)); put ("LP5_large_mb", num ((double) bm.totalBytes / 1048576.0));
        put ("LP5_large_files_per_s", num ((double) rep.identified / secs)); put ("LP5_large_mb_per_s", num ((double) bm.totalBytes / 1048576.0 / secs));
    }
    // L-P1 start: reopen (warm: just used) and the first Discover page
    {
        app::AppModel m; std::string err;
        t = Clock::now();
        m.open (s8 (base / "Data"), exe, err);
        app::AppModel::DiscoverFilter all; m.discoverCount (all); m.discoverPage (all, 0, 200);
        put ("LP1_start_warm_ms", num (msSince (t)));
        put ("ui_rss_after_start_mb", num ((double) rssBytes() / 1048576.0));
    }
    // N20 R1-10: worker peak memory at the END (after the large-file phase), on both platforms
    put ("worker_peak_mb", num ((double) worker::peakWorkerBytes() / 1048576.0));
#ifndef _WIN32
    { rusage u {}; getrusage (RUSAGE_CHILDREN, &u); put ("worker_peak_rss_mb", num ((double) u.ru_maxrss / 1024.0)); }
#endif
    put ("scale_note", "\"G1b synthetic budgets per N01 G1b row (100k); L-P1/L-P2/L-P8 targets are stated at 1M and are G2a/P-1a\"");
    std::printf ("{");
    bool first = true;
    for (auto& [k, v] : out) { std::printf ("%s\"%s\":%s", first ? "" : ",", k.c_str(), v.c_str()); first = false; }
    std::printf ("}\n");
    return 0;
}
