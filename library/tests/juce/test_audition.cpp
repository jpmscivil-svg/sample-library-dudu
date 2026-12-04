// L0b WP5: Discover + audition through the whole stack (AppModel -> scan -> index -> Discover query -> audition worker
// -> cache -> player). Real workers; synthetic files only.
#include "T.h"
#include "AppModel.h"
#include "JuceUtil.h"
#include "kit/Export.h"
#include "kit/Preview.h"
#include "Corpus.h"
#include "util/Platform.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <thread>

// ---- L-P11: allocation counter for the audio callback body (armed per thread) -------------------------------------
namespace { thread_local bool tArmed = false; std::atomic<long> gAllocs { 0 }; }
void* operator new (std::size_t n) { if (tArmed) gAllocs.fetch_add (1); if (void* p = std::malloc (n ? n : 1)) return p; throw std::bad_alloc(); }
void* operator new[] (std::size_t n) { if (tArmed) gAllocs.fetch_add (1); if (void* p = std::malloc (n ? n : 1)) return p; throw std::bad_alloc(); }
void operator delete (void* p) noexcept { if (tArmed && p) gAllocs.fetch_add (1); std::free (p); }
void operator delete[] (void* p) noexcept { if (tArmed && p) gAllocs.fetch_add (1); std::free (p); }
void operator delete (void* p, std::size_t) noexcept { if (tArmed && p) gAllocs.fetch_add (1); std::free (p); }
void operator delete[] (void* p, std::size_t) noexcept { if (tArmed && p) gAllocs.fetch_add (1); std::free (p); }

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
void le (std::string& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }
// 24-bit stereo WAV with exactly known samples
std::vector<std::int32_t> writeWav24 (const fsys::path& p, int frames, int rate, unsigned seed)
{
    std::vector<std::int32_t> s ((size_t) frames * 2);
    std::uint32_t x = seed;
    for (auto& v : s) { x = x * 1664525u + 1013904223u; v = (std::int32_t) (x >> 8) - (1 << 23); v /= 2; }
    std::string d; for (auto v : s) le (d, (std::uint32_t) v, 3);
    std::string h = "RIFF"; le (h, 36 + d.size(), 4); h += "WAVEfmt "; le (h, 16, 4); le (h, 1, 2); le (h, 2, 2); le (h, (std::uint64_t) rate, 4);
    le (h, (std::uint64_t) rate * 6, 4); le (h, 6, 2); le (h, 24, 2); h += "data"; le (h, d.size(), 4);
    fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << h << d;
    return s;
}
void writeFloatWav (const fsys::path& p, const std::vector<float>& mono, int rate = 48000)
{
    std::string d; for (float f : mono) { std::uint32_t u; std::memcpy (&u, &f, 4); le (d, u, 4); }
    std::string h = "RIFF"; le (h, 36 + d.size(), 4); h += "WAVEfmt "; le (h, 16, 4); le (h, 3, 2); le (h, 1, 2); le (h, (std::uint64_t) rate, 4);
    le (h, (std::uint64_t) rate * 4, 4); le (h, 4, 2); le (h, 32, 2); h += "data"; le (h, d.size(), 4);
    fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << h << d;
}
struct Session
{
    fsys::path base; app::AppModel m; std::string rootId;
    explicit Session (const char* tag) : base (sldt::tempDir (tag)) { fsys::create_directories (base / "Src"); }
    bool openAndScan()
    {
        std::string err;
        if (! m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err)) { sldt::note ("open", err); return false; }
        if (auto s = m.addSource (s8 (base / "Src")); ! s.ok) { sldt::note ("add", s.error); return false; }
        for (auto& r : m.roots()) if (r.kind == "source") rootId = r.id;
        const auto r = m.scanSource (rootId);
        sldt::note ("scan", "completed=" + std::to_string (r.completed) + " identified=" + std::to_string (r.identified) + " error=" + r.error);
        m.applyIndexEvents();
        return r.completed;
    }
    std::int64_t idOf (const std::string& rel)
    {
        app::AppModel::DiscoverFilter f; f.text = rel;
        for (auto& r : m.discoverPage (f, 0, 50)) if (r.rel == rel) return r.id;
        return -1;
    }
};
} // namespace

