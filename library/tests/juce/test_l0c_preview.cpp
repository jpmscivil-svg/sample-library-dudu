// L0c C5 (design D2 4.4, review B1-08/-09): kit preview. kit_decode in a worker reproduces the pinned core's
// decodeSample() bit for bit (equality test - the in-process core decode runs ONLY in this test binary); the preview's
// memory is carved from the 256 MB audition budget with exact accounting, per-layer cap and delta swaps; the 17 outputs
// are summed to the device pair. Synthetic files only.
#include "T.h"
#include "JuceUtil.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "kit/Preview.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
void le (std::string& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }
// raw RIFF/WAVE: fmt tag 1 = PCM, 3 = IEEE float
void rawWav (const fsys::path& p, int tag, int channels, int bits, int rate, const std::string& data)
{
    std::string h = "RIFF"; le (h, 36 + data.size(), 4); h += "WAVEfmt "; le (h, 16, 4); le (h, (std::uint64_t) tag, 2); le (h, (std::uint64_t) channels, 2);
    le (h, (std::uint64_t) rate, 4); le (h, (std::uint64_t) rate * (std::uint64_t) channels * (std::uint64_t) bits / 8, 4); le (h, (std::uint64_t) channels * (std::uint64_t) bits / 8, 2); le (h, (std::uint64_t) bits, 2);
    h += "data"; le (h, data.size(), 4);
    fsys::create_directories (p.parent_path());
    std::ofstream o (p, std::ios::binary); o << h << data;
}

struct World
{
    fsys::path base, app, src, data;
    fs::RootRegistry reg;
    std::unique_ptr<fs::SafeWriter> w;
    std::unique_ptr<worker::WorkerPool> pool;
    explicit World (const std::string& tag)
    {
        base = sldt::tempDir (tag); app = base / "App"; src = base / "Samples"; data = base / "AppData";
        for (auto& d : { app, src, data }) fsys::create_directories (d);
        const fsys::path exe (SLD_PRODUCT_EXE);
        fsys::copy_file (exe, app / exe.filename());
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        pool = std::make_unique<worker::WorkerPool> (s8 (app / exe.filename()), w.get(), "data");
    }
    std::string abs (const std::string& rel) { return kit::absPathIn (reg, "src", rel); }
};
std::vector<float> loud (int frames, unsigned seed, float peak) { auto v = sldj::noise (frames, seed, 1.0f, 10.0); for (auto& x : v) x *= peak; return v; }
} // namespace

TEST (L0cPreview, WorkerKitDecodeEqualsTheCoreDecodeBitForBit)
{
    World W ("l0c-prev1");
    const double r = 48000;
    // the T-L04 formats plus float above 0 dBFS, a file longer than one 1 Mi-frame chunk, non-finite and multichannel
    sldj::writeAudio (jf (W.src / "a16.wav"), { sldj::noise (9000, 1) }, r, 16);
    sldj::writeAudio (jf (W.src / "a24s.wav"), { sldj::noise (12000, 2), sldj::noise (12000, 3) }, 44100, 24);
    sldj::writeAudio (jf (W.src / "a32f.wav"), { loud (7000, 4, 1.8f), loud (7000, 5, 3.0f) }, r, 32);    // > 0 dBFS
    sldj::writeAudio (jf (W.src / "b.aif"), { sldj::noise (4000, 6) }, r, 24, "aiff");
    sldj::writeAudio (jf (W.src / "c.flac"), { sldj::sine (20000, 220.0, 96000), sldj::sine (20000, 330.0, 96000) }, 96000, 16, "flac");
    sldj::writeAudio (jf (W.src / "long.wav"), { sldj::noise (1200000, 7, 0.5f, 5.0) }, r, 16);              // 2 chunks
    {   // 32-bit integer PCM
        std::string d; std::uint32_t x = 99; for (int i = 0; i < 5000; ++i) { x = x * 1664525u + 1013904223u; le (d, x, 4); }
        rawWav (W.src / "i32.wav", 1, 1, 32, 48000, d);
    }
    {   // float with NaN / Inf: the core refuses (NonFinite)
        std::string d; for (int i = 0; i < 1000; ++i) { float v = i == 500 ? std::numeric_limits<float>::quiet_NaN() : i == 700 ? std::numeric_limits<float>::infinity() : 0.25f; std::uint32_t u; std::memcpy (&u, &v, 4); le (d, u, 4); }
        rawWav (W.src / "nan.wav", 3, 1, 32, 48000, d);
    }
    sldj::writeAudio (jf (W.src / "three.wav"), { sldj::noise (3000, 8), sldj::noise (3000, 9), sldj::noise (3000, 10) }, r, 24);   // 3 channels

    int compared = 0;
    for (const char* name : { "a16.wav", "a24s.wav", "a32f.wav", "b.aif", "c.flac", "long.wav", "i32.wav", "nan.wav", "three.wav" })
    {
        const auto core = sd::decodeSample (jf (W.src / name));                 // in-process: this test binary only
        std::string why;
        const auto got = kit::decodeInWorker (*W.pool, W.reg, W.abs (name), core.fileHash, core.fp.digest, (std::size_t) 1 << 30, why);
        sldt::note (name, core.status == sd::SampleStatus::Ok ? "core ok / worker " + (got ? std::string ("ok") : why)
                                                              : "core " + sd::statusText (core.status).toStdString() + " / worker " + (got ? std::string ("ok") : why));
        if (core.status != sd::SampleStatus::Ok) { CHECK (got == nullptr); CHECK (why.rfind ("not_playable", 0) == 0); continue; }
        CHECK (got != nullptr);
        if (! got) continue;
        const auto& c = *core.data;
        CHECK (got->channels == c.channels); CHECK (got->frames == c.frames); CHECK (got->rate == c.rate);
        CHECK (got->pcmDigest == c.pcmDigest); CHECK (got->fileHash == c.fileHash);
        CHECK (got->bytes() == c.bytes());
        for (int ch = 0; ch < c.channels; ++ch)
            CHECK (got->chan[ch].size() == c.chan[ch].size() && std::memcmp (got->chan[ch].data(), c.chan[ch].data(), c.chan[ch].size() * 4) == 0);
        ++compared;
    }
    CHECK (compared == 7);
    // not clamped: the float file keeps its > 0 dBFS values
    std::string why; const auto f = kit::decodeInWorker (*W.pool, W.reg, W.abs ("a32f.wav"), {}, {}, (std::size_t) 1 << 30, why);
    float peak = 0; if (f) for (std::int64_t i = 0; i < f->frames; ++i) peak = std::max (peak, std::abs (f->data (1)[i]));
    sldt::note ("float_peak", std::to_string (peak));
    CHECK (peak > 2.0f);
    // a file that is not the layer's identity is "changed"
    const auto other = kit::decodeInWorker (*W.pool, W.reg, W.abs ("a16.wav"), "00", {}, (std::size_t) 1 << 30, why);
    CHECK (other == nullptr); CHECK (why == "changed");
}

