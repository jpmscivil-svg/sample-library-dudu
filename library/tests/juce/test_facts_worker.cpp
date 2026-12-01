// T-FACT-1 on real files through the worker (JUCE readers, whole file streamed): WAV 8/16/24/32-int/float, AIFF, FLAC.
#include "T.h"
#include "JuceUtil.h"
#include "worker/Dispatcher.h"
#include "util/Platform.h"
#include <filesystem>

namespace fsys = std::filesystem;
namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
mj::Value facts (sld::worker::Worker& w, const fsys::path& f)
{
    mj::Value r = mj::Value::object(); r.set ("op", mj::Value::string ("facts"));
    for (auto& kv : sld::worker::sourceRefIn (f.parent_path().string(), f.filename().string()).o) r.set (kv.first, kv.second);
    const auto res = w.call (r, 0);
    if (res.kind != sld::worker::CallResult::Ok) sldt::note ("facts_error", f.filename().string() + " " + res.detail);
    return res.result;
}
std::vector<float> q16tone()
{
    std::vector<float> v (48000);
    for (int i = 0; i < 48000; ++i) v[(size_t) i] = (float) std::round (0.5 * std::sin (2 * 3.14159265358979 * 110 * i / 48000.0) * std::exp (-i / 12000.0) * 32767) / 32768.0f;
    return v;
}
} // namespace