TEST (Audition, ChunksStreamTheExactSamples)
{
    Session s ("aud-exact");
    const int frames = 100000;
    const auto want = writeWav24 (s.base / "Src" / "Keys" / "long.wav", frames, 48000, 7);
    CHECK (s.openAndScan());
    audition::Item it; std::string err;
    CHECK (s.m.auditionItem (s.idOf ("Keys/long.wav"), it, err));
    std::int64_t start = 0; int mismatched = 0; double firstMs = 0;
    bool first = true;
    while (start < frames)
    {
        const auto f = s.m.auditioner().fetch (it, start, first ? audition::kFirstChunkFrames : audition::kChunkFrames);
        CHECK (f.status == audition::Fetch::Ok);
        if (f.status != audition::Fetch::Ok) { sldt::note ("fetch", f.detail); break; }
        if (first) firstMs = f.ms;
        const auto& c = *f.chunk;
        CHECK_EQ (c.channels, 2); CHECK_EQ (c.totalFrames, (std::int64_t) frames); CHECK_EQ (c.start, start);
        for (int i = 0; i < c.frames * 2; ++i)
            if (c.pcm[(size_t) i] != (float) want[(size_t) (start * 2 + i)] / 8388608.0f) ++mismatched;
        start += c.frames; first = false;
    }
    CHECK_EQ (start, (std::int64_t) frames);
    CHECK_EQ (mismatched, 0);
    sldt::note ("first_chunk_cold_ms", std::to_string (firstMs));
    // the second time comes from the cache
    const auto again = s.m.auditioner().fetch (it, 0, audition::kFirstChunkFrames);
    CHECK (again.fromCache); CHECK (again.ms < 30.0);
    sldt::note ("first_chunk_cached_ms", std::to_string (again.ms));
    CHECK (s.m.auditionCache().bytes() <= s.m.auditionCache().budget());
    CHECK_EQ (s.m.auditionCache().budget(), (std::size_t) (256u << 20));
}

TEST (Audition, AFileThatIsNoLongerTheIndexedOneIsRefused)
{
    Session s ("aud-changed");
    writeWav24 (s.base / "Src" / "a.wav", 10000, 48000, 1);
    CHECK (s.openAndScan());
    audition::Item it; std::string err;
    CHECK (s.m.auditionItem (s.idOf ("a.wav"), it, err));
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
    writeWav24 (s.base / "Src" / "a.wav", 12000, 48000, 2);                     // replaced after indexing
    const auto f = s.m.auditioner().fetch (it, 0, 4096);
    sldt::note ("changed", f.detail);
    CHECK (f.status == audition::Fetch::Changed);
    CHECK (! f.chunk);
    CHECK_EQ (s.m.auditionCache().bytes(), (std::size_t) 0);
}