TEST (L0cPreview, ALayerAbove64MiSamplesIsRefusedBeforeDecoding)
{
    World W ("l0c-prev2");
    // 8-bit mono, 64 Mi + 1 frames (64 MiB of data)
    const std::uint64_t frames = ((std::uint64_t) 64 << 20) + 1;
    {
        std::string h = "RIFF"; le (h, 36 + frames, 4); h += "WAVEfmt "; le (h, 16, 4); le (h, 1, 2); le (h, 1, 2); le (h, 8000, 4); le (h, 8000, 4); le (h, 1, 2); le (h, 8, 2);
        h += "data"; le (h, frames, 4);
        std::ofstream o (W.src / "huge.wav", std::ios::binary); o << h;
        std::string block (1 << 20, (char) 0x80);
        for (std::uint64_t left = frames; left > 0; ) { const auto n = std::min<std::uint64_t> (left, block.size()); o.write (block.data(), (std::streamsize) n); left -= n; }
        o.put ((char) 0);                                                    // RIFF pad byte (odd data size)
    }
    std::string why;
    const auto got = kit::decodeInWorker (*W.pool, W.reg, W.abs ("huge.wav"), {}, {}, (std::size_t) 1 << 31, why);
    sldt::note ("huge", why);
    CHECK (got == nullptr); CHECK (why.rfind ("too_large", 0) == 0);
}

