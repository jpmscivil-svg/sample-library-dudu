// Review B4 (focused corrective review of the B3 resolution, on 5209913): counterexamples that FAIL on the reviewed
// code. JUCE part (kit preview, AppModel with workers, similarity, export). Each test names the finding (B4-NN) and the
// B3 item whose mechanism it attacks. Synthetic files only. One measurement case (ReviewB4Measure) passes by design.
#include "T.h"
#include "JuceUtil.h"
#include "AppModel.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "kit/Preview.h"
#include "organise/Roles.h"
#include "similarity/Descriptor.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <thread>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
constexpr double kPiT = 3.14159265358979323846;
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
using Clock = std::chrono::steady_clock;
long long msBetween (Clock::time_point a, Clock::time_point b) { return (long long) std::chrono::duration_cast<std::chrono::milliseconds> (b - a).count(); }

std::vector<float> kick (double f0, double decay, double gain, double rate)
{
    std::vector<float> x ((size_t) (rate * 0.6)); double ph = 0;
    for (size_t i = 0; i < x.size(); ++i) { const double t = i / rate; ph += 2 * kPiT * f0 * (1 + 2.5 * std::exp (-t / 0.02)) / rate; x[i] = (float) (gain * std::sin (ph) * std::exp (-t / decay)); }
    return x;
}

kit::SamplePtr mkSample (std::int64_t frames, const std::string& digest, float value = 0.25f)
{
    auto s = std::make_shared<sd::SampleData>();
    s->channels = 1; s->frames = frames; s->rate = 48000; s->pcmDigest = digest; s->fileHash = "h-" + digest;
    s->chan[0].assign ((size_t) frames + 2 * sd::SampleData::kPad, value);
    return s;
}

// a session: Kick/ (drums), Hats/ (drums), Piano/ (keys); indexed and analysed
struct SimWorld
{
    fsys::path base; app::AppModel m; std::string root;
    explicit SimWorld (const std::string& tag, bool withCopy = false)
    {
        base = sldt::tempDir (tag);
        const double r = 48000;
        for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Kick" / ("k" + std::to_string (i) + ".wav")), { kick (45 + 4 * i, 0.2 + 0.02 * i, 0.6, r) }, r, 24);
        for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Hats" / ("h" + std::to_string (i) + ".wav")), { sldj::noise (8000, 70 + (unsigned) i, 0.5f, 0.02) }, r, 24);
        for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Piano" / ("p" + std::to_string (i) + ".wav")), { sldj::sine (96000, 110.0 * (1 + i * 0.1), r, 0.4f) }, r, 24);
        if (withCopy)   // the same audio (same PcmId) in a folder of another family
            fsys::copy_file (base / "Src" / "Kick" / "k0.wav", base / "Src" / "Piano" / "k0copy.wav");
        std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
        CHECK (m.addSource (s8 (base / "Src")).ok);
        for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
        CHECK (m.scanSource (root).completed);
        const auto d = m.describe (100); CHECK (d.described >= 18);
    }
    std::vector<app::AppModel::DiscoverRow> rows (const std::string& word)
    {
        app::AppModel::DiscoverFilter f; f.text = word;
        return m.discoverPage (f, 0, 20);
    }
};
} // namespace

// ------------------------------------------------------------------------------------------------ B4-01 (B3-01, G6)
// beginLoad() now saturates, but the shell's KitView timer calls KitPreview::tick() every ~300 ms (Main.cpp:417) while
// the load job is still decoding on its thread, and tick() ends with applyCacheBudget() (Preview.cpp:286), which gives
// the audition cache 256 MB - pinned - retired back - as if no load were running. From the first tick of a load on,
// the cache and the samples the load decodes (up to 224 MB) are bounded separately: up to ~480 MB together.
TEST (ReviewB4, B4_01_ATickDuringALoadGivesTheCacheItsShareBack)
{
    audition::Cache cache;
    kit::KitPreview kp (cache);
    kp.beginLoad();                                                           // Preview pressed (Main.cpp:333)
    const auto duringLoad = cache.budget();
    kp.tick();                                                                // KitView::timerCallback, ~300 ms into the load
    const auto afterTick = cache.budget();
    sldt::note ("cache_budget_after_beginLoad", std::to_string (duringLoad));
    sldt::note ("cache_budget_after_tick_during_load", std::to_string (afterTick));
    // what the load job holds meanwhile (decoded, not yet published) and what Discover auditions put into the cache
    const auto decoded = mkSample (40'000'000, "L");                         // 160 MB, within the load's 224 MB budget
    for (int i = 0; i < 230; ++i)
    {
        auto c = std::make_shared<audition::Chunk>(); c->pcm.assign ((size_t) 262144, 0.0f);   // 1 MiB each
        cache.put ("h" + std::to_string (i), 0, c);
    }
    const auto held = cache.bytes() + decoded->bytes() + kp.pinnedBytes() + kp.retiredBytes();
    sldt::note ("cache_plus_loading_plus_pinned_plus_retired", std::to_string (held));
    CHECK (duringLoad <= kit::kAuditionTotalBytes - kp.budget());            // holds: beginLoad shrinks the cache
    CHECK (afterTick <= kit::kAuditionTotalBytes - kp.budget());             // FAILS: 256 MB again
    CHECK (held <= kit::kAuditionTotalBytes);                                 // FAILS: ~390 MB
    kp.endLoad();
}