TEST (Audition, NonFiniteAndHotSamplesNeverReachTheSpeaker)
{
    Session s ("aud-hot");
    std::vector<float> v (4800, 0.25f);
    v[10] = std::numeric_limits<float>::quiet_NaN(); v[11] = std::numeric_limits<float>::infinity(); v[12] = -std::numeric_limits<float>::infinity();
    v[13] = 1e30f; v[14] = 2.0f; v[15] = -3.0f;
    writeFloatWav (s.base / "Src" / "hot.wav", v);
    CHECK (s.openAndScan());
    {   // how the index judged it (non-finite audio has no PcmId, so Discover does not list it)
        app::AppModel::DiscoverFilter f; f.text = "hot";
        sldt::note ("listed_in_discover", std::to_string (s.m.discoverCount (f)));
    }
    // the worker path itself: an item bound to the file as it is on disk
    audition::Item it;
    const auto root = s.m.registry().find (s.rootId);
    CHECK (root != nullptr);
    if (! root) return;
    it.rootId = s.rootId; it.rootPath = root->path; it.rootIdentity = root->identity; it.rel = "hot.wav"; it.contentHash = "test-hot";
    const auto st = plat::statNoFollow (s8 (s.base / "Src" / "hot.wav"));
    it.fileId = { st.volume, st.idHigh, st.idLow }; it.size = st.size; it.mtimeNs = st.mtimeNs;
    const auto f = s.m.auditioner().fetch (it, 0, 4800);
    sldt::note ("fetch", f.detail);
    CHECK (f.status == audition::Fetch::Ok);
    if (f.chunk)
    {
        int bad = 0; for (float x : f.chunk->pcm) bad += ! std::isfinite (x) || x > 1.0f || x < -1.0f;
        CHECK_EQ (bad, 0);
        CHECK_EQ (f.chunk->sanitized, 6);
        CHECK_EQ (f.chunk->pcm[0], 0.25f);
    }
}

TEST (Audition, CacheIsBoundedLeastRecentlyUsedFirstOut)
{
    audition::Cache c (3 * (sizeof (audition::Chunk) + 4000 * sizeof (float) + 2 + 256) + 10);   // chunk + key (twice) + per-entry overhead
    auto mk = [] { auto x = std::make_shared<audition::Chunk>(); x->pcm.assign (4000, 0.1f); return x; };
    c.put ("a", 0, mk()); c.put ("b", 0, mk()); c.put ("c", 0, mk());
    CHECK (c.get ("a", 0) != nullptr);                                           // a is now the most recent
    c.put ("d", 0, mk());                                                         // evicts b (least recent)
    CHECK (c.get ("b", 0) == nullptr); CHECK (c.get ("a", 0) != nullptr); CHECK (c.get ("d", 0) != nullptr);
    CHECK (c.bytes() <= c.budget()); CHECK_EQ (c.stats().evictions, (std::uint64_t) 1);
    auto huge = std::make_shared<audition::Chunk>(); huge->pcm.assign (100000, 0.0f);
    c.put ("huge", 0, huge); CHECK (c.get ("huge", 0) == nullptr); CHECK (c.bytes() <= c.budget());   // larger than the budget: not kept
}

