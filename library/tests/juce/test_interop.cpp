// WP6: interoperability proof (N01 §7). The pinned, already-built "Sampler Dudu Test" VST3 (hash-checked by CI, read
// only) is hosted through JUCE's VST3 host; the library renders the same kit through the pinned core engine.
//  T-L04a: every one of the 34 output channels, peak error <= -120 dBFS (and RMS reported).
//  T-L04b: library downmix vs the sum of the VST outputs, computed by the same summing code, <= -120 dBFS.
//  Matrix: 44.1 / 48 / 96 kHz x block 64 / 512 / 1-sample-jitter variable block, offline.
#include "T.h"
#include "JuceUtil.h"
#include <filesystem>
#include <limits>

namespace fsys = std::filesystem;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }

sd::Kit interopKit (const fsys::path& dir)
{
    sd::Kit k = sd::Kit::makeDefault(); k.name = "Interop";
    for (auto& p : k.pads) { p.used = false; p.layers.clear(); }
    const int outs = sd::kNumOutputs;   // 17 stereo outputs: every one is driven
    for (int i = 0; i < outs + 3; ++i)
    {
        auto& p = k.pads[(size_t) i];
        p.used = true; p.name = "I" + juce::String (i + 1); p.notes = { { 36 + i, 0 } };
        p.output = i % outs;
        const auto f = dir / ("s" + std::to_string (i) + ".wav");
        const double rate = (i % 3 == 0) ? 44100 : (i % 3 == 1) ? 48000 : 96000;   // engine resampling is exercised
        if (i % 4 == 3) sldj::writeAudio (jf (f), { sldj::sine (12000, 110.0 * (1 + i % 5), rate, 0.4f), sldj::noise (12000, (unsigned) i, 0.3f) }, rate, 24);
        else sldj::writeAudio (jf (f), { sldj::noise (10000 + 500 * i, 100u + (unsigned) i, 0.6f, 0.05 + 0.01 * i, rate) }, rate, i % 2 ? 16 : 24);
        sd::Layer l; l.sample.absPath = jf (f).getFullPathName(); p.layers = { l };
    }
    // coverage: velocity layers, round robin, choke, buses + processing, filter, pitch envelope, level/pan/tune
    {
        auto& p = k.pads[1]; auto l2 = p.layers[0]; l2.sample.absPath = k.pads[2].layers[0].sample.absPath;
        p.layers[0].velHi = 90; l2.velLo = 91; p.layers.push_back (l2); p.layerMode = sd::LayerMode::Velocity;
    }
    {
        auto& p = k.pads[3]; auto l2 = p.layers[0]; l2.sample.absPath = k.pads[4].layers[0].sample.absPath; l2.tuneSemis = 3;
        p.layers.push_back (l2); p.layerMode = sd::LayerMode::RoundRobin;
    }
    k.pads[5].chokeGroup = 1; k.pads[6].chokeGroup = 1;
    k.buses[0].used = true; k.buses[0].name = "Bus A"; k.buses[0].output = 9; k.buses[0].levelDb = -3.0;
    { sd::Slot s; s.type = "comp"; s.params.set ("threshDb", -18.0); k.buses[0].fx.push_back (s); }
    k.pads[17].bus = 0; k.pads[18].bus = 0;
    k.pads[7].filter = { sd::FilterType::LowPass, 1800.0, 0.3 }; k.pads[8].filter = { sd::FilterType::HighPass, 900.0, 0.1 };
    k.pads[10].pitchEnv = { 7.0, 1.0, 60.0 };
    k.pads[11].levelDb = -6.0; k.pads[12].pan = -0.5; k.pads[13].tuneSemis = -7; k.pads[14].tuneCents = 25;
    k.pads[15].env.releaseMs = 120; k.pads[15].playMode = sd::PlayMode::Gate;
    { sd::Slot s; s.type = "comp"; s.params.set ("threshDb", -24.0); k.pads[16].fx.push_back (s); }
    return k;
}

sldj::RenderSpec interopSpec (double rate, int block, bool jitter)
{
    sldj::RenderSpec s; s.rate = rate; s.block = block; s.jitter = jitter; s.frames = (int) (rate * 3.0);
    const auto at = [&] (double sec) { return (int) (sec * rate); };
    for (int i = 0; i < sd::kNumOutputs + 3; ++i) s.events.push_back ({ at (0.01 + 0.031 * i) + i, 36 + i, 127 - 4 * i });
    for (int r = 0; r < 3; ++r) s.events.push_back ({ at (0.9 + 0.1 * r) + 7, 39, 100 });       // round robin
    s.events.push_back ({ at (0.95) + 3, 37, 120 });                                               // upper velocity layer
    s.events.push_back ({ at (1.0), 41, 100 }); s.events.push_back ({ at (1.02) + 1, 42, 100 }); // choke
    s.events.push_back ({ at (1.3), 51, 0 });                                                      // gate release (note off)
    return s;
}
} // namespace

