#pragma once
// WS-F "render pad to a new file" (13 / 09 M3): plays one hit of a pad through the real engine offline (layers, voice
// filter, pitch envelope, pad level/pan/tune, the pad's own processing chain) and writes the result to a NEW file.
// Bus and master processing are not included (the render is the pad, as it enters its bus). Existing files are never
// overwritten: the call fails if the target exists. The source samples are only read.
#include "sd/Engine.h"

namespace sd
{
struct RenderPadOptions
{
    int velocity = 100;            // 1..127
    double sampleRate = 48000;     // output rate (the engine resamples as in playback)
    int bitsPerSample = 24;        // 16 / 24 / 32 (32 = float)
    double maxSeconds = 30;        // hard length limit
    double tailDb = -90;           // stop after 100 ms below this, once no voice is playing
};

struct RenderPadResult
{
    bool ok = false;
    juce::String error;
    juce::int64 frames = 0;
    float peak = 0;
    bool hitLengthLimit = false;
};

// Renders into memory (L, R) – used by the file writer and by tests.
RenderPadResult renderPad (const Kit& kit, int pad, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples,
                           const RenderPadOptions& opt, std::vector<float>& left, std::vector<float>& right);
// Renders and writes a WAV to `target` (temporary file + rename). Fails, writing nothing, if `target` exists.
RenderPadResult renderPadToNewFile (const Kit& kit, int pad, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples,
                                    const juce::File& target, const RenderPadOptions& opt = {});
} // namespace sd