// ------------------------------------------------------------------------------------------------ B4-02 (B3-19, G8/G9)
// removeSource now takes the indexing slot (scanRunning_) and the resolution says "close() waits for it like for a
// scan". close() waits through joinScan(), which returns at once when scanThread_ is not joinable (AppModel.cpp:556) -
// i.e. whenever no startScan thread exists (no scan this session, or scanSource called directly). close() then shuts
// the stores and the pool while the removal is still deleting: the removal fails half-way (root marked removed, part
// of its index rows left).
TEST (ReviewB4, B4_02_CloseDoesNotWaitForASourceRemovalWithoutAScanThread)
{
    const fsys::path base (sldt::tempDir ("b4-02"));
    sldj::writeAudio (jf (base / "Src" / "a.wav"), { sldj::noise (2000, 3) }, 48000, 16);
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    std::string root; for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
    CHECK (m.scanSource (root).completed);                                    // synchronous: no scan thread
    // a large source (synthetic index rows only; the index is a cache) so that the removal takes a while
    CHECK (m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 400000)"
                               " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c", { root }).ok);
    std::atomic<bool> removed { false }; fs::Status st; Clock::time_point tRemoved;
    const auto t0 = Clock::now();
    std::thread job ([&] { st = m.removeSource (root); tRemoved = Clock::now(); removed.store (true); });   // the shell's job thread
    for (int i = 0; i < 400 && ! removed.load(); ++i)
    {   // the removal has started once the root shows as removed
        bool started = false; for (auto& x : m.roots()) if (x.id == root && x.state == "removed") started = true;
        if (started) break;
        std::this_thread::sleep_for (std::chrono::milliseconds (5));
    }
    const bool closed = m.close (30000);
    const auto tClosed = Clock::now();
    const bool removalDoneWhenCloseReturned = removed.load();
    job.join();
    sldt::note ("close_returned_ms", std::to_string (msBetween (t0, tClosed)));
    sldt::note ("removal_returned_ms", std::to_string (msBetween (t0, tRemoved)));
    sldt::note ("removal_status", st.ok ? std::string ("ok") : st.error + " " + st.detail);
    sldt::note ("removal_ended_before_close_returned", removalDoneWhenCloseReturned ? "yes (cut short by the closed index)" : "no");
    CHECK (closed);
    CHECK (st.ok);                                                            // FAILS: "index not open" - close() did not wait for the slot
}

// ------------------------------------------------------------------------------------------------ B4-04 (B3-03, G4/G5)
// The family partition takes, per audio, the label of its FIRST present file (min files.id); the query uses that
// partition id (Similarity.cpp:105/155), not the label of the row the owner selected (labelOf (row), shown in the
// Family column). A copy of a kick in Piano/ is "keys" in the UI, but "Same family" on it returns drums (or the
// reverse, depending on which file was indexed first).
TEST (ReviewB4, B4_04_SameFamilyOfADuplicateUsesAnotherFilesLabel)
{
    SimWorld S ("b4-04", true);
    auto both = S.rows ("k0");
    sldt::note ("rows_for_k0", std::to_string (both.size()));
    CHECK (both.size() == 2);
    if (both.size() != 2) return;
    CHECK (both[0].pcmId == both[1].pcmId);
    const auto& sel = both[0].id > both[1].id ? both[0] : both[1];          // the copy indexed second
    const auto famSel = S.m.labelOf (sel).family;
    app::AppModel::SimilarQuery q; q.k = 10; q.sameFamily = true;
    std::string e;
    const auto hits = S.m.similarTo (sel, q, &e);
    CHECK (e.empty());
    int other = 0; for (auto& h : hits) other += S.m.labelOf (h.row).family != famSel;
    sldt::note ("selected", sel.rel + " (" + famSel + ")");
    sldt::note ("hits_of_another_family", std::to_string (other) + " of " + std::to_string (hits.size()));
    CHECK (! hits.empty());
    CHECK (other == 0);                                                       // FAILS: every hit is of the other file's family
    CHECK (S.m.close());
}

