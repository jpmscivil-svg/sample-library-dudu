// SLD-G2a (N25 "Async count"): the Discover view's exact count runs in the background, bound to its filter and to the
// data revision; a newer request supersedes (interrupts) the running one; cancelled / outdated results are never
// delivered; a count the data changed under is never presented as exact; the page never waits for the count; close()
// keeps its deadline with a count in flight. Synthetic files only.
#include "T.h"
#include "JuceUtil.h"
#include "AppModel.h"
#include "AsyncCount.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
using Clock = std::chrono::steady_clock;
double msSince (Clock::time_point a) { return std::chrono::duration<double, std::milli> (Clock::now() - a).count(); }

// one real sample + `rows` synthetic playable index rows (half of them in "keys/", half in "drums/")
struct Lib
{
    fsys::path base; app::AppModel m; std::string root, err;
    Lib (const char* name, int rows) : base (sldt::tempDir (name))
    {
        sldj::writeAudio (jf (base / "Src" / "a.wav"), { sldj::noise (4000, 3) }, 48000, 16);
        CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
        CHECK (m.addSource (s8 (base / "Src")).ok);
        for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
        CHECK (m.scanSource (root).completed);
        m.applyIndexEvents();
        CHECK (m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < ?)"
                                   " INSERT INTO files (root_id, rel_path, generation, state, content_hash, pcm_id, size, format) SELECT ?, (CASE WHEN x % 2 THEN 'keys/' ELSE 'drums/' END) || 'take ' || x || '.wav', 1, 'present', 'h' || x, 'p' || x, 1000 + x, 'wav' FROM c",
                                   { (std::int64_t) rows, root }).ok);
        CHECK (m.index().db().exec ("PRAGMA wal_checkpoint(TRUNCATE)").ok);
    }
    ~Lib() { app::AppModel::testDuringCount = nullptr; m.close (10000); std::error_code ec; fsys::remove_all (base, ec); }
};
app::AppModel::DiscoverFilter text (const std::string& t) { app::AppModel::DiscoverFilter f; f.text = t; return f; }

struct Sink
{
    std::mutex mu; std::condition_variable cv; std::vector<app::AsyncCounter::Result> got;
    void operator() (const app::AsyncCounter::Result& r) { { std::lock_guard<std::mutex> g (mu); got.push_back (r); } cv.notify_all(); }
    bool waitFor (size_t n, int ms) { std::unique_lock<std::mutex> g (mu); return cv.wait_for (g, std::chrono::milliseconds (ms), [&] { return got.size() >= n; }); }
};
} // namespace

// the background count equals the synchronous count, and the repeat of an unchanged view is served from its cache
TEST (G2aCount, ExactCountMatchesAndIsCached)
{
    Lib L ("g2a-count-exact", 20000);
    for (auto t : { "", "keys", "drums take 1", "nothing-matches" })
    {
        const auto want = L.m.discoverCount (text (t));
        const auto a = L.m.countExact (text (t)), b = L.m.countExact (text (t));
        CHECK (a.state == app::AppModel::ExactCount::Exact); CHECK_EQ (a.n, want); CHECK (! a.cached);
        CHECK (b.state == app::AppModel::ExactCount::Exact); CHECK_EQ (b.n, want); CHECK (b.cached);
    }
    CHECK_EQ (L.m.countExact (text ("")).n, 20001);
}

