// L0d D1 (N01 §8, §10 L-P3, §12 T-L06 framework): descriptor v1 and the similarity index. Synthetic signals only. The
// perceptual evaluation of T-L06 (a human-judged similarity set, not folder identity) is NOT claimed here: this is the
// framework plus a synthetic sanity set (variants of one sound class must be each other's neighbours).
#include "T.h"
#include "similarity/Descriptor.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace sld::similarity;
namespace
{
constexpr double kPiT = 3.14159265358979323846;   // MSVC has no M_PI by default
constexpr double kR = 48000;
std::vector<float> kick (double f0, double decay, double gain)
{
    std::vector<float> x ((size_t) (kR * 0.6)); double ph = 0;
    for (size_t i = 0; i < x.size(); ++i) { const double t = i / kR; const double f = f0 * (1 + 2.5 * std::exp (-t / 0.02)); ph += 2 * kPiT * f / kR; x[i] = (float) (gain * std::sin (ph) * std::exp (-t / decay)); }
    return x;
}
std::vector<float> hat (unsigned seed, double decay, double gain)
{
    std::mt19937 r (seed); std::uniform_real_distribution<double> u (-1, 1);
    std::vector<float> x ((size_t) (kR * 0.25)); double prev = 0;
    for (size_t i = 0; i < x.size(); ++i) { const double n = u (r); x[i] = (float) (gain * (n - prev) * 0.5 * std::exp (-(i / kR) / decay)); prev = n; }
    return x;
}
std::vector<float> pad (double f, double gain)
{
    std::vector<float> x ((size_t) (kR * 2.0));
    for (size_t i = 0; i < x.size(); ++i) { const double t = i / kR; const double a = std::min (1.0, t / 0.4); x[i] = (float) (gain * a * (std::sin (2 * kPiT * f * t) + 0.5 * std::sin (2 * kPiT * 1.5 * f * t) + 0.3 * std::sin (2 * kPiT * 2.01 * f * t)) / 1.8); }
    return x;
}
Vec d (const std::vector<float>& x) { return computeDescriptor (x.data(), (std::int64_t) x.size(), kR); }
} // namespace

TEST (L0dSimilarity, TheDescriptorIsDeterministicFiniteAndEncodedIn128Bytes)
{
    const auto a = d (kick (55, 0.25, 0.8)), b = d (kick (55, 0.25, 0.8));
    CHECK (a == b);
    for (float v : a) CHECK (std::isfinite (v));
    const auto s = encode (a);
    CHECK (s.size() == 172);                                                  // 128 bytes of float32 (L-P7: <= 256 B/file)
    Vec back; CHECK (decode (s, back)); CHECK (back == a);
    Vec bad = a; bad[3] = std::numeric_limits<float>::quiet_NaN();
    Vec x; CHECK (! decode (encode (bad), x));                                // stored rows are untrusted
    CHECK (! decode ("short", x));
    const auto silent = d (std::vector<float> (4800, 0.0f)); for (float v : silent) CHECK (std::isfinite (v));
    const auto empty = computeDescriptor (nullptr, 0, kR); for (float v : empty) CHECK (v == 0.0f);
}

TEST (L0dSimilarity, VariantsOfOneSoundClassAreEachOthersNeighboursWithAnExplanation)
{
    Index ix; std::vector<int> cls;
    std::int64_t key = 0;
    for (int i = 0; i < 10; ++i) { ix.add (key++, d (kick (45 + 3 * i, 0.18 + 0.02 * i, 0.5 + 0.04 * i))); cls.push_back (0); }
    for (int i = 0; i < 10; ++i) { ix.add (key++, d (hat (100 + (unsigned) i, 0.02 + 0.004 * i, 0.4 + 0.05 * i))); cls.push_back (1); }
    for (int i = 0; i < 10; ++i) { ix.add (key++, d (pad (110 * std::pow (2.0, i / 12.0), 0.3 + 0.03 * i))); cls.push_back (2); }
    ix.finalise();
    int right = 0, total = 0;
    for (std::int64_t q = 0; q < key; ++q)
    {
        Vec v; // rebuild the query vector exactly as stored
        const int c = cls[(size_t) q]; const int i = (int) (q % 10);
        v = c == 0 ? d (kick (45 + 3 * i, 0.18 + 0.02 * i, 0.5 + 0.04 * i)) : c == 1 ? d (hat (100 + (unsigned) i, 0.02 + 0.004 * i, 0.4 + 0.05 * i)) : d (pad (110 * std::pow (2.0, i / 12.0), 0.3 + 0.03 * i));
        const auto hits = ix.query (v, 5, {}, q);
        CHECK (hits.size() == 5);
        for (auto& h : hits)
        {
            right += cls[(size_t) h.key] == c; ++total;
            CHECK (std::abs (h.share[0] + h.share[1] + h.share[2] - 1.0f) < 1e-4f || h.distance == 0);
        }
    }
    const double precision = (double) right / total;
    sldt::note ("precision_at_5", std::to_string (precision));
    CHECK (precision >= 0.9);
    // a louder copy of a kick is still nearest to that kick
    const auto louder = d (kick (51, 0.24, 0.9));
    const auto h = ix.query (louder, 1, {}, -1);
    CHECK (! h.empty() && cls[(size_t) h[0].key] == 0);
    // weights: envelope only still separates long pads from short hits
    const auto e = ix.query (d (pad (300, 0.5)), 3, { 0, 1, 0 }, -1);
    for (auto& x : e) CHECK (cls[(size_t) x.key] == 2);
}

TEST (L0dSimilarity, LP3_QueriesAt100kStayWithinBudget)
{
    // L-P3: p95 <= 150 ms over >= 100 queries including the largest partition, the unknown partition and a global search
    Index ix; std::mt19937 r (11); std::normal_distribution<float> n (0, 1);
    const int N = 100000;
    for (int i = 0; i < N; ++i) { Vec v; for (auto& x : v) x = n (r); ix.add (i, v, i % 10 < 6 ? 0 : i % 10 < 9 ? 1 : 2); }   // 0: largest, 2: "unknown"
    ix.finalise();
    std::vector<double> ms;
    for (int q = 0; q < 150; ++q)
    {
        Vec v; for (auto& x : v) x = n (r);
        const int fam = q % 3 == 0 ? -1 : q % 3 == 1 ? 0 : 2;
        const auto t0 = std::chrono::steady_clock::now();
        const auto h = ix.query (v, 50, { 1, 0.7f, 0.5f }, -1, fam);
        ms.push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count());
        CHECK (h.size() == 50);
        if (fam >= 0) for (auto& x : h) CHECK ((x.key % 10 < 6 ? 0 : x.key % 10 < 9 ? 1 : 2) == fam);
    }
    std::sort (ms.begin(), ms.end());
    sldt::note ("LP3_ms_p50_p95_p99", std::to_string (ms[75]) + " / " + std::to_string (ms[142]) + " / " + std::to_string (ms[148]));
    CHECK (ms[142] <= 150.0);
}
