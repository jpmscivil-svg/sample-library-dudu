// Review B3 (fresh-context adversarial review of L0d + the B2 corrections, on 4431d64): counterexamples that FAIL on
// the reviewed code. JUCE part (workers, kit preview, drafts). Each test names the finding (B3-NN) and the guarantee it
// attacks. Synthetic files only.
#include "T.h"
#include "JuceUtil.h"
#include "AppModel.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "kit/Plan.h"
#include "kit/Preview.h"
#include "organise/Group.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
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

struct World
{
    fsys::path base, app, src, data;
    fs::RootRegistry reg;
    std::unique_ptr<fs::SafeWriter> w;
    std::unique_ptr<worker::WorkerPool> pool;
    explicit World (const std::string& tag, bool withWorker = true, int maxWorkers = worker::WorkerPool::kMaxWorkersTotal)
    {
        base = sldt::tempDir (tag); app = base / "App"; src = base / "Samples"; data = base / "AppData";
        for (auto& d : { app, src, data }) fsys::create_directories (d);
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        if (withWorker)
        {
            const fsys::path exe (SLD_PRODUCT_EXE);
            fsys::copy_file (exe, app / exe.filename());
            pool = std::make_unique<worker::WorkerPool> (s8 (app / exe.filename()), w.get(), "data", worker::WorkerLimits {}, maxWorkers);
        }
    }
    std::string abs (const std::string& rel) { return kit::absPathIn (reg, "src", rel); }
};

// a synthetic in-memory sample (no worker): mono, `frames` frames of `value`
kit::SamplePtr mkSample (std::int64_t frames, const std::string& digest, float value = 0.25f)
{
    auto s = std::make_shared<sd::SampleData>();
    s->channels = 1; s->frames = frames; s->rate = 48000; s->pcmDigest = digest; s->fileHash = "h-" + digest;
    s->chan[0].assign ((size_t) frames + 2 * sd::SampleData::kPad, 0.0f);
    for (std::int64_t i = 0; i < frames; ++i) s->chan[0][(size_t) (i + sd::SampleData::kPad)] = value;
    return s;
}
// a one-pad kit (note 36) playing `s`, and its PreviewLoad
void oneKit (const kit::SamplePtr& s, sd::Kit& k, kit::PreviewLoad& L, int polyLimit = 4)
{
    k = sd::Kit(); for (auto& p : k.pads) p.used = false;
    auto& P = k.pads[0]; P.used = true; P.notes = { { 36, 0 } }; P.polyLimit = polyLimit; P.layers.resize (1);
    P.layers[0].sample.pcmDigest = juce::String (s->pcmDigest); P.layers[0].sample.fileHash = juce::String (s->fileHash);
    P.layers[0].sample.frames = s->frames; P.layers[0].sample.rate = s->rate; P.layers[0].sample.channels = 1;
    L = kit::PreviewLoad(); L.samples.assign ((size_t) sd::kMaxPads, {}); L.samples[0] = { s }; L.byDigest[s->pcmDigest] = s; L.bytes = s->bytes();
}
float peakOf (const std::vector<float>& v) { float p = 0; for (float x : v) p = std::max (p, std::abs (x)); return p; }

