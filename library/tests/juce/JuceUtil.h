// JUCE-side test utilities: synthetic sources, the library's offline render through the pinned core engine, the
// pinned VST3 binary host (Windows), and per-output comparison (N01 §7 metric).
#pragma once
#include "sd/Audio.h"
#include "sd/Engine.h"
#include "sd/Kit.h"
#include <string>
#include <vector>
#if SLD_VST3_HOST
 #include <juce_audio_processors/juce_audio_processors.h>
#endif

namespace sldj
{
juce::File writeAudio (const juce::File& f, const std::vector<std::vector<float>>& ch, double rate, int bits, const juce::String& format = "wav");
std::vector<float> noise (int frames, unsigned seed, float amp = 0.5f, double decaySec = 0.15, double rate = 48000);
std::vector<float> sine (int frames, double freq, double rate, float amp = 0.5f);
std::vector<std::uint8_t> wavBytes (const std::vector<float>& l, const std::vector<float>& r, double rate, int bits);

struct Ev { int pos, note, vel; };
struct RenderSpec
{
    double rate = 48000; int block = 512; bool jitter = false; int frames = 48000;
    std::vector<Ev> events;
};
std::vector<int> blockPlan (const RenderSpec& s);
using Outputs = std::vector<std::vector<float>>;   // 2 * kNumOutputs channels (L0 R0 L1 R1 ...)

// The library's render path: pinned core engine, parameters taken from the kit exactly as the VST does (kitToParams).
bool renderCore (const sd::Kit& kit, const RenderSpec& spec, Outputs& out, std::string& error);
// Same summing code for both sides of T-L04b.
Outputs downmix (const Outputs& o);

// N09 SLD-G1a-013: any non-finite sample in either render fails the comparison (it can never hide behind std::max).
struct Cmp
{
    double peakDb = -600, rmsDb = -600; int worstChannel = -1; bool sameShape = false; double refPeakDb = -600;
    std::uint64_t nonFiniteRef = 0, nonFiniteTest = 0;
    bool finite() const { return nonFiniteRef == 0 && nonFiniteTest == 0; }
    bool within (double thresholdDb) const { return sameShape && finite() && peakDb <= thresholdDb; }
};
// Peak of the last `frames` samples over all channels (tail check), +inf if any sample there is non-finite.
double tailPeakDb (const Outputs& o, size_t frames);
Cmp compare (const Outputs& ref, const Outputs& test);
double toDb (double x);

// Resolves every sample of a kit loaded from an exported file (absolute path -> relative to the kit -> nothing else).
bool resolveAll (sd::Kit& kit, const juce::File& kitDir, std::string& error);

#if SLD_VST3_HOST
juce::File pinnedTestBundle();     // SLD_TEST_VST3 environment variable
std::unique_ptr<juce::AudioPluginInstance> loadVst (double rate, int block, std::string& error);
juce::MemoryBlock vstState (const sd::Kit& kit, const juce::String& tag);
bool renderVst (const sd::Kit& kit, const RenderSpec& spec, Outputs& out, std::string& error);
#endif
} // namespace sldj
