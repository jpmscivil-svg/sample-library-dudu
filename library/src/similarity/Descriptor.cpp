// L0d D1 descriptor v1 - see Descriptor.h.
#include "similarity/Descriptor.h"
#include "util/Base64.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <numeric>

namespace sld::similarity
{
namespace
{
constexpr int kN = 2048, kHop = 1024, kBands = 24;
constexpr double kPi = 3.14159265358979323846;

void fft (std::vector<std::complex<double>>& a)
{
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i)
    {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap (a[i], a[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2.0 * kPi / (double) len;
        for (std::size_t i = 0; i < n; i += len)
            for (std::size_t k = 0; k < len / 2; ++k)
            {
                const std::complex<double> w (std::cos (ang * (double) k), std::sin (ang * (double) k));
                const auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v; a[i + k + len / 2] = u - v;
            }
    }
}
constexpr double kZClip = 8.0;   // B4-05
constexpr int kMinVarying = 2;   // B5-02 / B6-02: rows that must differ before a mostly constant dimension counts (one row never switches it on)
float fin (double x) { return std::isfinite (x) ? (float) std::clamp (x, -(double) kMaxAbsValue, (double) kMaxAbsValue) : 0.0f; }
} // namespace

int aspectOf (int dim) { return dim < 16 ? Timbre : dim < 24 ? Envelope : Pitch; }

Vec computeDescriptor (const float* x, std::int64_t n, double rate)
{
    Vec v {}; v.fill (0.0f);
    if (! x || n <= 0 || ! (rate > 0)) return v;
    // ---- averaged power spectrum (Hann, 2048, hop 1024; a short file is one zero-padded frame)
    std::vector<double> P ((size_t) kN / 2 + 1, 0.0);
    std::vector<double> win (kN); for (int i = 0; i < kN; ++i) win[(size_t) i] = 0.5 - 0.5 * std::cos (2.0 * kPi * i / (kN - 1));
    std::vector<std::complex<double>> buf (kN);
    int frames = 0;
    for (std::int64_t start = 0; start == 0 || start + kN <= n; start += kHop)
    {
        for (int i = 0; i < kN; ++i) { const auto k = start + i; buf[(size_t) i] = { k < n ? (double) x[k] * win[(size_t) i] : 0.0, 0.0 }; }
        fft (buf);
        for (int k = 0; k <= kN / 2; ++k) P[(size_t) k] += std::norm (buf[(size_t) k]);
        ++frames;
        if (start + kN >= n) break;
    }
    for (auto& p : P) p /= std::max (1, frames);
    const double binHz = rate / kN;
    double total = 0; for (int k = 1; k <= kN / 2; ++k) total += P[(size_t) k];
    // ---- timbre: 24 log-spaced bands 30 Hz .. min (16 kHz, Nyquist)
    const double fmax = std::min (16000.0, rate / 2.0), fmin = 30.0;
    std::array<double, kBands> logE {};
    for (int b = 0; b < kBands; ++b)
    {
        const double lo = fmin * std::pow (fmax / fmin, (double) b / kBands), hi = fmin * std::pow (fmax / fmin, (double) (b + 1) / kBands);
        int k0 = std::max (1, (int) std::floor (lo / binHz)), k1 = std::max (k0 + 1, (int) std::ceil (hi / binHz));
        k1 = std::min (k1, kN / 2 + 1); k0 = std::min (k0, k1 - 1);
        double e = 0; for (int k = k0; k < k1; ++k) e += P[(size_t) k];
        logE[(size_t) b] = std::log10 (e + 1e-12);
    }
    const double meanLog = std::accumulate (logE.begin(), logE.end(), 0.0) / kBands;
    for (int j = 1; j <= 13; ++j)
    {
        double c = 0; for (int b = 0; b < kBands; ++b) c += (logE[(size_t) b] - meanLog) * std::cos (kPi * j * (b + 0.5) / kBands);
        v[(size_t) j - 1] = fin (c / kBands);
    }
    double cen = 0, cum = 0, roll = 0, lnSum = 0;
    for (int k = 1; k <= kN / 2; ++k) cen += k * binHz * P[(size_t) k];
    cen = total > 0 ? cen / total : 0;
    for (int k = 1; k <= kN / 2; ++k) { cum += P[(size_t) k]; if (roll == 0 && cum >= 0.85 * total) roll = k * binHz; lnSum += std::log (P[(size_t) k] + 1e-20); }
    const double flat = total > 0 ? std::exp (lnSum / (kN / 2)) / (total / (kN / 2)) : 0;
    v[13] = fin (std::log2 (cen + 1)); v[14] = fin (std::log2 (roll + 1)); v[15] = fin (flat);
    // ---- envelope: 5 ms RMS windows
    const std::int64_t w = std::max<std::int64_t> (1, (std::int64_t) std::llround (rate * 0.005));
    std::vector<double> env; double sumSq = 0, peak = 0;
    for (std::int64_t i = 0; i < n; i += w)
    {
        double s = 0; const auto e = std::min (n, i + w);
        for (std::int64_t k = i; k < e; ++k) { s += (double) x[k] * x[k]; peak = std::max (peak, (double) std::abs (x[k])); }
        sumSq += s; env.push_back (std::sqrt (s / (double) (e - i)));
    }
    const double emax = env.empty() ? 0 : *std::max_element (env.begin(), env.end());
    const double rms = std::sqrt (sumSq / (double) n), dt = (double) w / rate;
    if (emax > 0)
    {
        std::size_t a10 = 0, a90 = 0, imax = 0, d20 = 0, last = 0;
        while (a10 < env.size() && env[a10] < 0.1 * emax) ++a10;
        while (a90 < env.size() && env[a90] < 0.9 * emax) ++a90;
        imax = (std::size_t) (std::max_element (env.begin(), env.end()) - env.begin());
        d20 = imax; while (d20 < env.size() && env[d20] >= 0.1 * emax) ++d20;
        for (std::size_t i = 0; i < env.size(); ++i) if (env[i] >= 0.001 * emax) last = i;
        double early = 0, all = 0; const std::size_t e100 = (std::size_t) std::llround (0.1 / dt);
        for (std::size_t i = 0; i < env.size(); ++i) { all += env[i] * env[i]; if (i < e100) early += env[i] * env[i]; }
        v[16] = fin (std::log10 ((double) (a90 >= a10 ? a90 - a10 : 0) * dt + 1e-3));
        v[17] = fin (std::log10 ((double) (d20 - imax) * dt + 1e-3));
        v[18] = fin (std::log10 ((double) (last + 1) * dt + 1e-3));
        v[19] = fin (rms > 0 ? 20.0 * std::log10 (peak / rms) / 20.0 : 0);
        v[20] = fin (all > 0 ? early / all : 0);
    }
    v[21] = fin (std::log10 (rms + 1e-9));
    // ---- pitch / brightness
    int kmax = 1; for (int k = 2; k <= kN / 2; ++k) if (P[(size_t) k] > P[(size_t) kmax]) kmax = k;
    std::int64_t zc = 0; for (std::int64_t i = 1; i < n; ++i) zc += (x[i - 1] < 0) != (x[i] < 0);
    double lowE = 0, highE = 0; for (int k = 1; k <= kN / 2; ++k) (k * binHz < 500 ? lowE : highE) += P[(size_t) k];
    v[24] = fin (total > 0 ? std::log2 (kmax * binHz + 1) : 0);
    v[25] = fin ((double) zc / ((double) n / rate) / 1000.0);
    v[26] = fin (total > 0 ? std::log10 (P[(size_t) kmax] / (total / (kN / 2)) + 1e-12) : 0);
    v[27] = fin (std::clamp (std::log10 ((lowE + 1e-12) / (highE + 1e-12)), -6.0, 6.0));
    return v;
}

std::string encode (const Vec& v)
{
    unsigned char b[kDims * 4];
    for (int i = 0; i < kDims; ++i) { std::uint32_t u; std::memcpy (&u, &v[(size_t) i], 4); for (int k = 0; k < 4; ++k) b[i * 4 + k] = (unsigned char) (u >> (8 * k)); }
    return b64::encode (b, sizeof b);
}

bool decode (const std::string& s, Vec& v)
{
    std::string raw;
    if (! b64::decode (s, raw) || raw.size() != (size_t) kDims * 4) return false;
    for (int i = 0; i < kDims; ++i)
    {
        std::uint32_t u = 0; for (int k = 0; k < 4; ++k) u |= (std::uint32_t) (unsigned char) raw[(size_t) (i * 4 + k)] << (8 * k);
        float f; std::memcpy (&f, &u, 4);
        if (! std::isfinite (f) || std::abs (f) > kMaxAbsValue) return false;   // B3-09: outside what computeDescriptor produces
        v[(size_t) i] = f;
    }
    return true;
}

std::string toStoredHex (const Vec& v, bool partial)
{
    static const char* hx = "0123456789ABCDEF";
    std::string out; out.reserve ((kDims * 4 + 1) * 2);
    for (int i = 0; i < kDims; ++i)
    {
        std::uint32_t u; std::memcpy (&u, &v[(size_t) i], 4);
        for (int k = 0; k < 4; ++k) { const auto b = (unsigned) (u >> (8 * k)) & 0xffu; out += hx[b >> 4]; out += hx[b & 15]; }
    }
    out += '0'; out += partial ? '1' : '0';
    return out;
}

bool fromStoredHex (const std::string& hex, Vec& v, bool* partial)
{
    if (hex.size() != (size_t) (kDims * 4 + 1) * 2) return false;
    auto nib = [] (char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    unsigned char b[kDims * 4 + 1];
    for (size_t i = 0; i < sizeof b; ++i)
    {
        const int h = nib (hex[2 * i]), l = nib (hex[2 * i + 1]);
        if (h < 0 || l < 0) return false;
        b[i] = (unsigned char) (h * 16 + l);
    }
    if (b[kDims * 4] > 1) return false;
    Vec t;
    for (int i = 0; i < kDims; ++i)
    {
        std::uint32_t u = 0; for (int k = 0; k < 4; ++k) u |= (std::uint32_t) b[i * 4 + k] << (8 * k);
        float f; std::memcpy (&f, &u, 4);
        if (! std::isfinite (f) || std::abs (f) > kMaxAbsValue) return false;
        t[(size_t) i] = f;
    }
    v = t;
    if (partial) *partial = b[kDims * 4] == 1;
    return true;
}

void Index::finalise()
{   // B3-09: statistics and z-scores in double. B4-05: the centre is the median and the scale 1.4826 x MAD (robust: one
    // damaged or extreme row moves neither), with the standard deviation only where the MAD is 0 (a mostly constant
    // dimension); z-scores are clipped to +/-kZClip so a single far row cannot dominate any distance either
    const auto n = vecs_.size();
    mean_.fill (0); inv_.fill (0);
    if (n == 0) { z_.clear(); ready_ = true; return; }
    std::vector<double> col (n), dev (n);
    for (int d = 0; d < kDims; ++d)
    {
        for (std::size_t i = 0; i < n; ++i) col[i] = (double) vecs_[i][(size_t) d];
        auto mid = col.begin() + (std::ptrdiff_t) (n / 2);
        std::nth_element (col.begin(), mid, col.end());
        const double med = *mid;
        for (std::size_t i = 0; i < n; ++i) dev[i] = std::abs ((double) vecs_[i][(size_t) d] - med);
        auto dm = dev.begin() + (std::ptrdiff_t) (n / 2);
        std::nth_element (dev.begin(), dm, dev.end());
        double scale = 1.4826 * *dm;
        if (! (scale > 1e-6))
        {   // B5-01/02: MAD 0 (more than half the rows share one value): the scale is the robust spread of the rows that
            // DIFFER from it (1.4826 x their median deviation); with fewer than kMinVarying such rows the dimension is
            // treated as constant (off) - one damaged row can neither switch a dimension off nor switch one on
            std::vector<double> nz; nz.reserve (n);
            for (std::size_t i = 0; i < n; ++i) if (dev[i] > 1e-9) nz.push_back (dev[i]);
            scale = 0;
            if ((int) nz.size() >= kMinVarying)
            {
                auto nm = nz.begin() + (std::ptrdiff_t) (nz.size() / 2);
                std::nth_element (nz.begin(), nm, nz.end());
                scale = 1.4826 * *nm;
            }
        }
        mean_[(size_t) d] = med;
        inv_[(size_t) d] = scale > 1e-6 && std::isfinite (scale) ? 1.0 / scale : 0.0;   // a constant dimension carries no information
    }
    z_.resize (n);
    for (std::size_t i = 0; i < n; ++i)
        for (int d = 0; d < kDims; ++d)
            z_[i][(size_t) d] = (float) std::clamp (((double) vecs_[i][(size_t) d] - mean_[(size_t) d]) * inv_[(size_t) d], -kZClip, kZClip);
    ready_ = true;
}

std::vector<Hit> Index::query (const Vec& q, int k, const Weights& w, std::int64_t excludeKey, int familyId) const
{
    std::vector<Hit> out;
    if (! ready_ || k <= 0) return out;
    Vec zq; for (int d = 0; d < kDims; ++d) zq[(size_t) d] = (float) std::clamp (((double) q[(size_t) d] - mean_[(size_t) d]) * inv_[(size_t) d], -kZClip, kZClip);
    std::array<int, kAspects> used {}; for (int d = 0; d < kDims; ++d) if (inv_[(size_t) d] > 0) ++used[(size_t) aspectOf (d)];
    const std::array<float, kAspects> wa { w.timbre, w.envelope, w.pitch };
    std::vector<Hit> all; all.reserve (z_.size());
    for (std::size_t i = 0; i < z_.size(); ++i)
    {
        if (keys_[i] == excludeKey || (familyId >= 0 && std::find (family_[i].begin(), family_[i].end(), familyId) == family_[i].end())) continue;
        std::array<double, kAspects> part {};
        for (int d = 0; d < kDims; ++d) { const double e = (double) z_[i][(size_t) d] - (double) zq[(size_t) d]; part[(size_t) aspectOf (d)] += e * e; }
        Hit h; h.key = keys_[i];
        double dist = 0;
        for (int a = 0; a < kAspects; ++a) { part[(size_t) a] = used[(size_t) a] ? (double) wa[(size_t) a] * part[(size_t) a] / (double) used[(size_t) a] : 0.0; dist += part[(size_t) a]; }
        if (! std::isfinite (dist)) continue;                                // B3-09: never an inf / NaN result
        h.distance = (float) dist;
        if (dist > 0) for (int a = 0; a < kAspects; ++a) h.share[(size_t) a] = (float) (part[(size_t) a] / dist);
        else for (int a = 0; a < kAspects; ++a) h.share[(size_t) a] = 1.0f / (float) kAspects;   // B3-10: shares still sum to 1
        h.identical = vecs_[i] == q;                                         // B6-02: from the descriptors, not from distance 0
        all.push_back (h);
    }
    const auto kk = std::min<std::size_t> ((std::size_t) k, all.size());
    std::partial_sort (all.begin(), all.begin() + (std::ptrdiff_t) kk, all.end(), [] (const Hit& a, const Hit& b) { return a.distance != b.distance ? a.distance < b.distance : a.key < b.key; });
    all.resize (kk);
    return all;
}
} // namespace sld::similarity