// a session with Kicks / Hats / Pads indexed (and analysed)
struct SimWorld
{
    fsys::path base; app::AppModel m; std::string root;
    explicit SimWorld (const std::string& tag, bool analyse = true)
    {
        base = sldt::tempDir (tag);
        const double r = 48000;
        for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Kicks" / ("k" + std::to_string (i) + ".wav")), { kick (45 + 4 * i, 0.2 + 0.02 * i, 0.6, r) }, r, 24);
        for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Hats" / ("h" + std::to_string (i) + ".wav")), { sldj::noise (8000, 70 + (unsigned) i, 0.5f, 0.02) }, r, 24);
        for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Pads" / ("p" + std::to_string (i) + ".wav")), { sldj::sine (96000, 110.0 * (1 + i * 0.1), r, 0.4f) }, r, 24);
        std::string err;
        CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
        CHECK (m.addSource (s8 (base / "Src")).ok);
        for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
        CHECK (m.scanSource (root).completed);
        if (analyse) { const auto d = m.describe (100); CHECK (d.described == 18); }
    }
    app::AppModel::DiscoverRow row (const std::string& word)
    {
        app::AppModel::DiscoverFilter f; f.text = word;
        const auto rows = m.discoverPage (f, 0, 5);
        CHECK (rows.size() == 1);
        return rows.empty() ? app::AppModel::DiscoverRow {} : rows[0];
    }
};
} // namespace

// ------------------------------------------------------------------------------------------------ B3-01 (G6)
// KitPreview::beginLoad() sets the audition cache to kAuditionTotalBytes - budget() - retiredBytes() in size_t. budget()
// is 224 MB, so as soon as the previous kits' retired samples exceed 32 MB the subtraction wraps: the cache budget
// becomes ~1.8e19 bytes and NOTHING bounds the audition cache during the load. Retired samples stay counted until the
// engine has released them - with no running device (studio mode, no device) that is forever, otherwise ~250 ms.
TEST (ReviewB3, B3_01_BeginLoadUnderflowsWhenRetiredSamplesExceed32MB)
{
    audition::Cache cache;
    kit::KitPreview kp (cache);
    std::string err;
    {
        sd::Kit k; kit::PreviewLoad L;
        oneKit (mkSample (10'000'000, "A"), k, L);                            // 40 MB kit A
        CHECK (kp.publish (k, std::move (L), err));
    }
    {
        sd::Kit k; kit::PreviewLoad L;
        oneKit (mkSample (10'000'000, "B"), k, L);                            // kit B: A's samples are retired
        CHECK (kp.publish (k, std::move (L), err));
    }
    sldt::note ("retired_bytes", std::to_string (kp.retiredBytes()));
    sldt::note ("pinned_bytes", std::to_string (kp.pinnedBytes()));
    CHECK (kp.retiredBytes() > (32u << 20));
    kp.beginLoad();                                                           // the shell's Preview button (Main.cpp:319)
    sldt::note ("cache_budget_during_load", std::to_string (cache.budget()));
    for (int i = 0; i < 230; ++i)
    {
        auto c = std::make_shared<audition::Chunk>(); c->pcm.assign ((size_t) 262144, 0.0f);   // 1 MiB each
        cache.put ("h" + std::to_string (i), 0, c);
    }
    const auto held = cache.bytes() + kp.pinnedBytes() + kp.retiredBytes();
    sldt::note ("cache_plus_preview_plus_retired", std::to_string (held));
    CHECK (cache.budget() <= kit::kAuditionTotalBytes);                      // FAILS: ~1.8e19 (size_t wrap)
    CHECK (held <= kit::kAuditionTotalBytes);                                 // FAILS: ~325 MB held
    kp.endLoad();
}