TEST (FactsWorker, RealFilesThroughTheWorker)
{
    const auto dir = fsys::path (sldt::tempDir ("facts"));
    std::string err;
    auto w = sld::worker::Worker::spawn (SLD_PRODUCT_EXE, "scan", {}, "", err);
    CHECK (w != nullptr); if (! w) return;
    const auto q = q16tone();
    sldj::writeAudio (jf (dir / "q16in24.wav"), { q }, 48000, 24);
    sldj::writeAudio (jf (dir / "q16.wav"), { q }, 48000, 16);
    sldj::writeAudio (jf (dir / "q16float.wav"), { q }, 48000, 32);
    sldj::writeAudio (jf (dir / "q16in24.aif"), { q }, 48000, 24, "aiff");
    sldj::writeAudio (jf (dir / "q16in24.flac"), { q }, 48000, 24, "flac");
    std::vector<float> z (q.size(), 0.0f);
    sldj::writeAudio (jf (dir / "silentR.wav"), { q, z }, 48000, 24);
    sldj::writeAudio (jf (dir / "dual.wav"), { q, q }, 48000, 24);
    auto a = facts (*w, dir / "q16in24.wav");
    CHECK_EQ (a.get ("grid").s, std::string ("16-bit grid in 24-bit container")); CHECK (a.get ("stable").b);
    CHECK_EQ (facts (*w, dir / "q16.wav").get ("grid").s, std::string ("full"));
    auto fl = facts (*w, dir / "q16float.wav");
    CHECK_EQ (fl.get ("grid").s, std::string ("float")); CHECK (fl.get ("exact_on_16bit_grid").b);
    CHECK_EQ (facts (*w, dir / "q16in24.aif").get ("grid").s, std::string ("16-bit grid in 24-bit container"));
    CHECK_EQ (facts (*w, dir / "q16in24.flac").get ("grid").s, std::string ("16-bit grid in 24-bit container"));
    auto s = facts (*w, dir / "silentR.wav");
    CHECK_EQ (s.get ("silent_channels").a.size(), (size_t) 1);
    CHECK_EQ (s.get ("silent_channels").a.empty() ? -1 : s.get ("silent_channels").a[0].i, (std::int64_t) 1);
    CHECK (facts (*w, dir / "dual.wav").get ("identical_channels").b);
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-008
// The worker computes DUDU-PCM-2 on its own deny-write handle (ported algorithm). It must equal the pinned core's
// fingerprintFile() for every format/encoding the sampler plays, and long files must keep reporting progress.
TEST (FactsWorker, N09_008_PortedPcmIdEqualsTheCore)
{
    const auto dir = fsys::path (sldt::tempDir ("parity"));
    std::string err;
    auto w = sld::worker::Worker::spawn (SLD_PRODUCT_EXE, "scan", {}, "", err);
    CHECK (w != nullptr); if (! w) return;
    struct Case { std::string name; int ch; double rate; int bits; std::string fmt; };
    const std::vector<Case> cases {
        { "m8.wav", 1, 22050, 8, "wav" }, { "s16.wav", 2, 44100, 16, "wav" }, { "s24.wav", 2, 48000, 24, "wav" }, { "m32f.wav", 1, 96000, 32, "wav" },
        { "c6_24.wav", 6, 48000, 24, "wav" }, { "s16.aif", 2, 44100, 16, "aiff" }, { "m24.aif", 1, 88200, 24, "aiff" },
        { "s16.flac", 2, 44100, 16, "flac" }, { "s24.flac", 2, 96000, 24, "flac" }, { "c3_16.flac", 3, 32000, 16, "flac" } };
    int n = 0;
    for (auto& c : cases)
    {
        std::vector<std::vector<float>> chans;
        for (int k = 0; k < c.ch; ++k) chans.push_back (sldj::noise (7000, (unsigned) (13 + k), 0.6f, 0.05, c.rate));
        sldj::writeAudio (jf (dir / c.name), chans, c.rate, c.bits, c.fmt);
        const auto core = sd::fingerprintFile (jf (dir / c.name));
        mj::Value r = mj::Value::object(); r.set ("op", mj::Value::string ("fingerprint"));
        for (auto& kv : sld::worker::sourceRefIn (dir.string(), c.name).o) r.set (kv.first, kv.second);
        const auto res = w->call (r, 0);
        CHECK_EQ ((int) res.kind, (int) sld::worker::CallResult::Ok);
        CHECK_EQ (res.result.get ("status").s, std::string ("ok"));
        CHECK_EQ (res.result.get ("pcm_id").s, core.fp.digest);
        CHECK_EQ (res.result.get ("content_hash").s, core.fileHash);
        CHECK_EQ (res.result.get ("domain").s, core.fp.domain);
        if (res.result.get ("pcm_id").s != core.fp.digest) sldt::note ("mismatch_" + c.name, res.result.get ("pcm_id").s + " vs " + core.fp.digest);
        ++n;
    }
    sldt::note ("parity_cases", std::to_string (n));
    // a damaged FLAC (audio bytes flipped after the header) is "damaged" in both
    {
        auto bytes = jf (dir / "s16.flac"); juce::MemoryBlock mb; bytes.loadFileAsData (mb);
        auto* d = static_cast<char*> (mb.getData()); d[mb.getSize() - 40] ^= 0x55;
        jf (dir / "bad.flac").replaceWithData (mb.getData(), mb.getSize());
        const auto core = sd::fingerprintFile (jf (dir / "bad.flac"));
        mj::Value r = mj::Value::object(); r.set ("op", mj::Value::string ("fingerprint"));
        for (auto& kv : sld::worker::sourceRefIn (dir.string(), "bad.flac").o) r.set (kv.first, kv.second);
        const auto res = w->call (r, 0);
        sldt::note ("damaged_flac", res.result.get ("status").s + " / core " + sd::statusText (core.status).toStdString());
        CHECK (res.result.get ("status").s != "ok");
    }
    // a long valid file keeps reporting progress: a short stall limit does not kill it
    {
        sld::worker::WorkerLimits lim; lim.stallMs = 400;
        auto w2 = sld::worker::Worker::spawn (SLD_PRODUCT_EXE, "scan", lim, "", err);
        CHECK (w2 != nullptr); if (! w2) return;
        sldj::writeAudio (jf (dir / "long.wav"), { sldj::noise (96000 * 90, 3, 0.5f, 30.0, 96000), sldj::noise (96000 * 90, 4, 0.5f, 30.0, 96000) }, 96000, 24);
        mj::Value r = mj::Value::object(); r.set ("op", mj::Value::string ("fingerprint"));
        for (auto& kv : sld::worker::sourceRefIn (dir.string(), "long.wav").o) r.set (kv.first, kv.second);
        const auto t0 = sld::plat::nowMs();
        const auto res = w2->call (r, 0);
        sldt::note ("long_file", std::string (sld::worker::kindName (res.kind)) + " in " + std::to_string (sld::plat::nowMs() - t0) + " ms");
        CHECK_EQ ((int) res.kind, (int) sld::worker::CallResult::Ok);
        CHECK_EQ (res.result.get ("pcm_id").s, sd::fingerprintFile (jf (dir / "long.wav")).fp.digest);
    }
}