TEST (Audition, LP11_RenderNeverAllocatesAndPlaysTheExactSamples)
{
    Session s ("aud-render");
    const auto a = writeWav24 (s.base / "Src" / "a.wav", 60000, 48000, 3);
    const auto b = writeWav24 (s.base / "Src" / "b.wav", 60000, 48000, 4);
    CHECK (s.openAndScan());
    audition::Item ia, ib; std::string err;
    CHECK (s.m.auditionItem (s.idOf ("a.wav"), ia, err)); CHECK (s.m.auditionItem (s.idOf ("b.wav"), ib, err));
    audition::Player p (s.m.auditioner());
    p.prepare (48000, 128);
    std::vector<float> L (128), R (128); float* out[2] { L.data(), R.data() };
    // N20 R1-10: L-P11 also counts deadline misses - a render() call longer than its block period (128 / 48 kHz)
    const double periodMs = 128.0 / 48000.0 * 1000.0; int misses = 0, calls = 0; double worstMs = 0;
    auto renderUntil = [&] (std::vector<float>& got, std::size_t n, long& allocs)
    {
        const auto t0 = std::chrono::steady_clock::now();
        while (got.size() < n && std::chrono::steady_clock::now() - t0 < std::chrono::seconds (10))
        {
            gAllocs.store (0); tArmed = true;
            const auto r0 = std::chrono::steady_clock::now();
            p.render (out, 2, 128);
            const double ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - r0).count();
            tArmed = false; allocs += gAllocs.load();
            ++calls; misses += ms > periodMs; worstMs = std::max (worstMs, ms);
            if (p.playing() || ! got.empty()) for (int i = 0; i < 128; ++i) { got.push_back (L[(size_t) i]); got.push_back (R[(size_t) i]); }
            std::this_thread::sleep_for (std::chrono::microseconds (300));
        }
    };
    long allocs = 0;
    p.play (ia);
    std::vector<float> got; renderUntil (got, 40000, allocs);
    CHECK_EQ (allocs, 0L);
    // output = source delayed by one frame (linear interpolation from silence); compare the first played stretch
    std::size_t firstNonZero = 0; while (firstNonZero < got.size() && got[firstNonZero] == 0.0f) ++firstNonZero;
    int mismatched = 0, compared = 0;
    for (std::size_t i = firstNonZero, k = 0; i + 1 < got.size() && k + 1 < a.size() && compared < 20000; i += 2, k += 2, ++compared)
        if (got[i] != (float) a[k] / 8388608.0f || got[i + 1] != (float) a[k + 1] / 8388608.0f) ++mismatched;
    sldt::note ("compared_frames", std::to_string (compared));
    CHECK (compared >= 15000);
    CHECK_EQ (mismatched, 0);
    // switching items: nothing of A is heard after B starts
    p.play (ib);
    std::vector<float> got2; renderUntil (got2, 20000, allocs);
    CHECK_EQ (allocs, 0L);
    std::size_t nz = 0; while (nz < got2.size() && got2[nz] == 0.0f) ++nz;
    CHECK (nz + 1 < got2.size());
    if (nz + 1 < got2.size()) { CHECK_EQ (got2[nz], (float) b[0] / 8388608.0f); CHECK_EQ (got2[nz + 1], (float) b[1] / 8388608.0f); }
    p.stop();
    std::vector<float> got3; long a3 = 0; gAllocs.store (0); tArmed = true; p.render (out, 2, 128); tArmed = false; a3 += gAllocs.load();
    CHECK_EQ (a3, 0L);
    int nonzero = 0; for (int i = 0; i < 128; ++i) nonzero += L[(size_t) i] != 0.0f || R[(size_t) i] != 0.0f;
    CHECK_EQ (nonzero, 0);
    sldt::note ("first_chunk_ms", std::to_string (p.status().firstChunkMs));
    sldt::note ("render_calls_misses_worst_ms", std::to_string (calls) + " / " + std::to_string (misses) + " / " + std::to_string (worstMs));
    CHECK (calls > 100); CHECK_EQ (misses, 0);
}

TEST (Audition, LP4_PrefetchedAndColdLatencyIncludingWorkerIpc)
{
    Session s ("aud-lp4");
    for (int i = 0; i < 12; ++i) writeWav24 (s.base / "Src" / ("n" + std::to_string (i) + ".wav"), 48000, 48000, (unsigned) (100 + i));
    CHECK (s.openAndScan());
    std::vector<audition::Item> items;
    for (int i = 0; i < 12; ++i) { audition::Item it; std::string err; CHECK (s.m.auditionItem (s.idOf ("n" + std::to_string (i) + ".wav"), it, err)); items.push_back (it); }
    // cold: worker alive, cache empty, first chunk of a file never decoded
    s.m.auditioner().fetch (items[0], 0, audition::kFirstChunkFrames);       // warms the worker process, not the cache for 1..5
    std::vector<double> cold;
    for (int i = 1; i < 6; ++i) cold.push_back (s.m.auditioner().fetch (items[(size_t) i], 0, audition::kFirstChunkFrames).ms);
    // prefetched: neighbours warmed in the background, then played
    s.m.auditioner().prefetch ({ items[6], items[7], items[8], items[9], items[10], items[11] });
    std::this_thread::sleep_for (std::chrono::milliseconds (1500));
    std::vector<double> pre;
    for (int i = 6; i < 12; ++i) { const auto f = s.m.auditioner().fetch (items[(size_t) i], 0, audition::kFirstChunkFrames); CHECK (f.fromCache); pre.push_back (f.ms); }
    std::sort (cold.begin(), cold.end()); std::sort (pre.begin(), pre.end());
    sldt::note ("cold_ms_median_max", std::to_string (cold[cold.size() / 2]) + " / " + std::to_string (cold.back()));
    sldt::note ("prefetched_ms_median_max", std::to_string (pre[pre.size() / 2]) + " / " + std::to_string (pre.back()));
    CHECK (pre.back() <= 30.0);                                                // L-P4 prefetched
    CHECK (cold[cold.size() / 2] <= 80.0);                                     // L-P4 cold (CI disk; the PC figure is P-1a)
}