TEST (Interop, N09_013_ComparatorFailsOnNonFinite)
{
    sldj::Outputs a (2, std::vector<float> (10, 0.25f)), b = a;
    CHECK (sldj::compare (a, b).within (-120.0));
    b[1][3] = std::numeric_limits<float>::quiet_NaN();
    auto c = sldj::compare (a, b); CHECK (! c.finite()); CHECK (! c.within (-120.0));
    a[0][0] = std::numeric_limits<float>::infinity(); b[1][3] = 0.25f;
    CHECK (! sldj::compare (a, b).within (-120.0));
    CHECK (sldj::tailPeakDb (a, 10) > 0.0);
    CHECK (! sldj::compare (sldj::Outputs {}, sldj::Outputs {}).within (-120.0));            // empty renders never "match"
}

TEST (Interop, TL04a_TL04b_PerOutputAndDownmixMatrix)
{
#if ! SLD_VST3_HOST
    sldt::skip ("Windows-only: the pinned test VST3 binary exists for Windows x64 (trial-v0.2.3-binaries)");
#else
    if (! sldj::pinnedTestBundle().exists()) { CHECK (false); sldt::note ("bundle", "SLD_TEST_VST3 missing"); return; }
    const auto dir = fsys::path (sldt::tempDir ("interop"));
    const auto kit = interopKit (dir);
    double worstA = -600, worstB = -600; int cases = 0;
    for (double rate : { 44100.0, 48000.0, 96000.0 })
        for (auto [block, jitter] : { std::pair { 64, false }, std::pair { 512, false }, std::pair { 128, true } })
        {
            const auto spec = interopSpec (rate, block, jitter);
            sldj::Outputs lib, vst; std::string e1, e2;
            CHECK (sldj::renderCore (kit, spec, lib, e1)); CHECK (sldj::renderVst (kit, spec, vst, e2));
            if (! e1.empty() || ! e2.empty()) { sldt::note ("error", e1 + " | " + e2); return; }
            const std::string tag = std::to_string ((int) rate) + "_" + (jitter ? "jitter" : std::to_string (block));
            // the harness reaches every output: each of the 34 channels carries signal in both renders
            int silentLib = 0, silentVst = 0;
            for (size_t c = 0; c < lib.size(); ++c)
            {
                float pl = 0, pv = 0;
                for (float x : lib[c]) pl = std::max (pl, std::abs (x));
                for (float x : vst[c]) pv = std::max (pv, std::abs (x));
                silentLib += pl < 1e-3f; silentVst += pv < 1e-3f;
            }
            CHECK_EQ (silentLib, 0); CHECK_EQ (silentVst, 0);
            const auto a = sldj::compare (vst, lib);
            const auto b = sldj::compare (sldj::downmix (vst), sldj::downmix (lib));
            sldt::note ("TL04a_" + tag, "peak " + std::to_string (a.peakDb) + " dBFS, rms " + std::to_string (a.rmsDb) + " dBFS, worst ch " + std::to_string (a.worstChannel));
            sldt::note ("TL04b_" + tag, "peak " + std::to_string (b.peakDb) + " dBFS, rms " + std::to_string (b.rmsDb) + " dBFS");
            CHECK (a.within (-120.0)); CHECK (b.within (-120.0));
            CHECK (a.finite()); CHECK (b.finite());
            // the whole tail is inside the render: the last 10 ms are below -120 dBFS on every channel, in both renders
            const double tv = sldj::tailPeakDb (vst, (size_t) (rate / 100)), tl = sldj::tailPeakDb (lib, (size_t) (rate / 100));
            sldt::note ("tail_" + tag, std::to_string (tv) + " / " + std::to_string (tl));
            CHECK (tv <= -120.0); CHECK (tl <= -120.0);
            worstA = std::max (worstA, a.peakDb); worstB = std::max (worstB, b.peakDb); ++cases;
        }
    sldt::note ("cases", std::to_string (cases));
    sldt::note ("worst_TL04a_dBFS", std::to_string (worstA));
    sldt::note ("worst_TL04b_dBFS", std::to_string (worstB));
#endif
}
