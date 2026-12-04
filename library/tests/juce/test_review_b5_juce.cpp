// Review B5 (focused corrective review of the B4 resolution, on 1df8d51): counterexamples that FAIL on the reviewed
// code. JUCE part (AppModel with workers, similarity, export). Synthetic files only. One measurement case
// (ReviewB5Measure) passes by design.
#include "T.h"
#include "JuceUtil.h"
#include "AppModel.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "similarity/Descriptor.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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
} // namespace

// ------------------------------------------------------------------------------------------------ B5-04 (B4-02, G8/G9)
// close() now waits for the indexing slot, also for a removal on the model's thread (startRemoveSource), but the removal
// loop (AppModel.cpp removeSourceImpl) still never looks at closed_ / cancelRequested_: close() cannot stop it between
// two 2,000-row batches. A quit during the removal of a large source therefore always waits the shell's whole 10 s
// deadline and then ends in std::_Exit (Main.cpp shutdown) - and the rows it leaves are never removed later (B5-05).
TEST (ReviewB5, B5_04_CloseCannotStopASourceRemovalBetweenBatches)
{
    const fsys::path base (sldt::tempDir ("b5-04"));
    sldj::writeAudio (jf (base / "Src" / "a.wav"), { sldj::noise (2000, 3) }, 48000, 16);
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    std::string root; for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
    CHECK (m.scanSource (root).completed);
    CHECK (m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 600000)"
                               " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c", { root }).ok);
    std::atomic<bool> done { false };
    const auto t0 = Clock::now();
    CHECK (m.startRemoveSource (root, [&] (const fs::Status&) { done.store (true); }));   // the shell's path (Main.cpp removeB)
    for (int i = 0; i < 400; ++i)
    {
        bool started = false; for (auto& x : m.roots()) if (x.id == root && x.state == "removed") started = true;
        if (started) break;
        std::this_thread::sleep_for (std::chrono::milliseconds (5));
    }
    std::this_thread::sleep_for (std::chrono::milliseconds (100));
    const auto tc = Clock::now();
    const bool closed = m.close (1000);                                      // a quit: cancel signalled, 1 s deadline
    sldt::note ("close_1000ms_returned", closed ? "true" : "false (the removal kept the slot)");
    sldt::note ("close_waited_ms", std::to_string (msBetween (tc, Clock::now())));
    CHECK (closed);                                                           // FAILS: the removal does not stop between batches
    if (! closed) { const bool c2 = m.close (-1); sldt::note ("removal_total_ms", std::to_string (msBetween (t0, Clock::now()))); CHECK (c2); }
}

// ------------------------------------------------------------------------------------------------ B5-05 (B4-02 / B4-04, G4)
// A removal cut short by the quit fallback leaves the rows of a root marked removed. Nothing ever finishes it: open()
// does not, and the owner cannot remove the source again (Remove needs a selected Discover row of it, and Discover hides
// those rows). Similarity keeps those audio in its index: they take places of the k nearest and are then dropped by
// the removed-root filter (Similarity.cpp similarHits), so a query returns FEWER than k hits although enough other
// candidates exist. (The cut-short state is set here directly: removed_at set, rows left - exactly what the fallback
// leaves.)
TEST (ReviewB5, B5_05_LeftoverRowsOfACutShortRemovalTakeSimilarityPlaces)
{
    const fsys::path base (sldt::tempDir ("b5-05"));
    const double r = 48000;
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "A" / "Kick" / ("ka" + std::to_string (i) + ".wav")), { kick (45 + 4 * i, 0.2 + 0.02 * i, 0.6, r) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "B" / "Kick" / ("kb" + std::to_string (i) + ".wav")), { kick (47 + 4 * i, 0.21 + 0.02 * i, 0.6, r) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "B" / "Hats" / ("h" + std::to_string (i) + ".wav")), { sldj::noise (8000, 70 + (unsigned) i, 0.5f, 0.02) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "B" / "Piano" / ("p" + std::to_string (i) + ".wav")), { sldj::sine (96000, 110.0 * (1 + i * 0.1), r, 0.4f) }, r, 24);
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "A")).ok); CHECK (m.addSource (s8 (base / "B")).ok);
    std::string ra, rb; for (auto& x : m.roots()) if (x.kind == "source") (x.path.size() >= 2 && x.path.back() == 'A' && (x.path[x.path.size() - 2] == '/' || x.path[x.path.size() - 2] == '\\') ? ra : rb) = x.id;   // HARNESS FIX (disclosed): '\\' on Windows
    CHECK (m.scanSource (ra).completed); CHECK (m.scanSource (rb).completed);
    CHECK (m.describe (100).described >= 24);
    CHECK (m.userData().db().run ("UPDATE roots SET removed_at = 1 WHERE id = ?", { ra }).ok);   // cut short: rows left
    app::AppModel::DiscoverFilter f; f.text = "kb0";
    const auto sel = m.discoverPage (f, 0, 5); CHECK (sel.size() == 1);
    if (sel.size() != 1) return;
    app::AppModel::SimilarQuery q; q.k = 10;
    std::string e; const auto hits = m.similarTo (sel[0], q, &e);
    CHECK (e.empty());
    sldt::note ("eligible_other_audio_in_live_sources", "17");
    sldt::note ("hits_for_k10", std::to_string (hits.size()));
    CHECK ((int) hits.size() == q.k);                                         // FAILS: places taken by the removed root's audio
    CHECK (m.close());
}