TEST (Audition, PriorityOverScanWithinTheWorkerCap)
{
    const auto base = fsys::path (sldt::tempDir ("aud-prio"));
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data");
    // two idle scan workers made by leases: an audition lease retires one to make room (the cap stays 2)
    {
        std::string e1, e2; auto a = pool.lease ("scan", e1); auto b = pool.lease ("scan", e2); CHECK (a && b);
    }
    CHECK_EQ (pool.liveCount(), 2);
    std::string e3; auto au = pool.lease ("audition", e3, 2000);
    CHECK ((bool) au); CHECK (au && au.get()->role() == "audition"); CHECK (pool.liveCount() <= 2);
    au = {};
    // both slots busy with scan leases; an audition lease waits and gets the next free slot before a waiting scan lease
    std::string e4, e5; auto s1 = pool.lease ("scan", e4, 2000); auto s2 = pool.lease ("scan", e5, 2000);
    CHECK (s1 || s2);
    std::atomic<int> order { 0 }; int auditionAt = -1, scanAt = -1;
    std::thread ta ([&] { std::string e; auto l = pool.lease ("audition", e, 5000); auditionAt = order.fetch_add (1); std::this_thread::sleep_for (std::chrono::milliseconds (50)); });
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
    std::thread ts ([&] { std::string e; auto l = pool.lease ("scan", e, 5000); scanAt = order.fetch_add (1); });
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
    if (s1) s1 = {}; else s2 = {};                                                // one slot frees
    ta.join();
    if (s2) s2 = {};
    ts.join();
    sldt::note ("order", "audition=" + std::to_string (auditionAt) + " scan=" + std::to_string (scanAt));
    CHECK_EQ (auditionAt, 0); CHECK_EQ (scanAt, 1);
    CHECK (pool.liveCount() <= 2);
}