// ------------------------------------------------------------------------------------------------ B3-02 (G6)
// MIDI input and the groove timer keep queueing notes while the device is stopped (studio mode releases the device but
// the MIDI callback and the groove stay registered; also before the first device start). prepare() clears the
// MidiBuffer but not the FIFO, so on the next device start the queued notes (up to 1024) fire at once, 32 per block:
// a burst of stale notes (e.g. what the owner played into the DAW during studio mode).
TEST (ReviewB3, B3_02_NotesQueuedWhileTheDeviceIsStoppedFireAsABurstOnRestart)
{
    std::string err;
    auto firstBlockPeak = [&] (int queuedBeforeStart)
    {
        audition::Cache cache; kit::KitPreview kp (cache);
        sd::Kit k; kit::PreviewLoad L; oneKit (mkSample (48000, "S", 0.25f), k, L, 16);
        CHECK (kp.publish (k, std::move (L), err));
        for (int i = 0; i < queuedBeforeStart; ++i) kp.noteOn (36, 100);     // MIDI / groove while the device is stopped
        CHECK (kp.prepare (48000, 256, err));                                 // the device (re)starts
        if (queuedBeforeStart == 0) kp.noteOn (36, 100);                      // one live note, for reference
        std::vector<float> l (256, 0.0f), r (256, 0.0f); float* o[2] = { l.data(), r.data() };
        kp.renderAdd (o, 2, 256);
        return std::max (peakOf (l), peakOf (r));
    };
    const float one = firstBlockPeak (0), burst = firstBlockPeak (200);
    sldt::note ("one_live_note_peak", std::to_string (one));
    sldt::note ("first_block_peak_after_restart", std::to_string (burst));
    CHECK (one > 0.0f);
    CHECK (burst <= one * 1.01f);                                             // FAILS: many stale notes at once
}

// ------------------------------------------------------------------------------------------------ B3-03 (G4/G5)
// The family filter partitions the cached index by the INDEX path label (files.label_family) while the query uses the
// owner's EFFECTIVE label (labelOf: label_override first). setLabel never marks the cache dirty either. An owner who
// relabels k1..k5 as "keys" still gets them back from a same-family search for the drum k0.
TEST (ReviewB3, B3_03_SameFamilyIgnoresTheOwnersLabels)
{
    SimWorld S ("b3-03");
    const auto k0 = S.row ("k0");
    std::vector<app::AppModel::DiscoverRow> others; for (int i = 1; i < 6; ++i) others.push_back (S.row ("k" + std::to_string (i)));
    app::AppModel::SimilarQuery q; q.k = 10; q.sameFamily = true;
    std::string e;
    (void) S.m.similarTo (k0, q, &e);                                         // the cache is built
    const auto rep = S.m.setLabel (others, "keys", "", "");
    CHECK (rep.error.empty()); CHECK (rep.ok == 5);
    const auto fam0 = S.m.labelOf (k0).family;
    const auto hits = S.m.similarTo (k0, q, &e);
    CHECK (e.empty());
    int wrong = 0; for (auto& h : hits) wrong += S.m.labelOf (h.row).family != fam0;
    sldt::note ("query_family", fam0);
    sldt::note ("hits_of_another_family", std::to_string (wrong) + " of " + std::to_string (hits.size()));
    CHECK (wrong == 0);                                                       // FAILS: the relabelled kicks come back
    CHECK (S.m.close());
}

// ------------------------------------------------------------------------------------------------ B3-04 (G3 "resumable")
// describeImpl picks "ORDER BY pcm_id LIMIT maxItems" among audio WITHOUT a descriptor. A failure (file gone, root
// offline, descriptor refused, a stall) records nothing, so the same rows head the window on every run: once maxItems
// rows fail permanently, no other audio is ever analysed (startScan uses 5000; an offline drive with 5000 un-analysed
// files is enough). Here maxItems = 2 and the files of the two lowest PcmIds are gone (not re-indexed yet).
TEST (ReviewB3, B3_04_PermanentlyFailingRowsStarveTheDescribePass)
{
    SimWorld S ("b3-04", false);
    app::AppModel::DiscoverFilter all;
    auto rows = S.m.discoverPage (all, 0, 100);
    CHECK (rows.size() == 18);
    std::sort (rows.begin(), rows.end(), [] (auto& a, auto& b) { return a.pcmId < b.pcmId; });
    for (int i = 0; i < 2; ++i) fsys::remove (S.base / "Src" / fsys::u8path (rows[(size_t) i].rel));
    int described = 0, failed = 0, remaining = 0;
    for (int run = 0; run < 4; ++run) { const auto d = S.m.describe (2); described += d.described; failed += d.failed; remaining = d.remaining; }
    sldt::note ("over_4_runs", std::to_string (described) + " analysed, " + std::to_string (failed) + " failed, " + std::to_string (remaining) + " left");
    CHECK (described > 0);                                                    // FAILS: 0 - the 16 playable files are never analysed
    CHECK (S.m.close());
}

