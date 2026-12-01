#include "JuceUtil.h"
#include <cmath>

namespace sldj
{
double toDb (double x) { return x <= 1e-30 ? -600.0 : 20.0 * std::log10 (x); }

juce::File writeAudio (const juce::File& f, const std::vector<std::vector<float>>& ch, double rate, int bits, const juce::String& format)
{
    f.getParentDirectory().createDirectory();
    f.deleteFile();
    std::unique_ptr<juce::AudioFormat> fmt;
    if (format == "aiff") fmt = std::make_unique<juce::AiffAudioFormat>();
    else if (format == "flac") fmt = std::make_unique<juce::FlacAudioFormat>();
    else fmt = std::make_unique<juce::WavAudioFormat>();
    juce::AudioBuffer<float> b ((int) ch.size(), (int) ch[0].size());
    for (int c = 0; c < (int) ch.size(); ++c) b.copyFrom (c, 0, ch[(size_t) c].data(), (int) ch[(size_t) c].size());
    std::unique_ptr<juce::OutputStream> os = std::make_unique<juce::FileOutputStream> (f);
    auto opts = juce::AudioFormatWriterOptions {}.withSampleRate (rate).withNumChannels ((int) ch.size()).withBitsPerSample (bits);
    if (bits == 32 && format == "wav") opts = opts.withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint);
    auto w = fmt->createWriterFor (os, opts);
    if (w) { w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples()); w.reset(); }
    return f;
}

std::vector<std::uint8_t> wavBytes (const std::vector<float>& l, const std::vector<float>& r, double rate, int bits)
{
    juce::AudioBuffer<float> b (r.empty() ? 1 : 2, (int) l.size());
    b.copyFrom (0, 0, l.data(), (int) l.size());
    if (! r.empty()) b.copyFrom (1, 0, r.data(), (int) r.size());
    juce::MemoryBlock mb;
    {
        std::unique_ptr<juce::OutputStream> os = std::make_unique<juce::MemoryOutputStream> (mb, false);
        juce::WavAudioFormat fmt;
        auto w = fmt.createWriterFor (os, juce::AudioFormatWriterOptions {}.withSampleRate (rate).withNumChannels (b.getNumChannels()).withBitsPerSample (bits));
        if (w) w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
    }
    return std::vector<std::uint8_t> ((const std::uint8_t*) mb.getData(), (const std::uint8_t*) mb.getData() + mb.getSize());
}

std::vector<float> noise (int frames, unsigned seed, float amp, double decay, double rate)
{
    std::uint64_t x = 0x9E3779B97F4A7C15ull ^ ((std::uint64_t) seed * 0xD1B54A32D192ED03ull); if (x == 0) x = 1;
    auto u = [&x] { x ^= x >> 12; x ^= x << 25; x ^= x >> 27; return (double) ((x * 0x2545F4914F6CDD1Dull) >> 11) / 9007199254740992.0; };
    std::vector<float> v ((size_t) frames);
    double e = 1.0; const double k = std::exp (-1.0 / (rate * decay));
    for (int i = 0; i < frames; ++i) { const double g = (u() + u() + u() + u()) * 0.5 - 1.0; v[(size_t) i] = (float) (amp * e * g); e *= k; }
    return v;
}

std::vector<float> sine (int frames, double freq, double rate, float amp)
{
    std::vector<float> v ((size_t) frames);
    for (int i = 0; i < frames; ++i) v[(size_t) i] = (float) (amp * std::sin (2.0 * 3.14159265358979323846 * freq * i / rate));
    return v;
}

std::vector<int> blockPlan (const RenderSpec& s)
{
    std::vector<int> plan; int pos = 0, k = 0;
    while (pos < s.frames)
    {
        int n = s.block;
        if (s.jitter) n = s.block + ((k % 3) - 1);    // b, b-1+... : 1-sample jitter around the nominal block
        n = std::max (1, std::min (n, s.frames - pos));
        plan.push_back (n); pos += n; ++k;
    }
    return plan;
}

namespace
{
void paramsFromKit (const sd::Kit& k, sd::OwnedParams& p)   // mirrors Processor::kitToParams (pinned plugin)
{
    p.masterDb.store ((float) k.masterDb);
    for (int i = 0; i < sd::kV1Pads; ++i)
    {
        const auto& pd = k.pads[(size_t) i];
        auto& pp = p.pad[(size_t) i];
        pp.level.store ((float) pd.levelDb); pp.pan.store ((float) pd.pan); pp.tune.store ((float) pd.tuneSemis);
        pp.mute.store (pd.mute ? 1.0f : 0.0f); pp.solo.store (pd.solo ? 1.0f : 0.0f); pp.cutoff.store ((float) pd.filter.cutoffHz);
    }
    for (int m = 0; m < sd::kNumMacros; ++m) p.macro[(size_t) m].store ((float) k.macros[(size_t) m].value);
}
} // namespace