// ------------------------------------------------------------------------------------------------ B5-06 (B4-06, G8)
// "Export collected" now runs on the Kit Builder job thread with the panel's cancel, and ~KitView sets that cancel and
// JOINS the job with no deadline (Main.cpp ~KitView) - before model.close (10000) and its _Exit fallback. The cancel is
// observed only inside identify(): the copy loop of collectedImpl never looks at it. A quit after validation still
// copies EVERY sample of the kit into staging (unbounded: a kit can hold GBs), then fails verification as "cancelled".
TEST (ReviewB5, B5_06_ACancelledCollectedExportStillCopiesEverySample)
{
    const fsys::path base (sldt::tempDir ("b5-06"));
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
    CHECK (kit::Draft::create (ud, "E", did, err));
    kit::Draft d; CHECK (d.load (ud, did, iss, err));
    const int n = 8; const int frames = 1500000;                              // 8 x ~4.5 MB
    for (int i = 0; i < n; ++i)
    {
        const auto rel = "Drums/hit" + std::to_string (i) + ".wav";
        sldj::writeAudio (jf (src / rel), { sldj::noise (frames, 10 + (unsigned) i, 0.6f, 1.0, 48000) }, 48000, 24);
        kit::SampleChoice c; c.rootId = "src"; c.rel = rel; c.absPath = kit::absPathIn (reg, "src", c.rel); c.role = "Kick";
        const auto id = kit::identify (pool, reg, c.absPath, true);
        CHECK (id.ok);
        c.contentHash = id.contentHash; c.pcmId = id.pcmId; c.rate = 48000; c.channels = 1; c.frames = frames;
        CHECK (d.assign (i, -1, c).empty());
    }
    std::vector<kit::DraftIssue> bi; const auto k = d.build (reg, bi);
    CHECK (bi.empty());
    std::atomic<bool> cancel { false };
    kit::Exporter ex (reg, w, pool, "data");
    ex.wait = { &cancel, 30000 };                                            // exactly the shell's job (Main.cpp exportKit)
    Clock::time_point tCancel;
    ex.testHook = [&] (const std::string& stage, const std::string&) { if (stage == "validated") { cancel.store (true); tCancel = Clock::now(); } };   // the quit
    const auto r = ex.collected (k, "exp1", "Collected");
    sldt::note ("copied_after_cancel", std::to_string (r.copied) + " of " + std::to_string (n));
    sldt::note ("ms_from_cancel_to_return", std::to_string (msBetween (tCancel, Clock::now())));
    sldt::note ("result", r.ok ? "ok" : (r.issues.empty() ? std::string ("failed") : r.issues[0].code + " " + r.issues[0].detail));
    CHECK (! r.ok);
    CHECK (r.copied == 0);                                                    // FAILS: every sample is copied after the cancel
}

// ------------------------------------------------------------------------------------------------ measurement (B5-01)
// how common the MAD = 0 fallback is on real descriptors: the attack element v[16] of 6 kicks, 6 hats, 6 piano tones
TEST (ReviewB5Measure, AttackElementIsMostlyConstantOnDrumOneShots)
{
    const fsys::path base (sldt::tempDir ("b5-m1"));
    const double r = 48000;
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Kick" / ("k" + std::to_string (i) + ".wav")), { kick (45 + 4 * i, 0.2 + 0.02 * i, 0.6, r) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Hats" / ("h" + std::to_string (i) + ".wav")), { sldj::noise (8000, 70 + (unsigned) i, 0.5f, 0.02) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Piano" / ("p" + std::to_string (i) + ".wav")), { sldj::sine (96000, 110.0 * (1 + i * 0.1), r, 0.4f) }, r, 24);
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    std::string root; for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
    CHECK (m.scanSource (root).completed);
    CHECK (m.describe (100).described >= 18);
    std::vector<store::Row> rows;
    CHECK (m.index().db().query ("SELECT hex (vec) FROM audio_descriptors", {}, rows).ok);
    int atMin = 0, total = 0; std::string vals;
    for (auto& row : rows)
    {
        similarity::Vec v; if (! similarity::fromStoredHex (std::get<std::string> (row[0]), v)) continue;
        ++total; atMin += v[16] == -3.0f; vals += std::to_string (v[16]) + " ";
    }
    sldt::note ("v16_equal_minus3", std::to_string (atMin) + " of " + std::to_string (total));
    sldt::note ("v16_values", vals);
    CHECK (m.close());
}