// ------------------------------------------------------------------------------------------------ B3-05 (G8)
// "Like a file..." calls AppModel::similarToFile on the MESSAGE thread (Main.cpp:464). It leases a scan worker with a
// 30 s wait and runs the descriptor with no total timeout and no cancel. While the workers are busy (an indexing run,
// a kit job) the UI is frozen for the whole wait. Here both workers are held for 3 s.
TEST (ReviewB3, B3_05_SimilarToFileBlocksItsCallerWhileTheWorkersAreBusy)
{
    SimWorld S ("b3-05");
    sldj::writeAudio (jf (S.base / "Elsewhere" / "ref.wav"), { kick (50, 0.22, 0.7, 48000) }, 48000, 24);
    std::string err;
    auto a = S.m.pool().lease ("scan", err, 5000);
    auto b = S.m.pool().lease ("scan", err, 5000);
    CHECK ((bool) a); CHECK ((bool) b);
    std::thread t ([&] { std::this_thread::sleep_for (std::chrono::seconds (3)); a = {}; b = {}; });
    app::AppModel::SimilarQuery q; q.k = 5; std::string e;
    const auto t0 = Clock::now();
    const auto hits = S.m.similarToFile (s8 (S.base / "Elsewhere" / "ref.wav"), q, &e);
    const auto ms = msBetween (t0, Clock::now());
    t.join();
    sldt::note ("caller_blocked_ms", std::to_string (ms)); sldt::note ("hits", std::to_string (hits.size())); sldt::note ("error", e);
    CHECK (ms < 1000);                                                        // FAILS: ~3000 ms (up to 30 s + the analysis)
    CHECK (S.m.close());
}

// ------------------------------------------------------------------------------------------------ B3-06 (G8)
// The Kit Builder's job thread is joined without a deadline in ~KitView (before AppModel::close). identify() - used by
// "Assign" and by identifyPlan for "Kit from results" - waits up to 30 s for a lease and runs the fingerprint with no
// cancel flag, so a cancel is not observed within one worker call (the B2-09 fix covers loadPreview only).
TEST (ReviewB3, B3_06_IdentifyIgnoresTheKitBuilderCancel)
{
    World W ("b3-06", true, 1);
    sldj::writeAudio (jf (W.src / "a.wav"), { sldj::noise (20000, 5) }, 48000, 16);
    organise::GroupItem it; it.id = 1; it.rel = "a.wav"; it.family = "drums"; it.rate = 48000; it.channels = 1; it.frames = 20000;
    const std::vector<organise::GroupItem> items { it };
    const auto plan = organise::planKit (items);
    CHECK (! plan.pads.empty());
    std::string err;
    auto held = W.pool->lease ("scan", err, 5000);                            // the only worker is busy
    CHECK ((bool) held);
    std::atomic<bool> cancel { false };
    Clock::time_point cancelledAt, returnedAt; kit::LayerIds ids;
    std::thread job ([&] { ids = kit::identifyPlan (plan, items, "src", *W.pool, W.reg, &cancel); returnedAt = Clock::now(); });
    std::this_thread::sleep_for (std::chrono::milliseconds (200));
    cancelledAt = Clock::now(); cancel.store (true);                          // the panel closes
    std::this_thread::sleep_for (std::chrono::seconds (4));
    held = {};                                                                // (the test lets it finish; the product waits up to 30 s)
    job.join();
    const auto late = msBetween (cancelledAt, returnedAt);
    sldt::note ("returned_ms_after_cancel", std::to_string (late)); sldt::note ("cancelled", ids.cancelled ? "yes" : "no");
    CHECK (late < 1000);                                                      // FAILS: ~4000 ms
}