bool renderCore (const sd::Kit& kit, const RenderSpec& spec, Outputs& out, std::string& error)
{
    std::vector<std::vector<std::shared_ptr<const sd::SampleData>>> samples ((size_t) sd::kMaxPads);
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        const auto& pad = kit.pads[(size_t) p];
        if (! pad.used) continue;
        for (const auto& l : pad.layers)
        {
            auto d = sd::decodeSample (juce::File (l.sample.absPath));
            if (d.status != sd::SampleStatus::Ok) { error = "decode failed: " + l.sample.absPath.toStdString() + " " + d.message.toStdString(); return false; }
            samples[(size_t) p].push_back (d.data);
        }
    }
    auto params = std::make_unique<sd::OwnedParams>();
    paramsFromKit (kit, *params);
    auto eng = std::make_unique<sd::Engine>();
    eng->setParams (params->ptrs());
    const auto plan = blockPlan (spec);
    const int maxBlock = *std::max_element (plan.begin(), plan.end());
    eng->prepare (spec.rate, std::max (maxBlock, spec.block + 1));
    eng->setOffline (true);
    eng->lifecycleReset();
    eng->publish (sd::buildSnapshot (kit, samples));
    out.assign (2 * sd::kNumOutputs, std::vector<float> ((size_t) spec.frames, 0.0f));
    std::vector<std::vector<float>> bl (sd::kNumOutputs, std::vector<float> ((size_t) maxBlock + 2)), br = bl;
    std::array<float*, sd::kNumOutputs> L {}, R {};
    for (int o = 0; o < sd::kNumOutputs; ++o) { L[(size_t) o] = bl[(size_t) o].data(); R[(size_t) o] = br[(size_t) o].data(); }
    int pos = 0;
    for (const int n : plan)
    {
        juce::MidiBuffer m;
        for (const auto& e : spec.events) if (e.pos >= pos && e.pos < pos + n) m.addEvent (e.vel > 0 ? juce::MidiMessage::noteOn (1, e.note, (juce::uint8) e.vel) : juce::MidiMessage::noteOff (1, e.note), e.pos - pos);
        sd::Transport t; t.wallClockMs = 1000.0 * pos / spec.rate;
        eng->process (L.data(), R.data(), n, m, t);
        for (int o = 0; o < sd::kNumOutputs; ++o)
        {
            std::copy (bl[(size_t) o].begin(), bl[(size_t) o].begin() + n, out[(size_t) (2 * o)].begin() + pos);
            std::copy (br[(size_t) o].begin(), br[(size_t) o].begin() + n, out[(size_t) (2 * o + 1)].begin() + pos);
        }
        pos += n;
    }
    eng->releaseResources();
    return true;
}

Outputs downmix (const Outputs& o)
{
    Outputs d (2, std::vector<float> (o.empty() ? 0 : o[0].size(), 0.0f));
    for (size_t i = 0; i < d[0].size(); ++i)
    {
        double l = 0, r = 0;
        for (size_t c = 0; c + 1 < o.size(); c += 2) { l += o[c][i]; r += o[c + 1][i]; }
        d[0][i] = (float) l; d[1][i] = (float) r;
    }
    return d;
}

Cmp compare (const Outputs& a, const Outputs& b)
{
    Cmp c;
    c.sameShape = a.size() == b.size() && ! a.empty();
    for (size_t ch = 0; c.sameShape && ch < a.size(); ++ch) c.sameShape = a[ch].size() == b[ch].size();
    if (! c.sameShape) return c;
    double worst = 0, worstRms = 0, refPeak = 0;
    for (size_t ch = 0; ch < a.size(); ++ch)
    {
        double pk = 0, e = 0;
        for (size_t i = 0; i < a[ch].size(); ++i)
        {
            const float x = a[ch][i], y = b[ch][i];
            if (! std::isfinite (x)) { ++c.nonFiniteRef; continue; }
            if (! std::isfinite (y)) { ++c.nonFiniteTest; continue; }
            const double d = (double) x - (double) y;
            pk = std::max (pk, std::abs (d)); e += d * d; refPeak = std::max (refPeak, (double) std::abs (x));
        }
        const double rms = a[ch].empty() ? 0 : std::sqrt (e / (double) a[ch].size());
        if (c.worstChannel < 0 || pk > worst) { worst = pk; c.worstChannel = (int) ch; }
        worstRms = std::max (worstRms, rms);
    }
    c.peakDb = c.finite() ? toDb (worst) : 600.0; c.rmsDb = c.finite() ? toDb (worstRms) : 600.0; c.refPeakDb = toDb (refPeak);
    return c;
}