// ------------------------------------------------------------------------------------------------ B4-05 (B3-09, G3/G4)
// decode / fromStoredHex now refuse |x| > 1e4, but computeDescriptor never produces more than ~400 (zero crossings in
// kHz at 768 kHz; every other element is a log / ratio below ~20). One row inside the bound still dominates that
// dimension's standard deviation (finalise: plain mean / std over all rows), so it switches the dimension off for
// EVERY query - the second half of B3-09. Here one damaged row (envelope elements at 9999) in an index of 18 makes
// the envelope aspect vanish from "Similar by Envelope" for every other sound.
TEST (ReviewB4, B4_05_OneInBoundsDescriptorRowSwitchesOffAnAspectForEveryQuery)
{
    SimWorld S ("b4-05");
    const auto k0 = S.rows ("k0"); CHECK (k0.size() == 1);
    const auto p5 = S.rows ("p5"); CHECK (p5.size() == 1);
    if (k0.size() != 1 || p5.size() != 1) return;
    app::AppModel::SimilarQuery q; q.k = 5; q.timbre = 0.15f; q.pitch = 0.15f;   // the shell's "Envelope" (Main.cpp:844)
    auto envShare = [&]
    {
        std::string e; const auto hits = S.m.similarTo (k0[0], q, &e); CHECK (e.empty());
        double s = 0; for (auto& h : hits) s += h.share[1]; return hits.empty() ? 0.0 : s / (double) hits.size();
    };
    const double before = envShare();
    // p5's stored descriptor, its envelope elements (16..21) set to 9999 (inside the accepted bound)
    std::vector<store::Row> r;
    CHECK (S.m.index().db().query ("SELECT hex (vec) FROM audio_descriptors WHERE pcm_id = ?", { p5[0].pcmId }, r).ok && r.size() == 1);
    similarity::Vec v; bool partial = false;
    CHECK (similarity::fromStoredHex (std::get<std::string> (r[0][0]), v, &partial));
    // ADAPTED (disclosed, B4 resolution): the bound is now 1e3 (B4-05), so the damaged value is 999 - still INSIDE the
    // accepted bound, which is what this test attacks (the robust statistics); the assertions are unchanged
    for (int d = 16; d <= 21; ++d) v[(size_t) d] = 999.0f;
    const auto hex = similarity::toStoredHex (v, partial);
    similarity::Vec back; CHECK (similarity::fromStoredHex (hex, back));     // accepted: within the bound
    CHECK (S.m.index().db().run ("UPDATE audio_descriptors SET vec = unhex (?) WHERE pcm_id = ?", { hex, p5[0].pcmId }).ok);
    CHECK (S.m.setLabel (p5, "keys", "Piano", "").ok == 1);                   // any edit that rebuilds the cached index
    const double after = envShare();
    sldt::note ("mean_envelope_share_before", std::to_string (before));
    sldt::note ("mean_envelope_share_after_one_damaged_row", std::to_string (after));
    CHECK (before > 0.2);
    CHECK (after >= 0.5 * before);                                            // FAILS: ~0 - the aspect is switched off
    CHECK (S.m.close());
}