TEST (L0cPreview, ThePreviewIsCarvedFromTheAuditionBudgetWithExactAccountingAndDeltaSwaps)
{
    World W ("l0c-prev3");
    const double r = 48000;
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (W.src / ("s" + std::to_string (i) + ".wav")), { sldj::noise (40000 + 1000 * i, 20 + (unsigned) i) }, r, 24);
    auto layerOf = [&] (const std::string& rel)
    {
        const auto d = sd::decodeSample (jf (W.src / rel), false);
        sd::Layer l; l.sample.absPath = juce::String (W.abs (rel)); l.sample.fileHash = d.fileHash; l.sample.pcmDigest = d.fp.digest; return l;
    };
    sd::Kit k1; for (auto& p : k1.pads) p.used = false;
    for (int p = 0; p < 4; ++p) { k1.pads[(size_t) p].used = true; k1.pads[(size_t) p].notes = { { 36 + p, 0 } }; k1.pads[(size_t) p].layers = { layerOf ("s" + std::to_string (p) + ".wav") }; }
    k1.pads[4].used = true; k1.pads[4].layers = { layerOf ("s0.wav") };       // the same audio twice: counted once

    audition::Cache cache;
    kit::KitPreview kp (cache);
    auto L1 = kit::loadPreview (*W.pool, W.reg, k1, {}, kp.budget());
    CHECK (L1.issues.empty()); CHECK (L1.loaded == 4); CHECK (L1.byDigest.size() == 4);
    std::size_t exact = 0; for (auto& [d, s] : L1.byDigest) exact += s->bytes();
    CHECK (L1.bytes == exact);
    const auto bytes1 = L1.bytes;
    std::string err;
    CHECK (kp.publish (k1, std::move (L1), err));
    CHECK (kp.pinnedBytes() == bytes1);
    CHECK (cache.budget() + kp.pinnedBytes() == kit::kAuditionTotalBytes);   // audition cache + preview <= 256 MB

    // swap: pads 2..3 keep their audio, two new samples -> only the delta is decoded; the peak stays within the budget
    sd::Kit k2 = k1;
    k2.pads[0].layers = { layerOf ("s4.wav") }; k2.pads[1].layers = { layerOf ("s5.wav") }; k2.pads[4].used = false;
    auto L2 = kit::loadPreview (*W.pool, W.reg, k2, kp.current(), kp.budget());
    sldt::note ("swap", "loaded " + std::to_string (L2.loaded) + " reused " + std::to_string (L2.reused) + " peak " + std::to_string (L2.peakBytes));
    CHECK (L2.loaded == 2); CHECK (L2.reused == 2);
    CHECK (L2.peakBytes <= kp.budget());
    CHECK (kp.publish (k2, std::move (L2), err));

    // a budget that holds only part of the kit: the rest is "not loaded (preview budget)", never truncated
    const std::size_t small = bytes1 / 2;
    auto L3 = kit::loadPreview (*W.pool, W.reg, k1, {}, small);
    int notLoaded = 0; for (auto& i : L3.issues) if (i.code == "not_loaded" && i.detail == "not loaded (preview budget)") ++notLoaded;
    sldt::note ("small_budget", std::to_string (L3.loaded) + " loaded, " + std::to_string (notLoaded) + " not loaded");
    CHECK (notLoaded > 0); CHECK (L3.bytes <= small); CHECK (L3.loaded + L3.notLoaded >= 4);
    for (auto& row : L3.samples) for (auto& s : row) if (s) CHECK (s->frames > 0 && (std::int64_t) s->chan[0].size() == s->frames + 2 * sd::SampleData::kPad);
    kp.unload();
    // the previous kit's samples count until the engine has let go of them (review B2-01): tick() releases them
    CHECK (cache.budget() + kp.retiredBytes() == kit::kAuditionTotalBytes);
    kp.tick();
    sldt::note ("retired_after_tick", std::to_string (kp.retiredBytes()));
    CHECK (cache.budget() + kp.retiredBytes() == kit::kAuditionTotalBytes);
}

TEST (L0cPreview, AllSeventeenOutputsAreSummedToTheDevicePairAndMatchTheCoreRender)
{
    World W ("l0c-prev4");
    const double r = 48000;
    sldj::writeAudio (jf (W.src / "x.wav"), { sldj::noise (6000, 31) }, r, 24);
    sldj::writeAudio (jf (W.src / "y.wav"), { sldj::noise (6000, 32), sldj::noise (6000, 33) }, r, 24);
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    auto lay = [&] (const char* rel) { const auto d = sd::decodeSample (jf (W.src / rel), false); sd::Layer l; l.sample.absPath = juce::String (W.abs (rel)); l.sample.fileHash = d.fileHash; l.sample.pcmDigest = d.fp.digest; return l; };
    k.pads[0].used = true; k.pads[0].notes = { { 36, 0 } }; k.pads[0].layers = { lay ("x.wav") };
    k.pads[1].used = true; k.pads[1].notes = { { 38, 0 } }; k.pads[1].layers = { lay ("y.wav") }; k.pads[1].output = 3;   // an aux output
    audition::Cache cache; kit::KitPreview kp (cache);
    std::string err;
    CHECK (kp.prepare (r, 256, err));
    CHECK (kp.publish (k, kit::loadPreview (*W.pool, W.reg, k, {}, kp.budget()), err));
    // reference: the core render (same engine, same kit), every output summed
    sldj::RenderSpec spec; spec.rate = r; spec.block = 256; spec.frames = 256 * 40;
    spec.events = { { 0, 36, 110 }, { 0, 38, 90 } };
    sldj::Outputs ref; CHECK (sldj::renderCore (k, spec, ref, err));
    const auto dm = sldj::downmix (ref);
    kp.noteOn (36, 110); kp.noteOn (38, 90);
    std::vector<float> L ((size_t) spec.frames, 0.0f), R = L;
    for (int pos = 0; pos < spec.frames; pos += 256) { float* o[2] = { L.data() + pos, R.data() + pos }; kp.renderAdd (o, 2, 256); }
    double maxDiff = 0, energy = 0;
    for (int i = 0; i < spec.frames; ++i) { maxDiff = std::max ({ maxDiff, (double) std::abs (L[(size_t) i] - dm[0][(size_t) i]), (double) std::abs (R[(size_t) i] - dm[1][(size_t) i]) }); energy += L[(size_t) i] * L[(size_t) i]; }
    sldt::note ("max_diff_vs_core", std::to_string (maxDiff));
    CHECK (energy > 1.0); CHECK (maxDiff < 1e-6);
    // the only clamp is at the device output, and it is counted
    float a[4] = { 0.5f, 1.5f, -2.0f, std::numeric_limits<float>::quiet_NaN() }; float* pa[1] = { a };
    CHECK (kit::clampDeviceOutput (pa, 1, 4) == 3); CHECK (a[1] == 1.0f && a[2] == -1.0f && a[3] == 0.0f && a[0] == 0.5f);
}