// rapid filter changes: only the newest request is delivered (exact, for ITS filter); older ones are interrupted or
// dropped while waiting - bounded: one running, at most one waiting
TEST (G2aCount, RapidChangesDeliverOnlyTheNewest)
{
    Lib L ("g2a-count-rapid", 300000);
    Sink sink;
    app::AsyncCounter c (L.m, [&] (const app::AsyncCounter::Result& r) { sink (r); });
    std::uint64_t last = 0;
    const char* words[] = { "take 1", "take 2", "keys take 3", "drums", "take 4", "keys", "take 5", "drums take 6", "take 7", "keys take 8" };
    for (int i = 0; i < 20; ++i) { last = c.request (text (words[i % 10])); std::this_thread::sleep_for (std::chrono::milliseconds (5)); }
    for (int i = 0; i < 6000; ++i) { { std::lock_guard<std::mutex> g (sink.mu); bool have = false; for (auto& r : sink.got) have |= r.gen == last; if (have) break; } std::this_thread::sleep_for (std::chrono::milliseconds (5)); }
    std::this_thread::sleep_for (std::chrono::milliseconds (200));            // nothing older arrives later
    std::lock_guard<std::mutex> g (sink.mu);
    // G2N-08: on a fast machine some counts finish before the next request - each delivered one was the newest at its
    // delivery: generations strictly increase, and the LAST delivered is the newest request, exact for ITS filter
    CHECK (! sink.got.empty());
    std::uint64_t prev = 0; for (auto& r : sink.got) { CHECK (r.gen > prev); prev = r.gen; }
    if (! sink.got.empty())
    {
        CHECK_EQ (sink.got.back().gen, last);
        CHECK (sink.got.back().count.state == app::AppModel::ExactCount::Exact);
        CHECK_EQ (sink.got.back().count.n, L.m.discoverCount (text (words[19 % 10])));
    }
    const auto st = c.stats();
    sldt::note ("requests / started / delivered / dropped / interrupted", std::to_string (st.requested) + " / " + std::to_string (st.started) + " / " + std::to_string (st.delivered) + " / " + std::to_string (st.dropped) + " / " + std::to_string (st.interrupted));
    CHECK_EQ (st.requested, (std::uint64_t) 20);
    CHECK (st.delivered < 20);                                                 // superseded requests were dropped or interrupted
    CHECK_EQ (st.delivered, (std::uint64_t) sink.got.size());
}

// the page connection never waits for a count: page latency while a long count runs stays at its idle level, and a
// cancelled count stops promptly and delivers nothing
TEST (G2aCount, PagesDoNotWaitAndCancelStopsTheCount)
{
    Lib L ("g2a-count-page", 600000);
    Sink sink;
    app::AsyncCounter c (L.m, [&] (const app::AsyncCounter::Result& r) { sink (r); });
    const auto f = text ("take 9");
    auto pageMs = [&] { std::vector<double> v; for (int i = 0; i < 30; ++i) { const auto t0 = Clock::now(); (void) L.m.discoverPage (f, 0, 200); v.push_back (msSince (t0)); } std::sort (v.begin(), v.end()); return v[v.size() * 95 / 100]; };
    const auto idle = pageMs();
    const auto t0 = Clock::now();
    (void) L.m.countExact (f);                                                 // how long a full count takes here (then cached)
    const auto countMs = msSince (t0);
    // a different view so the count is not cached; pages of `f` are fetched while it runs
    const auto slow = text ("drums take");
    c.request (slow);
    std::this_thread::sleep_for (std::chrono::milliseconds (5));
    const bool busyBefore = c.busy();
    const auto during = pageMs();
    const bool busyAfter = c.busy();
    CHECK (busyBefore && busyAfter);                                            // G2N-07: the pages really overlapped a count
    sldt::note ("page_p95_idle_ms / during_count_ms / full_count_ms", std::to_string (idle) + " / " + std::to_string (during) + " / " + std::to_string (countMs));
    CHECK (during <= std::max (3 * idle, idle + 50));                           // the page does not wait for the count
    // a long count is interrupted by cancel: quiesce returns promptly, nothing is delivered
    CHECK (c.quiesce (5000));
    { std::lock_guard<std::mutex> g (sink.mu); sink.got.clear(); }
    const auto int0 = c.stats().interrupted;
    app::AppModel::DiscoverFilter other = text ("keys take"); const auto gen = c.request (other);
    std::this_thread::sleep_for (std::chrono::milliseconds (10));
    CHECK (c.busy());                                                          // the count is running when it is cancelled
    const auto tq = Clock::now();
    CHECK (c.quiesce (2000));
    const auto qms = msSince (tq);
    sldt::note ("cancel_to_idle_ms", std::to_string (qms));
    CHECK (qms <= 250);
    CHECK (c.stats().interrupted > int0);                                      // it was interrupted, not finished
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
    std::lock_guard<std::mutex> g (sink.mu);
    for (auto& r : sink.got) CHECK (r.gen != gen);                             // nothing for the cancelled request
}

