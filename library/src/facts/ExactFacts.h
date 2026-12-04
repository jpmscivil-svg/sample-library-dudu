// Exact facts (N01 §8 R1 "measured flags"; SLD-G0b-017; G0-ter correction: STREAMING bit-grid + edge cases).
// One pass over the whole file in blocks, bounded memory, no history claims:
//  - PCM grid used: lowest set bit over every sample of every channel (OR of all samples) -> "N-bit grid in M-bit
//    container"; all-zero audio is "digital silence", never "0 bits"
//  - float files: grid not applicable; "exactly on a 16/24-bit grid" facts; non-finite samples counted; samples beyond
//    full scale counted (float range)
//  - silent channels (0-based indices), identical channels (exact), inverted copy (exact L == -R)
//  - flat-top runs per channel: runs >= 3 equal samples at the channel's own extreme (same sign, non-zero); a channel
//    whose max equals its min (a constant plateau) is counted once, not twice; "at full scale" is a separate fact
//  - peak per channel, leading digital silence (frames)
// Nothing here is called "clipped", "upsampled" or "fake": causes are unknown.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sld::facts
{
struct Result
{
    int channels = 0, containerBits = 0; bool isFloat = false; double rate = 0;
    std::uint64_t frames = 0;
    bool digitalSilence = true;
    int gridBitsUsed = 0;                 // int containers: bits actually used (0 when digital silence)
    std::string grid;                     // "full" | "N-bit grid in M-bit container" | "digital silence" | "float" | "empty"
    bool exactOn16BitGrid = false, exactOn24BitGrid = false;   // float containers only: every sample is a VALID signed
                                                               // 16/24-bit PCM value (so +1.0 is not on either grid)
    std::uint64_t nonFinite = 0, overFullScale = 0;            // float containers only
    std::vector<int> silentChannels;      // every sample exactly zero (and finite)
    std::vector<int> invalidChannels;     // contain NaN/Inf: never "silent", never part of an identity claim
    std::vector<std::uint64_t> nonFinitePerChannel;
    bool identicalChannels = false;       // >= 2 channels and ALL channels sample-identical (finite only)
    bool invertedCopy = false;            // exactly 2 channels, R == -L, not silent
    bool identityUndetermined = false;    // non-finite samples present: identity facts are not claimed
    std::vector<std::uint64_t> flatTopRuns;
    std::vector<bool> atFullScale;
    std::vector<double> peak;             // linear, 1.0 = full scale (negative full scale of an int container = 1.0)
    std::vector<double> rms;              // L0c facts v2: linear RMS per channel over finite samples, same scale as peak
    std::uint64_t leadingSilenceFrames = 0;
};

class Accumulator
{
public:
    Accumulator (int channels, int containerBits, bool isFloat, double rate);
    // Native integer samples (right-justified, sign-extended), planar: ch[c][i], n frames.
    void addInt (const std::int32_t* const* ch, int n);
    void addFloat (const float* const* ch, int n);
    Result finish();
    std::uint64_t framesSeen() const { return frames_; }
private:
    struct Chan
    {
        double max = 0, min = 0; bool any = false, anyNonZero = false;
        double runVal = 0; std::uint64_t runLen = 0;      // current run of equal values
        std::uint64_t runsAtMax = 0, runsAtMin = 0;
        double peak = 0, sumSq = 0;
        std::uint64_t nonFinite = 0, finite = 0;
    };
    void sample (Chan& c, double v);
    void closeRun (Chan& c);
    int nch_, bits_; bool float_; double rate_;
    std::uint64_t frames_ = 0, leading_ = 0; bool stillLeading_ = true;
    std::uint32_t orAll_ = 0;
    bool on16_ = true, on24_ = true, identical_ = true, inverted_ = true;
    std::uint64_t nonFinite_ = 0, over_ = 0;
    std::vector<Chan> c_;
};
} // namespace sld::facts