// ------------------------------------------------------------------------------------------------ B4-06 (B3-06 / B3-05, G8)
// identify() now takes a cancel flag, but two of its three callers pass none: the export Validator (Export.cpp:201)
// and verifyStaged (Export.cpp:296). "Export collected" runs Exporter::collected on the MESSAGE thread
// (Main.cpp exportKit), so with both workers busy (indexing, a kit job, "Like a file...") the UI freezes for the lease
// wait - up to 30 s per sample - with no cancel. Here the only worker is held for 3 s.
TEST (ReviewB4, B4_06_ExportBlocksItsCallerWhileTheWorkersAreBusy)
{
    const fsys::path base (sldt::tempDir ("b4-06"));
    const auto app = base / "App", src = base / "Samples", data = base / "AppData", exp1 = base / "Exports";
    for (auto& d : { app, src, data, exp1 }) fsys::create_directories (d);
    const fsys::path exe (SLD_PRODUCT_EXE);
    fsys::copy_file (exe, app / exe.filename());
    fs::RootRegistry reg;
    CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
    CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
    CHECK (reg.add ("exp1", s8 (exp1), fs::RootKind::Export).ok);
    fs::SafeWriter w (reg);
    worker::WorkerPool pool (s8 (app / exe.filename()), &w, "data", worker::WorkerLimits {}, 1);
    store::UserData ud; CHECK (ud.open (reg, "data").ok);
    sldj::writeAudio (jf (src / "Drums" / "hit0.wav"), { sldj::noise (3000, 10, 0.6f, 0.05, 48000) }, 48000, 24);
    kit::SampleChoice c; c.rootId = "src"; c.rel = "Drums/hit0.wav"; c.absPath = kit::absPathIn (reg, "src", c.rel); c.role = "Kick";
    const auto id = kit::identify (pool, reg, c.absPath, true);
    CHECK (id.ok);
    c.contentHash = id.contentHash; c.pcmId = id.pcmId; c.rate = 48000; c.channels = 1; c.frames = 3000;
    std::int64_t did = 0; std::string err; std::vector<kit::DraftIssue> iss;
    CHECK (kit::Draft::create (ud, "E", did, err));
    kit::Draft d; CHECK (d.load (ud, did, iss, err));
    CHECK (d.assign (0, -1, c).empty());
    std::vector<kit::DraftIssue> bi; const auto k = d.build (reg, bi);
    CHECK (bi.empty());
    auto held = pool.lease ("scan", err, 5000);                               // the only worker is busy (indexing, a job)
    CHECK ((bool) held);
    std::thread t ([&] { std::this_thread::sleep_for (std::chrono::seconds (3)); held = {}; });
    kit::Exporter ex (reg, w, pool, "data");
    const auto t0 = Clock::now();
    const auto r = ex.collected (k, "exp1", "Collected");                    // exactly the shell's call (message thread)
    const auto ms = msBetween (t0, Clock::now());
    t.join();
    sldt::note ("caller_blocked_ms", std::to_string (ms)); sldt::note ("export_ok", r.ok ? "yes" : "no");
    CHECK (ms < 1000);                                                        // FAILS: ~3000 ms (up to 30 s per sample)
}

// ------------------------------------------------------------------------------------------------ measurement (B3-03 / B3-16)
// the cold similarity query (the in-memory index rebuild that follows every scan, describe, removal and - since B3-03 -
// every label edit) at 100k analysed audio, with the effective-family JOIN and 10k owner labels, on the message thread
TEST (ReviewB4Measure, ColdSimilarityRebuildAt100k)
{
    const fsys::path base (sldt::tempDir ("b4-m1"));
    fsys::create_directories (base / "Src");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    std::string root; for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
    const int n = 100000;
    auto& db = m.index().db();
    CHECK (db.run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < ?)"
                   " INSERT INTO files (root_id, rel_path, generation, state, pcm_id) SELECT ?, (CASE x % 3 WHEN 0 THEN 'Kick/' WHEN 1 THEN 'Piano/' ELSE 'Misc/' END) || x || '.wav', 1, 'present', printf ('%064x', x) FROM c",
                   { (std::int64_t) n, root }).ok);
    {
        store::Db::Tx tx (db); CHECK (tx.active());
        std::uint32_t s = 12345;
        for (int i = 1; i <= n; ++i)
        {
            similarity::Vec v; for (auto& x : v) { s = s * 1664525u + 1013904223u; x = (float) ((s >> 8) % 6000) / 1000.0f - 3.0f; }
            char h[65]; std::snprintf (h, sizeof h, "%064x", i);
            CHECK (db.run ("INSERT INTO audio_descriptors (pcm_id, descriptor_version, vec) VALUES (?, 1, unhex (?))", { std::string (h), similarity::toStoredHex (v, false) }).ok);
        }
        CHECK (tx.commit().ok);
    }
    {
        store::Db::Tx tx (m.userData().db()); CHECK (tx.active());
        for (int i = 1; i <= n; i += 10)
        {
            char h[65]; std::snprintf (h, sizeof h, "%064x", i);
            CHECK (m.userData().db().run ("INSERT INTO label_override (pcm_id, family, role, articulation, at) VALUES (?, 'keys', 'Piano', NULL, 1)", { std::string (h) }).ok);
        }
        CHECK (tx.commit().ok);
    }
    app::AppModel::DiscoverRow row; { char h[65]; std::snprintf (h, sizeof h, "%064x", 7); row.pcmId = h; }
    app::AppModel::SimilarQuery q; q.k = 50; q.sameFamily = true;
    std::string e;
    auto t0 = Clock::now(); auto hits = m.similarTo (row, q, &e); const auto cold = msBetween (t0, Clock::now());
    sldt::note ("cold_ms_100k", std::to_string (cold)); sldt::note ("error", e); sldt::note ("hits", std::to_string (hits.size()));
    t0 = Clock::now(); hits = m.similarTo (row, q, &e); sldt::note ("warm_ms_100k", std::to_string (msBetween (t0, Clock::now())));
    CHECK (e.empty());
    CHECK (m.close());
}