// the data changes while counting (an owner edit, then an index commit): the number is never delivered as exact; the
// counter retries and, when the data stays still, delivers the exact count of the new state
TEST (G2aCount, ACountTheDataChangedUnderIsNeverExact)
{
    Lib L ("g2a-count-stale", 20000);
    const auto row = L.m.discoverPage (text ("a.wav"), 0, 1);
    CHECK (row.size() == 1);
    int edits = 0;
    app::AppModel::testDuringCount = [&] { if (edits < 100) { ++edits; (void) L.m.tagItems (row, "edit" + std::to_string (edits), true); } };
    const auto one = L.m.countExact (text (""));
    CHECK (one.state == app::AppModel::ExactCount::Stale);
    // always changing: delivered as Stale after kMaxAttempts
    Sink sink;
    {
        app::AsyncCounter c (L.m, [&] (const app::AsyncCounter::Result& r) { sink (r); });
        c.request (text ("keys"));
        CHECK (sink.waitFor (1, 30000));
    }
    { std::lock_guard<std::mutex> g (sink.mu); CHECK (sink.got.size() == 1 && sink.got[0].count.state == app::AppModel::ExactCount::Stale && sink.got[0].attempts == app::AsyncCounter::kMaxAttempts); }
    // an index commit during the count: once, then still - the retry is exact and counts the new row
    int commits = 0;
    app::AppModel::testDuringCount = [&] { if (commits++ == 0) CHECK (L.m.index().db().run ("INSERT INTO files (root_id, rel_path, generation, state, content_hash, format) VALUES (?, 'keys/new.wav', 1, 'present', 'hnew', 'wav')", { L.root }).ok); };
    Sink s2;
    {
        app::AsyncCounter c (L.m, [&] (const app::AsyncCounter::Result& r) { s2 (r); });
        c.request (text ("keys"));
        CHECK (s2.waitFor (1, 30000));
    }
    app::AppModel::testDuringCount = nullptr;
    std::lock_guard<std::mutex> g (s2.mu);
    CHECK (s2.got.size() == 1);
    if (! s2.got.empty())
    {
        CHECK (s2.got[0].count.state == app::AppModel::ExactCount::Exact);
        CHECK_EQ (s2.got[0].attempts, 2);
        CHECK_EQ (s2.got[0].count.n, 10000 + 1);                               // the new row is counted
    }
}

// close keeps its deadline with a long count in flight (the count is interrupted), and nothing is delivered after it
TEST (G2aCount, CloseWithACountInFlightKeepsItsDeadline)
{
    auto L = std::make_unique<Lib> ("g2a-count-close", 600000);
    Sink sink;
    {
        app::AsyncCounter c (L->m, [&] (const app::AsyncCounter::Result& r) { sink (r); });
        c.request (text ("drums take 7"));
        std::this_thread::sleep_for (std::chrono::milliseconds (10));
        CHECK (c.busy());                                                      // a count is in flight at the close
        const auto t0 = Clock::now();
        const bool ok = L->m.close (1000);
        const auto ms = msSince (t0);
        sldt::note ("close_ms_with_count_in_flight", std::to_string (ms));
        CHECK (ok); CHECK (ms <= 1000 + 250);
        CHECK (c.quiesce (1000));
        CHECK (c.stats().interrupted >= 1);                                    // the close interrupted it
    }
    std::lock_guard<std::mutex> g (sink.mu);
    CHECK (sink.got.empty());                                                  // nothing delivered for it
}
