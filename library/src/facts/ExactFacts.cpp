#include "ExactFacts.h"
#include <cmath>

namespace sld::facts
{
Accumulator::Accumulator (int channels, int bits, bool isFloat, double rate)
    : nch_ (channels), bits_ (bits), float_ (isFloat), rate_ (rate), c_ ((size_t) (channels > 0 ? channels : 0)) {}

// Flat-top runs are counted at the channel's running extreme: when a new extreme appears, the count for that side
// restarts (earlier runs were below the final extreme). A run ends when a different value arrives or at the end.
void Accumulator::closeRun (Chan& c)
{
    if (c.runLen >= 3 && c.runVal != 0)
    {
        if (c.runVal == c.max && c.runVal > 0) ++c.runsAtMax;
        if (c.runVal == c.min && c.runVal < 0) ++c.runsAtMin;
    }
    c.runLen = 0;
}

void Accumulator::sample (Chan& c, double v)
{
    if (! c.any) { c.any = true; c.max = c.min = v; }
    if (v > c.max) { c.max = v; c.runsAtMax = 0; }
    if (v < c.min) { c.min = v; c.runsAtMin = 0; }
    if (v != 0) c.anyNonZero = true;
    c.peak = std::max (c.peak, std::abs (v));
    c.sumSq += v * v; ++c.finite;
    if (c.runLen > 0 && v == c.runVal) ++c.runLen;
    else { closeRun (c); c.runVal = v; c.runLen = 1; }
}

void Accumulator::addInt (const std::int32_t* const* ch, int n)
{
    for (int i = 0; i < n; ++i)
    {
        bool allZero = true;
        for (int k = 0; k < nch_; ++k)
        {
            const std::int32_t x = ch[k][i];
            orAll_ |= (std::uint32_t) x;                     // lowest set bit of x == lowest set bit of |x|
            allZero &= x == 0;
            sample (c_[(size_t) k], (double) x);
        }
        if (nch_ >= 2)
        {
            for (int k = 1; k < nch_ && identical_; ++k) identical_ &= ch[k][i] == ch[0][i];
            if (nch_ == 2) inverted_ &= (std::int64_t) ch[0][i] == -(std::int64_t) ch[1][i];
        }
        if (stillLeading_) { if (allZero) ++leading_; else stillLeading_ = false; }
    }
    frames_ += (std::uint64_t) n;
}

void Accumulator::addFloat (const float* const* ch, int n)
{
    for (int i = 0; i < n; ++i)
    {
        bool allZero = true;
        for (int k = 0; k < nch_; ++k)
        {
            const float f = ch[k][i];
            if (! std::isfinite (f)) { ++nonFinite_; ++c_[(size_t) k].nonFinite; on16_ = on24_ = false; allZero = false; continue; }
            const double x = (double) f;
            if (std::abs (x) > 1.0) ++over_;
            if (on16_) { const double q = x * 32768.0; on16_ = q == std::round (q) && q >= -32768.0 && q <= 32767.0; }
            if (on24_) { const double q = x * 8388608.0; on24_ = q == std::round (q) && q >= -8388608.0 && q <= 8388607.0; }
            allZero &= x == 0;
            sample (c_[(size_t) k], x);
        }
        if (nch_ >= 2)
        {
            for (int k = 1; k < nch_ && identical_; ++k) identical_ &= ch[k][i] == ch[0][i];   // NaN != NaN: never identical
            if (nch_ == 2) inverted_ &= ch[0][i] == -ch[1][i];
        }
        if (stillLeading_) { if (allZero) ++leading_; else stillLeading_ = false; }
    }
    frames_ += (std::uint64_t) n;
}

Result Accumulator::finish()
{
    Result r;
    r.channels = nch_; r.containerBits = bits_; r.isFloat = float_; r.rate = rate_; r.frames = frames_;
    r.leadingSilenceFrames = leading_;
    bool anyNonZero = false;
    for (auto& c : c_) anyNonZero |= c.anyNonZero;
    r.digitalSilence = frames_ > 0 && ! anyNonZero && nonFinite_ == 0;
    if (frames_ == 0 || nch_ < 1) { r.grid = "empty"; return r; }
    if (float_)
    {
        r.grid = r.digitalSilence ? "digital silence" : "float";
        r.exactOn16BitGrid = on16_ && ! r.digitalSilence; r.exactOn24BitGrid = on24_ && ! r.digitalSilence;
        r.nonFinite = nonFinite_; r.overFullScale = over_;
    }
    else if (r.digitalSilence) { r.grid = "digital silence"; r.gridBitsUsed = 0; }
    else
    {
        int low = 0; while (low < 32 && ! (orAll_ & (1u << low))) ++low;
        r.gridBitsUsed = bits_ - low;
        r.grid = low == 0 ? "full" : std::to_string (bits_ - low) + "-bit grid in " + std::to_string (bits_) + "-bit container";
    }
    const double fsPos = float_ ? 1.0 : (double) ((1ll << (bits_ - 1)) - 1), fsNeg = float_ ? -1.0 : -(double) (1ll << (bits_ - 1));
    const double scale = float_ ? 1.0 : (double) (1ll << (bits_ - 1));
    for (int k = 0; k < nch_; ++k)
    {
        auto& c = c_[(size_t) k];
        closeRun (c);
        r.nonFinitePerChannel.push_back (c.nonFinite);
        if (c.nonFinite > 0) r.invalidChannels.push_back (k);
        else if (! c.anyNonZero) r.silentChannels.push_back (k);
        // a constant non-zero plateau has max == min: its runs are the same runs, counted once
        const std::uint64_t runs = c.anyNonZero ? (c.max == c.min ? std::max (c.runsAtMax, c.runsAtMin) : c.runsAtMax + c.runsAtMin) : 0;
        r.flatTopRuns.push_back (runs);
        r.atFullScale.push_back (c.anyNonZero && (c.max >= fsPos || c.min <= fsNeg));
        r.peak.push_back (c.peak / scale);
        r.rms.push_back (c.finite ? std::sqrt (c.sumSq / (double) c.finite) / scale : 0.0);
    }
    r.identityUndetermined = nonFinite_ > 0;
    if (nch_ >= 2 && ! r.identityUndetermined)
    {
        r.identicalChannels = identical_;
        r.invertedCopy = nch_ == 2 && inverted_ && c_[0].anyNonZero && ! identical_;
    }
    return r;
}
} // namespace sld::facts
