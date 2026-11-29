// Sampler Dudu – processing blocks (spec 13 §4.7, beta WS-E). All zero latency, real-time safe (no allocation, no
// locks), stereo in place. Gain computers run at control rate (every kCtl samples) per the X-04 design rule; per-sample
// work is multiply/add plus at most a rational approximation. Coefficients are recomputed only when parameters change.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>

namespace sd::dsp
{
constexpr int kCtl = 16;                // control-rate interval for gain computers
constexpr int kMaxParams = 8;

enum class BlockType : std::uint8_t { None = 0, Eq3, Comp, Transient, Sat, Clip, Limiter };
BlockType blockTypeFromName (const char* name) noexcept;
const char* blockTypeName (BlockType t) noexcept;

// Parameter tables: name, default, min, max (index = position). Unknown names in a kit are ignored.
struct ParamInfo { const char* name; float def, min, max; };
int paramCount (BlockType t) noexcept;
const ParamInfo* paramInfo (BlockType t) noexcept;
int paramIndex (BlockType t, const char* name) noexcept;   // -1 if unknown

struct Biquad
{
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float zL1 = 0, zL2 = 0, zR1 = 0, zR2 = 0;   // transposed direct form II state
    void reset() noexcept { zL1 = zL2 = zR1 = zR2 = 0; }
    void setPeak (double fs, double f, double q, double gainDb) noexcept;
    void setLowShelf (double fs, double f, double gainDb) noexcept;
    void setHighShelf (double fs, double f, double gainDb) noexcept;
    void setIdentity() noexcept { b0 = 1; b1 = b2 = a1 = a2 = 0; }
    // complex magnitude response at frequency f (tests: independent verification)
    double magnitudeDb (double fs, double f) const noexcept;
};

// State of one slot. One struct for every type (fixed size, preallocated by the engine).
struct SlotState
{
    BlockType type = BlockType::None;
    std::array<float, kMaxParams> lastParams {};
    bool coeffsValid = false;
    Biquad bq[3];
    float env1 = 0, env2 = 0, gain = 1, gainTarget = 1, gainStep = 0;   // detectors / gain computer
    int ctlLeft = 0;
    bool asleep = false;
    int silentBlocks = 0;
    void reset (BlockType t) noexcept;
};

// Processes n samples in place. `params` has paramCount(type) values in [min, max]. Returns false when the block was
// skipped because it is asleep (input silent and its tail finished: 13 §4.7 "a slot's block sleeps").
// absStart: absolute sample index of L[0] since the engine's prepare/reset. Control-rate points fall on absolute
// multiples of kCtl, so results never depend on block boundaries or on when a slot first ran (beta: block-size
// invariance). ~0 = use the slot's own running clock (stand-alone use in tests).
bool process (SlotState& st, BlockType type, const float* params, double fs, float* L, float* R, int n, std::uint64_t absStart = ~0ull) noexcept;

// Rational tanh approximation used by Sat (measured |error| vs tanh < 0.024 for |x| <= 3; output bounded to +/-1)
inline float softSat (float x) noexcept
{
    if (x > 3.0f) return 1.0f;
    if (x < -3.0f) return -1.0f;
    const float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

// 12 dB/oct state-variable filter (TPT form), per voice
struct Svf
{
    float ic1L = 0, ic2L = 0, ic1R = 0, ic2R = 0;
    void reset() noexcept { ic1L = ic2L = ic1R = ic2R = 0; }
};
struct SvfCoeffs { float g = 0, k = 1.41421356f, a1 = 0, a2 = 0, a3 = 0; bool highPass = false; bool active = false; };
SvfCoeffs svfCoeffs (double fs, double cutoffHz, double resonance, bool highPass) noexcept;
inline float svfTick (const SvfCoeffs& c, float x, float& ic1, float& ic2) noexcept
{
    const float v3 = x - ic2;
    const float v1 = c.a1 * ic1 + c.a2 * v3;
    const float v2 = ic2 + c.a2 * ic1 + c.a3 * v3;
    ic1 = 2.0f * v1 - ic1; ic2 = 2.0f * v2 - ic2;
    return c.highPass ? x - c.k * v1 - v2 : v2;
}
} // namespace sd::dsp