// ------------------------------------------------------------------------------------------------ B3-07 (G9: B2-05 v1 compatibility)
// A draft saved before the B2-05 correction keeps every layer's library entry in kit_json ("v":1,"layers") and plain
// pad rows. It loads (entries merged), but the first save writes kit_json v2 (no "layers") and rewrites only the DIRTY
// pads' rows in the {"pad","lib"} form: every untouched pad's library entries (location, identity, role) are lost.
TEST (ReviewB3, B3_07_TheFirstSaveOfAV1DraftDropsTheLibraryEntriesOfUntouchedPads)
{
    World W ("b3-07", false);
    store::UserData ud; CHECK (ud.open (W.reg, "data").ok);
    std::int64_t id = 0; std::string err; std::vector<kit::DraftIssue> iss;
    CHECK (kit::Draft::create (ud, "K", id, err));
    auto choice = [] (int i, const std::string& rel)
    {
        kit::SampleChoice c; c.rootId = "src"; c.rel = rel; c.absPath = "/x/" + rel; c.role = "Kick";
        char h[65]; std::snprintf (h, sizeof h, "%064x", i); c.contentHash = h; std::snprintf (h, sizeof h, "%064x", i + 1000000); c.pcmId = h;
        c.rate = 48000; c.channels = 1; c.frames = 1000; return c;
    };
    {
        kit::Draft d; CHECK (d.load (ud, id, iss, err));
        CHECK (d.assign (0, -1, choice (1, "Drums/kick.wav")).empty());
        CHECK (d.assign (1, -1, choice (2, "Drums/snare.wav")).empty());
        CHECK (d.flush (ud, 0, true, err));
    }
    // rewrite the stored draft in the v1 layout (as L0c fa5059a wrote it): kit-level layers, plain pad rows
    {
        std::vector<store::Row> rows; CHECK (ud.db().query ("SELECT pad, json FROM kit_draft_pads WHERE draft_id = ?", { id }, rows).ok);
        auto* layers = new juce::DynamicObject();
        for (auto& r : rows)
        {
            juce::var v; CHECK (juce::JSON::parse (juce::String::fromUTF8 (std::get<std::string> (r[1]).c_str()), v).wasOk());
            const auto pad = std::get<std::int64_t> (r[0]);
            if (auto* lib = v.getProperty ("lib", {}).getDynamicObject())
                for (auto& p : lib->getProperties()) layers->setProperty (juce::String (pad) + "." + p.name.toString(), p.value);
            CHECK (ud.db().run ("UPDATE kit_draft_pads SET json = ? WHERE draft_id = ? AND pad = ?",
                                { juce::JSON::toString (v.getProperty ("pad", {}), true).toStdString(), id, pad }).ok);
        }
        std::vector<store::Row> k; CHECK (ud.db().query ("SELECT kit_json FROM kit_drafts WHERE id = ?", { id }, k).ok && k.size() == 1);
        juce::var kv; CHECK (juce::JSON::parse (juce::String::fromUTF8 (std::get<std::string> (k[0][0]).c_str()), kv).wasOk());
        auto* lib = new juce::DynamicObject(); lib->setProperty ("v", 1); lib->setProperty ("beyondV1", false); lib->setProperty ("layers", juce::var (layers));
        kv.getDynamicObject()->setProperty ("library", juce::var (lib));
        CHECK (ud.db().run ("UPDATE kit_drafts SET kit_json = ? WHERE id = ?", { juce::JSON::toString (kv, true).toStdString(), id }).ok);
    }
    kit::Draft v1; iss.clear();
    CHECK (v1.load (ud, id, iss, err));
    sldt::note ("v1_entries_after_load", std::to_string (v1.library().size()));
    CHECK (v1.library().size() == 2);                                         // v1 drafts still load (holds)
    CHECK (v1.setPadName (0, "Kick").empty());                                // one edit, on pad 1 only
    v1.gestureEnd(); CHECK (v1.flush (ud, 0, true, err));
    kit::Draft again; iss.clear();
    CHECK (again.load (ud, id, iss, err));
    sldt::note ("entries_after_first_save", std::to_string (again.library().size()));
    CHECK (again.library().size() == 2);                                      // FAILS: 1 - pad 2's entry is gone
    CHECK (again.library().count ("1.0") == 1);
}

