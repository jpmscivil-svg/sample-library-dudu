// T-FACT-1 (the 18 E-L05c cases, ported) + the G0-ter edge cases: streaming / block invariance of the bit grid,
// non-finite samples, float range, constant plateaus, silent-channel indexing, exact flat-top counts, leading silence.
#include "T.h"
#include "facts/ExactFacts.h"
#include <cmath>
#include <limits>
#include <random>
#include <vector>
#include <algorithm>
#ifndef M_PI
 #define M_PI 3.14159265358979323846
#endif

using namespace sld::facts;

namespace
{
using I = std::vector<std::int32_t>;
using F = std::vector<float>;
constexpr int SR = 48000;

std::vector<double> tone()
{
    std::vector<double> t (SR);
    for (int i = 0; i < SR; ++i) { const double s = (double) i / SR; t[(size_t) i] = 0.5 * std::sin (2 * M_PI * 110 * s) * std::exp (-s * 4); }
    return t;
}
I quant (const std::vector<double>& x, int bits, double gain = 1.0)
{
    const double full = (double) (1ll << (bits - 1));
    I v (x.size());
    for (size_t i = 0; i < x.size(); ++i) v[i] = (std::int32_t) std::llround (std::clamp (x[i] * gain * full, -full, full - 1));
    return v;
}
I q16in (int bits)   // a 16-bit signal stored in a wider container (low bits zero)
{
    auto v = quant (tone(), 16);
    for (auto& s : v) s = (std::int32_t) ((std::int64_t) s * (1ll << (bits - 16)));
    return v;
}
Result runInt (const std::vector<I>& ch, int bits, int block = 4096)
{
    Accumulator a ((int) ch.size(), bits, false, SR);
    const size_t n = ch[0].size();
    for (size_t pos = 0; pos < n; pos += (size_t) block)
    {
        const int m = (int) std::min<size_t> ((size_t) block, n - pos);
        std::vector<const std::int32_t*> p; for (auto& c : ch) p.push_back (c.data() + pos);
        a.addInt (p.data(), m);
    }
    return a.finish();
}
Result runFloat (const std::vector<F>& ch, int block = 4096)
{
    Accumulator a ((int) ch.size(), 32, true, SR);
    const size_t n = ch[0].size();
    for (size_t pos = 0; pos < n; pos += (size_t) block)
    {
        const int m = (int) std::min<size_t> ((size_t) block, n - pos);
        std::vector<const float*> p; for (auto& c : ch) p.push_back (c.data() + pos);
        a.addFloat (p.data(), m);
    }
    return a.finish();
}
F toF (const std::vector<double>& x) { F f (x.size()); for (size_t i = 0; i < x.size(); ++i) f[i] = (float) x[i]; return f; }
} // namespace

TEST (Facts, TFact1_EighteenCases)
{
    const auto t = tone();
    CHECK_EQ (runInt ({ q16in (24) }, 24).grid, std::string ("16-bit grid in 24-bit container"));
    { auto late = q16in (24); late[late.size() - 10] += 1; CHECK_EQ (runInt ({ late }, 24).grid, std::string ("full")); }
    {
        std::mt19937 rng (5); std::normal_distribution<double> nd (0, 2.0 / (1 << 23));
        auto d = t; for (auto& x : d) x += nd (rng);
        CHECK_EQ (runInt ({ quant (d, 24) }, 24).grid, std::string ("full"));
    }
    { auto r = runInt ({ quant (t, 8) }, 8); CHECK_EQ (r.grid, std::string ("full")); CHECK_EQ (r.containerBits, 8); }
    { auto r = runInt ({ quant (t, 16) }, 16); CHECK_EQ (r.grid, std::string ("full")); CHECK_EQ (r.containerBits, 16); }
    {
        auto v = quant (t, 24); for (auto& s : v) s *= 256;     // 24-bit grid in a 32-bit container
        CHECK_EQ (runInt ({ v }, 32).grid, std::string ("24-bit grid in 32-bit container"));
    }
    {
        auto q = quant (t, 16); F f (q.size()); for (size_t i = 0; i < q.size(); ++i) f[i] = (float) q[i] / 32768.0f;
        auto r = runFloat ({ f }); CHECK_EQ (r.grid, std::string ("float")); CHECK (r.exactOn16BitGrid);
    }
    { auto r = runFloat ({ toF (t) }); CHECK_EQ (r.grid, std::string ("float")); CHECK (! r.exactOn16BitGrid); }
    { auto r = runInt ({ I (SR, 0) }, 24); CHECK_EQ (r.grid, std::string ("digital silence")); CHECK (r.digitalSilence); CHECK_EQ (r.gridBitsUsed, 0); }
    const auto q = q16in (24);
    { auto r = runInt ({ q, q }, 24); CHECK (r.identicalChannels); CHECK (! r.invertedCopy); }
    { I n (q.size()); for (size_t i = 0; i < q.size(); ++i) n[i] = -q[i]; auto r = runInt ({ q, n }, 24); CHECK (! r.identicalChannels); CHECK (r.invertedCopy); }
    { I g (q.size()); for (size_t i = 0; i < q.size(); ++i) g[i] = (std::int32_t) std::llround (0.9 * q[i]); CHECK (! runInt ({ q, g }, 24).identicalChannels); }
    { I d (q.size()); for (size_t i = 1; i < q.size(); ++i) d[i] = q[i - 1]; d[0] = q.back(); CHECK (! runInt ({ q, d }, 24).identicalChannels); }
    {
        auto r = runInt ({ q, I (q.size(), 0) }, 24);
        CHECK_EQ (r.silentChannels.size(), (size_t) 1); CHECK_EQ (r.silentChannels.empty() ? -1 : r.silentChannels[0], 1); CHECK (! r.identicalChannels);
    }
    {
        std::vector<double> c (t.size()); for (size_t i = 0; i < t.size(); ++i) c[i] = std::clamp (t[i] * 3, -0.6, 0.6);
        auto r = runInt ({ quant (c, 24) }, 24);
        CHECK (! r.atFullScale[0]); CHECK (r.flatTopRuns[0] > 0);
        sldt::note ("flat_top_runs_below_full_scale", std::to_string (r.flatTopRuns[0]));
    }
    {
        std::vector<double> sq (t.size()); for (size_t i = 0; i < t.size(); ++i) sq[i] = 0.5 * (std::sin (2 * M_PI * 100 * (double) i / SR) >= 0 ? 1 : -1);
        CHECK (! runInt ({ quant (sq, 16) }, 16).atFullScale[0]);
    }
    {
        std::vector<double> alt (t.size(), 0.0); const double v[] = { 0.99, -0.99, 0.99, -0.99, 0.99, -0.99 };
        for (int i = 0; i < 6; ++i) alt[(size_t) (1000 + i)] = v[i];
        CHECK_EQ (runInt ({ quant (alt, 24) }, 24).flatTopRuns[0], (std::uint64_t) 0);
    }
    { std::vector<double> qq (t.size()); for (size_t i = 0; i < t.size(); ++i) qq[i] = t[i] * 1e-4; CHECK (runInt ({ quant (qq, 24) }, 24).silentChannels.empty()); }
}

