// Sampler Dudu – sample-rate conversion kernels (spec 13 §4.6, amended in M1 after measurement: see docs/SRC.md).
// High: polyphase Kaiser-windowed sinc, 256 phases with linear interpolation between phases, in 17 bands:
//   band 0 for read ratios r <= 1 (pitch down / upsampling): passband edge 0.40, stopband edge 0.55 (source-normalised);
//   bands 1..16 for r in (2^((k-1)/8), 2^(k/8)] up to r = 4: passband edge 0.40 / rmin, stopband edge 0.60 / rmax,
//   so content that would alias below 0.40 x the host rate is removed before it can fold back.
// Taps follow the Kaiser estimate for 80 dB stopband and grow with r (40 at r <= 1, 128 at r = 4).
// Ratios above 4 use the last band (residual aliasing; reported by the SRC test, see docs/SRC.md).
// Draft: 4-point cubic Hermite (no anti-aliasing). Exact unity ratio on integer positions is a plain copy.
#pragma once
#include <array>
#include <vector>

namespace sd
{
class SincBank
{
public:
    static constexpr int kPhases = 256;
    static constexpr int kBands = 17;
    static constexpr double kStopDb = 90.0;
    static constexpr int kMaxTaps = 192;

    struct Band { double rMin, rMax, passEdge, stopEdge, beta; int taps; std::vector<float> table; };   // (kPhases+1) rows × taps

    static const SincBank& get();
    static int bandFor (double ratio) noexcept;
    const Band& band (int b) const noexcept { return bands[(size_t) b]; }

private:
    SincBank();
    std::array<Band, kBands> bands;
};
} // namespace sd
