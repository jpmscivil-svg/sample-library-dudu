#include "sd/Render.h"
#include "sd/Presets.h"
#include <cmath>

namespace sd
{
RenderPadResult renderPad (const Kit& kit, int pad, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples,
                           const RenderPadOptions& opt, std::vector<float>& left, std::vector<float>& right)
{
    RenderPadResult r;
    left.clear(); right.clear();
    if (pad < 0 || pad >= kV1Pads || pad >= (int) kit.pads.size()) { r.error = "no such pad"; return r; }
    if (! kit.pads[(size_t) pad].used || kit.pads[(size_t) pad].layers.empty()) { r.error = "pad has no samples"; return r; }
    if (opt.sampleRate < 8000 || opt.sampleRate > 384000) { r.error = "unsupported sample rate"; return r; }

    // The pad alone, straight to the main output; everything after the pad (buses, master chain, master level) is left out.
    Kit k = kit;
    for (int i = 0; i < (int) k.pads.size(); ++i) if (i != pad) k.pads[(size_t) i].used = false;
    auto& p = k.pads[(size_t) pad];
    p.bus = -1; p.output = 0; p.mute = false; p.solo = false; p.chokeGroup = 0;
    k.masterFx.clear(); k.masterDb = 0;

    bool anyAudio = false; double longest = 0;
    if ((size_t) pad < samples.size())
        for (auto& d : samples[(size_t) pad])
            if (d != nullptr && d->frames > 0) { anyAudio = true; longest = std::max (longest, (double) d->frames / d->rate); }
    if (! anyAudio) { r.error = "pad samples are not loaded (missing or changed)"; return r; }

    EngineConfig cfg; cfg.ideal = true;   // offline: no tracker budget
    Engine e (cfg);
    OwnedParams prm;
    for (int i = 0; i < kV1Pads && i < (int) k.pads.size(); ++i)
    {
        const auto& q = k.pads[(size_t) i];
        prm.pad[(size_t) i].level = (float) q.levelDb; prm.pad[(size_t) i].pan = (float) q.pan; prm.pad[(size_t) i].tune = (float) q.tuneSemis;
        prm.pad[(size_t) i].cutoff = (float) q.filter.cutoffHz;
    }
    for (int m = 0; m < kNumMacros && m < (int) k.macros.size(); ++m) prm.macro[(size_t) m] = (float) k.macros[(size_t) m].value;
    e.setParams (prm.ptrs());
    constexpr int kBlock = 256;
    e.prepare (opt.sampleRate, kBlock);
    e.setOffline (true);
    if (! e.publish (buildSnapshot (k, samples))) { r.error = "internal: snapshot refused"; return r; }

    std::vector<std::vector<float>> bl ((size_t) kNumOutputs, std::vector<float> (kBlock)), br ((size_t) kNumOutputs, std::vector<float> (kBlock));
    std::array<float*, kNumOutputs> pl {}, pr {};
    for (int o = 0; o < kNumOutputs; ++o) { pl[(size_t) o] = bl[(size_t) o].data(); pr[(size_t) o] = br[(size_t) o].data(); }
    juce::MidiBuffer none; Transport t;
    const auto maxFrames = (juce::int64) std::ceil (opt.maxSeconds * opt.sampleRate);
    const auto releaseAt = p.playMode == PlayMode::OneShot ? (juce::int64) -1 : (juce::int64) std::ceil (longest * opt.sampleRate);
    const float thr = (float) std::pow (10.0, opt.tailDb / 20.0);
    const juce::int64 quietNeeded = (juce::int64) (0.1 * opt.sampleRate);
    juce::int64 quiet = 0, done = 0;
    e.audition (pad, juce::jlimit (1, 127, opt.velocity));
    bool released = false;
    while (done < maxFrames)
    {
        if (! released && releaseAt >= 0 && done >= releaseAt) { e.audition (pad, 0); released = true; }
        const int n = (int) std::min<juce::int64> (kBlock, maxFrames - done);
        e.process (pl.data(), pr.data(), n, none, t);
        float blockPeak = 0;
        for (int i = 0; i < n; ++i)
        {
            left.push_back (bl[0][(size_t) i]); right.push_back (br[0][(size_t) i]);
            blockPeak = std::max (blockPeak, std::max (std::abs (bl[0][(size_t) i]), std::abs (br[0][(size_t) i])));
        }
        r.peak = std::max (r.peak, blockPeak);
        done += n;
        const bool silentNow = blockPeak < thr && e.activeVoices() == 0 && (releaseAt < 0 || released);
        quiet = silentNow ? quiet + n : 0;
        if (done > quietNeeded && quiet >= quietNeeded) break;
    }
    r.hitLengthLimit = done >= maxFrames;
    if (! std::isfinite (r.peak)) { r.error = "render produced non-finite audio"; return r; }
    // drop the trailing silence beyond 10 ms (the check window), keep the rest
    juce::int64 end = (juce::int64) left.size();
    while (end > 0 && std::abs (left[(size_t) end - 1]) < thr && std::abs (right[(size_t) end - 1]) < thr) --end;
    end = std::min<juce::int64> ((juce::int64) left.size(), end + (juce::int64) (0.01 * opt.sampleRate));
    left.resize ((size_t) end); right.resize ((size_t) end);
    r.frames = end;
    if (r.peak <= 0) { r.error = "render is silent (check velocity range, mute and level)"; return r; }
    r.ok = true;
    return r;
}

RenderPadResult renderPadToNewFile (const Kit& kit, int pad, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples,
                                    const juce::File& target, const RenderPadOptions& opt)
{
    RenderPadResult r;
    if (target.exists()) { r.error = "a file with this name exists - Sampler Dudu never overwrites files: " + target.getFileName(); return r; }
    if (opt.bitsPerSample != 16 && opt.bitsPerSample != 24 && opt.bitsPerSample != 32) { r.error = "bit depth must be 16, 24 or 32"; return r; }
    std::vector<float> l, rr;
    r = renderPad (kit, pad, samples, opt, l, rr);
    if (! r.ok) return r;
    if (! target.getParentDirectory().createDirectory()) { r.ok = false; r.error = "cannot create the folder"; return r; }
    juce::TemporaryFile tmp (target);
    {
        std::unique_ptr<juce::OutputStream> os (tmp.getFile().createOutputStream().release());
        if (os == nullptr) { r.ok = false; r.error = "cannot write " + tmp.getFile().getFullPathName(); return r; }
        juce::WavAudioFormat wav;
        auto o = juce::AudioFormatWriterOptions().withSampleRate (opt.sampleRate).withNumChannels (2).withBitsPerSample (opt.bitsPerSample)
                     .withSampleFormat (opt.bitsPerSample == 32 ? juce::AudioFormatWriterOptions::SampleFormat::floatingPoint
                                                                : juce::AudioFormatWriterOptions::SampleFormat::integral);
        auto w = wav.createWriterFor (os, o);
        if (w == nullptr) { r.ok = false; r.error = "WAV writer refused the format"; return r; }
        const float* ch[2] = { l.data(), rr.data() };
        if (! w->writeFromFloatArrays (ch, 2, (int) l.size())) { r.ok = false; r.error = "write failed (disk full?)"; return r; }
    }
    {   // CLAUDE-V021-02: buffered writes can fail at the final flush – the file must hold every frame before it is published
        std::unique_ptr<juce::AudioFormatReader> rd (juce::WavAudioFormat().createReaderFor (tmp.getFile().createInputStream().release(), true));
        const juce::int64 dataBytes = (juce::int64) l.size() * 2 * (opt.bitsPerSample / 8);
        if (rd == nullptr || rd->lengthInSamples != (juce::int64) l.size() || tmp.getFile().getSize() < dataBytes)
        { r.ok = false; r.error = "the rendered file is incomplete (disk full?) - nothing was written"; return r; }
    }
    // GPT-BETA-10: published with an atomic no-replace move – if another instance or program created the target
    // meanwhile, this render fails and nothing is overwritten
    if (! moveFileNoReplace (tmp.getFile(), target))
    { r.ok = false; r.error = target.exists() ? "a file with this name appeared during the render - not overwritten" : "could not move the render into place"; return r; }
    return r;
}
} // namespace sd