// ------------------------------------------------------------------------------------------------ B3-08 (G7)
// Settings are "re-validated on read" for their length only. The shell applies ui.gain straight to the audition player
// (Main.cpp:516: player.gain = getDoubleValue (setting ("ui.gain")) - no clamp; the slider's 0..1 range is bypassed).
// A restored backup (untrusted) with ui.gain = 1000 plays every audition at +60 dB into the device clamp.
TEST (ReviewB3, B3_08_ARestoredGainSettingIsNotRevalidated)
{
    const fsys::path base (sldt::tempDir ("b3-08"));
    fsys::create_directories (base / "Samples");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.userData().db().run ("INSERT INTO settings (key, value) VALUES ('ui.gain', '1000') ON CONFLICT (key) DO UPDATE SET value = excluded.value", {}).ok);   // as restored
    const double gain = juce::String (m.setting ("ui.gain", "0.7")).getDoubleValue();   // exactly the shell's expression
    sldt::note ("gain_applied_by_the_shell", std::to_string (gain));
    CHECK (gain >= 0.0 && gain <= 1.0);                                       // FAILS: 1000
    CHECK (m.close());
}

// ------------------------------------------------------------------------------------------------ measurement (no finding by itself)
// how long the "descriptor" op runs on the largest input it accepts (30 s at a high rate): it sends NO progress frame,
// so the 30 s stall watchdog applies to the whole analysis
TEST (ReviewB3Measure, DescriptorTimeOnALongHighRateFile)
{
    SimWorld S ("b3-m1", false);
    const double rate = 384000;
    const int frames = (int) (rate * 30);
    sldj::writeAudio (jf (S.base / "Elsewhere" / "long.wav"), { sldj::sine (frames, 440.0, rate, 0.4f) }, rate, 24);
    app::AppModel::SimilarQuery q; q.k = 5; std::string e;
    const auto t0 = Clock::now();
    (void) S.m.similarToFile (s8 (S.base / "Elsewhere" / "long.wav"), q, &e);
    sldt::note ("ms", std::to_string (msBetween (t0, Clock::now()))); sldt::note ("error", e);
    CHECK (S.m.close());
}

// ------------------------------------------------------------------------------------------------ B3-14 (G9: B2-21 confinement)
// absPathIn now refuses any ':' in a relative location (meant for Windows drives / streams). On POSIX file systems ':'
// is an ordinary file-name character, so a legitimately indexed sample such as "Kicks/Kick: hard.wav" can no longer be
// resolved: assign / kit build / export report it "offline".
TEST (ReviewB3, B3_14_AColonInAPosixFileNameMakesTheSampleOffline)
{
#ifdef _WIN32
    sldt::skip ("':' is not a file-name character on Windows");
#else
    World W ("b3-14", false);
    sldj::writeAudio (jf (W.src / "Kicks" / "Kick: hard.wav"), { sldj::noise (2000, 1) }, 48000, 16);
    CHECK (fsys::exists (W.src / "Kicks" / "Kick: hard.wav"));
    const auto p = kit::absPathIn (W.reg, "src", "Kicks/Kick: hard.wav");
    sldt::note ("resolved", p.empty() ? "(refused)" : p);
    CHECK (! p.empty());                                                      // FAILS: refused
    CHECK (kit::absPathIn (W.reg, "src", "../AppData/x").empty());            // the confinement itself holds
#endif
}