TEST (Facts, StreamingIsBlockInvariant)
{
    auto late = q16in (24); late[late.size() - 1] += 1;   // the very last sample decides the grid
    const auto t = tone();
    std::vector<double> c (t.size()); for (size_t i = 0; i < t.size(); ++i) c[i] = std::clamp (t[i] * 3, -0.6, 0.6);
    const auto clip = quant (c, 24);
    for (int block : { 1, 7, 64, 4095, 4096, 1 << 20 })
    {
        CHECK_EQ (runInt ({ late }, 24, block).grid, std::string ("full"));
        CHECK_EQ (runInt ({ q16in (24) }, 24, block).grid, std::string ("16-bit grid in 24-bit container"));
        CHECK_EQ (runInt ({ clip }, 24, block).flatTopRuns[0], runInt ({ clip }, 24).flatTopRuns[0]);   // runs across block edges
    }
}

TEST (Facts, EdgeCases)
{
    // non-finite samples in float files are counted, never hashed into a grid claim
    {
        F f (100, 0.25f); f[10] = std::numeric_limits<float>::quiet_NaN(); f[20] = std::numeric_limits<float>::infinity();
        auto r = runFloat ({ f });
        CHECK_EQ (r.nonFinite, (std::uint64_t) 2); CHECK (! r.exactOn16BitGrid); CHECK (! r.digitalSilence);
    }
    // float range: samples beyond full scale are counted and reach "at full scale"
    {
        F f (100, 0.0f); f[5] = 1.5f; f[6] = -2.0f; f[7] = 1.0f;
        auto r = runFloat ({ f });
        CHECK_EQ (r.overFullScale, (std::uint64_t) 2); CHECK (r.atFullScale[0]); CHECK_EQ (r.peak[0], 2.0);
    }
    // a constant non-zero plateau (DC) is ONE run, not one at max plus one at min
    {
        auto r = runInt ({ I (1000, 4096) }, 16);
        CHECK_EQ (r.flatTopRuns[0], (std::uint64_t) 1); CHECK_EQ (r.grid, std::string ("4-bit grid in 16-bit container"));
    }
    // silent-channel indexing is 0-based and per channel (middle of three)
    {
        auto q = quant (tone(), 16);
        auto r = runInt ({ q, I (q.size(), 0), q }, 16);
        CHECK_EQ (r.silentChannels.size(), (size_t) 1); CHECK_EQ (r.silentChannels.empty() ? -1 : r.silentChannels[0], 1);
    }
    // exact flat-top counts: 3 runs at the max, 2 at the min; runs of 2 do not count; runs at an extreme that is later
    // exceeded do not count
    {
        I v (200, 0);
        auto put = [&] (int at, int len, int val) { for (int i = 0; i < len; ++i) v[(size_t) (at + i)] = val; };
        put (10, 5, 900);                 // superseded later by 1000: not counted
        put (30, 3, 1000); put (50, 4, 1000); put (70, 7, 1000);
        put (90, 2, 1000);                // run of 2: not counted
        put (110, 3, -800); put (130, 3, -800);
        put (150, 2, -800);
        auto r = runInt ({ v }, 16);
        CHECK_EQ (r.flatTopRuns[0], (std::uint64_t) 5);
        CHECK (! r.atFullScale[0]);
        CHECK_EQ (r.leadingSilenceFrames, (std::uint64_t) 10);
    }
    // full scale on both sides of an int container
    {
        I v (10, 0); v[3] = -32768; auto r = runInt ({ v }, 16); CHECK (r.atFullScale[0]); CHECK_EQ (r.peak[0], 1.0);
        I w (10, 0); w[3] = 32767; CHECK (runInt ({ w }, 16).atFullScale[0]);
    }
    // all-zero stereo: digital silence, both channels silent, "identical" but never "inverted copy"
    {
        auto r = runInt ({ I (50, 0), I (50, 0) }, 24);
        CHECK (r.digitalSilence); CHECK_EQ (r.silentChannels.size(), (size_t) 2); CHECK (! r.invertedCopy); CHECK_EQ (r.leadingSilenceFrames, (std::uint64_t) 50);
    }
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-012
TEST (Facts, N09_012_ChannelIdentitySemantics)
{
    // R-012: three channels, L == R, third different -> NOT "identical channels"
    { auto r = runFloat ({ F { 1, 1 }, F { 1, 1 }, F { 0, 0 } }); CHECK (! r.identicalChannels); CHECK (! r.invertedCopy); }
    { auto r = runFloat ({ F { .5f, .25f }, F { .5f, .25f }, F { .5f, .25f } }); CHECK (r.identicalChannels); }
    // 1 channel: no identity claim at all; 64 identical channels: identical
    { auto r = runInt ({ I { 1, 2, 3 } }, 16); CHECK (! r.identicalChannels); CHECK (! r.invertedCopy); }
    { std::vector<I> ch (64, I { 5, -5, 7 }); auto r = runInt (ch, 16); CHECK (r.identicalChannels); CHECK_EQ (r.silentChannels.size(), (size_t) 0); }
    { std::vector<I> ch (64, I { 5, -5, 7 }); ch[63][2] = 8; CHECK (! runInt (ch, 16).identicalChannels); }
    // inverted copy is a two-channel fact only
    { auto r = runInt ({ I { 3, -4 }, I { -3, 4 }, I { -3, 4 } }, 16); CHECK (! r.invertedCopy); }
    { auto r = runInt ({ I { 3, -4 }, I { -3, 4 } }, 16); CHECK (r.invertedCopy); }
}

TEST (Facts, N09_012_NonFiniteIsNeverSilenceOrIdentity)
{
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    auto r = runFloat ({ F { nan, nan }, F { nan, nan } });
    CHECK (r.silentChannels.empty()); CHECK_EQ (r.invalidChannels.size(), (size_t) 2);
    CHECK (! r.identicalChannels); CHECK (r.identityUndetermined); CHECK (! r.digitalSilence);
    CHECK_EQ (r.grid, std::string ("float")); CHECK_EQ (r.nonFinite, (std::uint64_t) 4);
    auto s = runFloat ({ F { inf, 0 }, F { 0, 0 } });
    CHECK_EQ (s.invalidChannels.size(), (size_t) 1); CHECK_EQ (s.silentChannels.size(), (size_t) 1);
    CHECK_EQ (s.silentChannels.empty() ? -1 : s.silentChannels[0], 1);
    CHECK_EQ (s.nonFinitePerChannel[0], (std::uint64_t) 1);
}

TEST (Facts, N09_012_EmptySignedZeroAndFullScaleFloat)
{
    { auto r = runFloat ({ F {} }); CHECK_EQ (r.grid, std::string ("empty")); CHECK (! r.digitalSilence); CHECK_EQ (r.frames, (std::uint64_t) 0); }
    { auto r = runFloat ({ F { -0.0f, 0.0f } }); CHECK (r.digitalSilence); CHECK_EQ (r.silentChannels.size(), (size_t) 1); }
    { auto r = runFloat ({ F { -0.0f, 0.5f }, F { 0.0f, 0.5f } }); CHECK (r.identicalChannels); }
    // +1.0 is not a valid signed 16/24-bit PCM value; -1.0 is
    { auto r = runFloat ({ F { 1.0f, 0.5f } }); CHECK (! r.exactOn16BitGrid); CHECK (! r.exactOn24BitGrid); CHECK (r.atFullScale[0]); }
    { auto r = runFloat ({ F { -1.0f, 0.5f } }); CHECK (r.exactOn16BitGrid); CHECK (r.exactOn24BitGrid); }
    { auto r = runFloat ({ F { 32767.0f / 32768.0f, -0.25f } }); CHECK (r.exactOn16BitGrid); CHECK (! r.atFullScale[0]); }
}
