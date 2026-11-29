#include "sd/Interp.h"
#include <algorithm>
#include <cmath>

namespace sd
{
namespace
{
double besselI0 (double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 60; ++k) { term *= (x / (2.0 * k)) * (x / (2.0 * k)); sum += term; if (term < 1e-18 * sum) break; }
    return sum;
}
} // namespace

int SincBank::bandFor (double r) noexcept
{
    if (r <= 1.0 + 1e-12) return 0;
    const int k = (int) std::ceil (8.0 * std::log2 (r) - 1e-9);
    return std::clamp (k, 1, kBands - 1);
}

SincBank::SincBank()
{
    const double pi = 3.14159265358979323846;
    for (int b = 0; b < kBands; ++b)
    {
        auto& bd = bands[(size_t) b];
        bd.rMin = b == 0 ? 0.0 : std::pow (2.0, (b - 1) / 8.0);
        bd.rMax = b == 0 ? 1.0 : std::pow (2.0, b / 8.0);
        bd.passEdge = b == 0 ? 0.40 : 0.40 / bd.rMin;
        bd.stopEdge = b == 0 ? 0.55 : 0.60 / bd.rMax;
        const double dw = 2.0 * pi * (bd.stopEdge - bd.passEdge);
        bd.beta = 0.1102 * (kStopDb - 8.7);
        int taps = (int) std::ceil ((kStopDb - 8.0) / (2.285 * dw)) + 1;
        taps = std::min (kMaxTaps, ((taps + 7) / 8) * 8);
        bd.taps = taps;
        const double fc = 0.5 * (bd.passEdge + bd.stopEdge);   // cycles per source sample
        const int half = taps / 2;
        const double i0b = besselI0 (bd.beta);
        bd.table.assign ((size_t) (kPhases + 1) * (size_t) taps, 0.0f);
        std::vector<double> row ((size_t) taps);
        for (int p = 0; p <= kPhases; ++p)
        {
            const double frac = (double) p / kPhases;
            double sum = 0.0;
            for (int t = 0; t < taps; ++t)
            {
                const double x = (double) (t - (half - 1)) - frac;   // distance from the read position, in source samples
                const double arg = 2.0 * pi * fc * x;
                const double sinc = std::abs (x) < 1e-12 ? 1.0 : std::sin (arg) / arg;
                const double u = x / (double) half;                    // window spans ±half samples
                const double w = std::abs (u) >= 1.0 ? 0.0 : besselI0 (bd.beta * std::sqrt (1.0 - u * u)) / i0b;
                row[(size_t) t] = sinc * w;
                sum += row[(size_t) t];
            }
            for (int t = 0; t < taps; ++t) bd.table[(size_t) p * (size_t) taps + (size_t) t] = (float) (row[(size_t) t] / sum);   // unity DC gain
        }
    }
}

const SincBank& SincBank::get() { static SincBank b; return b; }
} // namespace sd
