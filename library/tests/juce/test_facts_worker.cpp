// T-FACT-1 on real files through the worker (JUCE readers, whole file streamed): WAV 8/16/24/32-int/float, AIFF, FLAC.
#include "T.h"
#include "JuceUtil.h"
#include "worker/WorkerHost.h"
#include <filesystem>

namespace fsys = std::filesystem;
namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
mj::Value facts (sld::worker::Worker& w, const fsys::path& f)
{
    mj::Value r = mj::Value::object(); r.set ("op", mj::Value::string ("facts")); r.set ("path", mj::Value::string (jf (f).getFullPathName().toStdString()));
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
