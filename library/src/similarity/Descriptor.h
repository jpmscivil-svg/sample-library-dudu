// L0d D1 - DSP-weighted similarity, descriptor v1 (N01 §8 "DSP-weighted similarity + external one-shot reference";
// L-P3; L-P7 vectors <= 256 B/file).
//  * computeDescriptor(): deterministic, pure C++ (no JUCE, no randomness, fixed FFT), run IN A WORKER on at most the
//    first 30 s of the audio mixed to mono (N01 §3: analysis uses the first 30 s; the first 8 channels).
//  * 32 float32 values = 128 bytes per audio (PcmId), in three ASPECTS:
//      timbre   [0..15]  13 cepstral coefficients of 24 log-spaced band energies + log centroid, log roll-off, flatness
//      envelope [16..23] log attack, log decay (-20 dB), log effective length (-60 dB), crest, early/late energy ratio,
//                        log RMS, 2 reserved (0)
//      pitch    [24..31] log dominant frequency, zero-crossing rate, peakiness of the averaged spectrum, low/high band
//                        ratio, 4 reserved (0)
//  * Index: brute-force weighted distance over z-scored dimensions (library-wide mean/std), per-aspect weights, an
//    explanation per result (each aspect's share of the distance). Optional family filter (label partition).
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sld::similarity
{
constexpr int kDescriptorVersion = 1;
constexpr int kDims = 32;
using Vec = std::array<float, kDims>;
enum Aspect { Timbre = 0, Envelope = 1, Pitch = 2, kAspects = 3 };
int aspectOf (int dim);                                   // dim -> aspect

// mono: finite samples; n frames at `rate`. Deterministic for equal input. Empty / silent input gives a defined vector.
Vec computeDescriptor (const float* mono, std::int64_t n, double rate);

std::string encode (const Vec& v);                         // base64 of 32 little-endian float32 (172 chars)
bool decode (const std::string& s, Vec& v);                // strict; refuses non-finite values

struct Weights { float timbre = 1.0f, envelope = 1.0f, pitch = 1.0f; };
struct Hit { std::int64_t key = 0; float distance = 0; std::array<float, kAspects> share {}; };   // share sums to 1

class Index
{
public:
    void clear() { keys_.clear(); vecs_.clear(); family_.clear(); ready_ = false; }
    void add (std::int64_t key, const Vec& v, int familyId = -1) { keys_.push_back (key); vecs_.push_back (v); family_.push_back (familyId); ready_ = false; }
    void finalise();                                       // z-score statistics (std floor 1e-6)
    std::size_t size() const { return keys_.size(); }
    // k nearest to `q` (not normalised; the index normalises), excluding `excludeKey`; familyId >= 0 restricts the search
    std::vector<Hit> query (const Vec& q, int k, const Weights& w, std::int64_t excludeKey = -1, int familyId = -1) const;
private:
    std::vector<std::int64_t> keys_; std::vector<Vec> vecs_; std::vector<int> family_;
    Vec mean_ {}, inv_ {}; bool ready_ = false;
    std::vector<Vec> z_;
};
} // namespace sld::similarity