TEST (Discover, FiltersAgreeWithTheManifestAndStayFast)
{
    Session s ("disc");
    sldc::Spec sp; sp.files = 1200; sp.seed = 5;
    sldc::Manifest man; std::string e;
    CHECK (sldc::synthetic (s8 (s.base / "Src"), sp, man, e));
    writeWav24 (s.base / "Src" / "silence" / "z.wav", 1000, 48000, 0);
    {   // digital silence: a 16-bit zero file
        std::string h = "RIFF"; le (h, 36 + 2000, 4); h += "WAVEfmt "; le (h, 16, 4); le (h, 1, 2); le (h, 1, 2); le (h, 48000, 4); le (h, 96000, 4); le (h, 2, 2); le (h, 16, 2);
        h += "data"; le (h, 2000, 4); std::ofstream (s.base / "Src" / "silence" / "zero.wav", std::ios::binary) << h << std::string (2000, '\0');
    }
    CHECK (s.openAndScan());
    app::AppModel::DiscoverFilter all;
    CHECK_EQ (s.m.discoverCount (all), (std::int64_t) 1202);
    app::AppModel::DiscoverFilter aif; aif.format = "aiff";
    std::int64_t wantAif = 0; for (auto& x : man.entries) wantAif += x.rel.size() > 4 && x.rel.substr (x.rel.size() - 4) == ".aif";
    CHECK_EQ (s.m.discoverCount (aif), wantAif);
    // same audio: the manifest's audio keys shared by more than one file
    std::map<std::string, int> keys; for (auto& x : man.entries) if (x.kind != "other") ++keys[x.audioKey];
    std::int64_t wantDup = 0; for (auto& x : man.entries) if (x.kind != "other" && keys[x.audioKey] > 1) ++wantDup;
    app::AppModel::DiscoverFilter dup; dup.duplicatesOnly = true;
    CHECK_EQ (s.m.discoverCount (dup), wantDup);
    app::AppModel::DiscoverFilter sil; sil.fact = "digital_silence";
    const auto silent = s.m.discoverPage (sil, 0, 10);
    CHECK_EQ (silent.size(), (size_t) 1); if (! silent.empty()) CHECK_EQ (silent[0].rel, std::string ("silence/zero.wav"));
    app::AppModel::DiscoverFilter words; words.text = "g0 pad";
    for (auto& r : s.m.discoverPage (words, 0, 1000)) CHECK (r.rel.find ("g0") != std::string::npos && r.rel.find ("pad") != std::string::npos);
    app::AppModel::DiscoverFilter inject; inject.text = "%' OR 1=1 --"; CHECK_EQ (s.m.discoverCount (inject), (std::int64_t) 0);
    app::AppModel::DiscoverFilter unknownFact; unknownFact.fact = "1=1) OR (1"; CHECK_EQ (s.m.discoverCount (unknownFact), (std::int64_t) 0);
    // paging covers every row exactly once
    std::set<std::int64_t> seen; for (std::int64_t off = 0; off < 1202; off += 100) for (auto& r : s.m.discoverPage (all, off, 100)) seen.insert (r.id);
    CHECK_EQ (seen.size(), (size_t) 1202);
    // L-P2 shape at this size (the 100 k figure is WP7): 100 mixed queries
    const char* texts[] = { "g", "pad", "tone 1", "hit", "g1/g2", "voice", "x", "drone 5", "-near", "renamed" };
    std::vector<double> ms;
    for (int i = 0; i < 100; ++i)
    {
        app::AppModel::DiscoverFilter f; f.text = texts[i % 10]; f.duplicatesOnly = i % 7 == 0; f.format = i % 5 == 0 ? "wav" : "";
        const auto t0 = std::chrono::steady_clock::now();
        s.m.discoverCount (f); s.m.discoverPage (f, (i * 37) % 600, 100);
        ms.push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count());
    }
    std::sort (ms.begin(), ms.end());
    sldt::note ("filter_ms_p50_p95_p99", std::to_string (ms[50]) + " / " + std::to_string (ms[95]) + " / " + std::to_string (ms[99]));
    CHECK (ms[95] <= 100.0);
}