double tailPeakDb (const Outputs& o, size_t frames)
{
    double t = 0;
    for (auto& c : o)
        for (size_t i = c.size() > frames ? c.size() - frames : 0; i < c.size(); ++i)
        {
            if (! std::isfinite (c[i])) return 600.0;
            t = std::max (t, (double) std::abs (c[i]));
        }
    return toDb (t);
}

bool resolveAll (sd::Kit& kit, const juce::File& kitDir, std::string& error)
{
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        auto& pad = kit.pads[(size_t) p];
        if (! pad.used) continue;
        for (auto& l : pad.layers)
        {
            const auto rr = sd::resolveSample (l.sample, kitDir, {});
            if (rr.status != sd::SampleStatus::Ok)
            {
                error = "pad " + std::to_string (p + 1) + ": " + sd::statusText (rr.status).toStdString() + " " + l.sample.absPath.toStdString() + " | " + l.sample.relPath.toStdString();
                return false;
            }
            l.sample.absPath = rr.file.getFullPathName();
        }
    }
    return true;
}

#if SLD_VST3_HOST
juce::File pinnedTestBundle() { return juce::File (juce::SystemStats::getEnvironmentVariable ("SLD_TEST_VST3", "")); }

std::unique_ptr<juce::AudioPluginInstance> loadVst (double rate, int block, std::string& error)
{
    static juce::ScopedJuceInitialiser_GUI gui;   // VST3 hosting needs the message manager
    juce::VST3PluginFormat fmt;
    juce::OwnedArray<juce::PluginDescription> found;
    fmt.findAllTypesForFile (found, pinnedTestBundle().getFullPathName());
    if (found.isEmpty()) { error = "no VST3 found at " + pinnedTestBundle().getFullPathName().toStdString(); return {}; }
    juce::String err;
    auto inst = fmt.createInstanceFromDescription (*found[0], rate, block, err);
    if (! inst) { error = err.toStdString(); return {}; }
    auto layout = inst->getBusesLayout();
    for (auto& b : layout.outputBuses) b = juce::AudioChannelSet::stereo();
    inst->setBusesLayout (layout);
    inst->setRateAndBufferSizeDetails (rate, block);
    inst->setNonRealtime (true);
    inst->prepareToPlay (rate, block);
    return inst;
}

juce::MemoryBlock vstState (const sd::Kit& kit, const juce::String& tag)
{
    const auto raw = sd::encodeState (kit, "sld-interop-" + tag, {});
    juce::XmlElement x ("VST3PluginState");
    x.createNewChildElement ("IComponent")->addTextElement (raw.toBase64Encoding());
    juce::MemoryBlock out; juce::AudioProcessor::copyXmlToBinary (x, out);
    return out;
}

bool renderVst (const sd::Kit& kit, const RenderSpec& spec, Outputs& out, std::string& error)
{
    const auto plan = blockPlan (spec);
    const int maxBlock = std::max (*std::max_element (plan.begin(), plan.end()), spec.block + 1);
    auto p = loadVst (spec.rate, maxBlock, error);
    if (! p) return false;
    const auto st = vstState (kit, "r");
    p->setStateInformation (st.getData(), (int) st.getSize());
    const int nch = p->getTotalNumOutputChannels();
    if (nch != 2 * sd::kNumOutputs) { error = "VST exposes " + std::to_string (nch) + " output channels"; return false; }
    out.assign ((size_t) nch, std::vector<float> ((size_t) spec.frames, 0.0f));
    juce::AudioBuffer<float> buf (nch, maxBlock);
    int pos = 0;
    for (const int n : plan)
    {
        juce::AudioBuffer<float> view (buf.getArrayOfWritePointers(), nch, n);
        view.clear();
        juce::MidiBuffer m;
        for (const auto& e : spec.events) if (e.pos >= pos && e.pos < pos + n) m.addEvent (e.vel > 0 ? juce::MidiMessage::noteOn (1, e.note, (juce::uint8) e.vel) : juce::MidiMessage::noteOff (1, e.note), e.pos - pos);
        p->processBlock (view, m);
        for (int c = 0; c < nch; ++c) std::copy (view.getReadPointer (c), view.getReadPointer (c) + n, out[(size_t) c].begin() + pos);
        pos += n;
    }
    p->releaseResources();
    return true;
}
#endif
} // namespace sldj