// L0c C5 (design D2 4.4, L-P11 for the kit preview): MIDI flood through the FIFO, a device restart (prepare refused while
// running), a kit snapshot swap during playback - 0 allocations and 0 deadline misses in the render body.
TEST (Audition, KitPreviewRenderIsRealTimeSafeUnderFloodRestartAndSwap)
{
    const fsys::path base (sldt::tempDir ("aud-kitrt"));
    fsys::create_directories (base / "App"); fsys::create_directories (base / "Src"); fsys::create_directories (base / "Data");
    const fsys::path exe (SLD_PRODUCT_EXE); fsys::copy_file (exe, base / "App" / exe.filename());
    fs::RootRegistry reg; CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok); CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg); worker::WorkerPool pool (s8 (base / "App" / exe.filename()), &w, "data");
    auto makeKit = [&] (int seed0)
    {
        sd::Kit k; for (auto& p : k.pads) p.used = false;
        for (int p = 0; p < 8; ++p)
        {
            const auto rel = "s" + std::to_string (seed0 + p) + ".wav";
            const auto path = base / "Src" / rel;
            if (! fsys::exists (path)) sldj::writeAudio (juce::File (juce::String (path.u8string().c_str())), { sldj::noise (20000, (unsigned) (seed0 + p)) }, 48000, 24);
            const auto d = sd::decodeSample (juce::File (juce::String (path.u8string().c_str())), false);
            sd::Layer l; l.sample.absPath = juce::String (kit::absPathIn (reg, "src", rel)); l.sample.fileHash = d.fileHash; l.sample.pcmDigest = d.fp.digest;
            auto& P = k.pads[(size_t) p]; P.used = true; P.notes = { { 36 + p, 0 } }; P.layers = { l }; P.output = p % 4; P.polyLimit = 8;
        }
        return k;
    };
    const auto k1 = makeKit (100), k2 = makeKit (104);                     // k2 shares 4 samples with k1
    audition::Cache cache; kit::KitPreview kp (cache);
    std::string err;
    CHECK (kp.prepare (48000, 128, err));
    CHECK (kp.publish (k1, kit::loadPreview (pool, reg, k1, {}, kp.budget()), err));
    auto L2 = kit::loadPreview (pool, reg, k2, kp.current(), kp.budget());
    CHECK (L2.reused == 4);

    std::vector<float> l (128), r (128); float* out[2] = { l.data(), r.data() };
    const double periodMs = 128.0 / 48000.0 * 1000.0;
    long allocs = 0; int misses = 0; double worst = 0; std::int64_t clamped = 0;
    auto block = [&]
    {
        std::fill (l.begin(), l.end(), 0.0f); std::fill (r.begin(), r.end(), 0.0f);
        const auto t0 = std::chrono::steady_clock::now();
        gAllocs.store (0); tArmed = true;
        kp.renderAdd (out, 2, 128);
        clamped += kit::clampDeviceOutput (out, 2, 128);
        tArmed = false; allocs += gAllocs.load();
        const double ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        misses += ms > periodMs; worst = std::max (worst, ms);
    };
    kp.setDeviceRunning (true);
    std::atomic<bool> stopFlood { false };
    // the UI thread floods in bursts far above the FIFO and per-block capacity (2000 notes per millisecond); it does not
    // spin a core continuously (on a 2-core CI runner that would measure scheduler starvation, not the render body)
    std::thread ui ([&] { int n = 0; while (! stopFlood.load()) { for (int b = 0; b < 2000; ++b, ++n) kp.noteOn (36 + (n % 8), 1 + (n % 127)); std::this_thread::sleep_for (std::chrono::milliseconds (1)); } });
    for (int i = 0; i < 1500; ++i)
    {
        block();
        if (i == 500) CHECK (kp.publish (k2, std::move (L2), err));      // snapshot swap during playback (message thread)
        if (i % 20 == 0) kp.tick();                                      // the 250 ms garbage collection
    }
    stopFlood.store (true); ui.join();
    // device restart: prepare is refused while the device runs, then accepted once it is stopped
    std::string why; CHECK (! kp.prepare (48000, 128, why)); sldt::note ("prepare_while_running", why);
    kp.setDeviceRunning (false);
    CHECK (kp.prepare (44100, 128, err));
    kp.setDeviceRunning (true);
    for (int i = 0; i < 500; ++i) { if (i % 3 == 0) kp.noteOn (36 + i % 8, 100); block(); }
    const auto st = kp.stats();
    sldt::note ("kit_rt", "blocks " + std::to_string (st.blocks) + " allocs " + std::to_string (allocs) + " misses " + std::to_string (misses)
                + " worst_ms " + std::to_string (worst) + " dropped " + std::to_string (st.notesDropped) + " deferred " + std::to_string (st.midiDeferred)
                + " clamped " + std::to_string (clamped));
    CHECK_EQ (allocs, 0L); CHECK_EQ (misses, 0);
    CHECK (st.blocks == 2000);
    CHECK (st.notesDropped > 0 || st.midiDeferred > 0);                  // the flood really exceeded one block's capacity
}
