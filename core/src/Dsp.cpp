#include "sd/Dsp.h"
#include <algorithm>
#include <cstring>

namespace sd::dsp
{
namespace
{
constexpr double kPi = 3.14159265358979323846;
const ParamInfo kEq3[] = { { "lowFreq", 100, 20, 1000 }, { "lowGain", 0, -18, 18 }, { "midFreq", 1000, 100, 12000 }, { "midGain", 0, -18, 18 },
                           { "midQ", 0.7f, 0.2f, 8 }, { "highFreq", 8000, 1000, 20000 }, { "highGain", 0, -18, 18 }, { "outDb", 0, -24, 24 } };
const ParamInfo kComp[] = { { "threshDb", -18, -60, 0 }, { "ratio", 4, 1, 20 }, { "attackMs", 5, 0.1f, 200 }, { "releaseMs", 80, 5, 2000 },
                            { "kneeDb", 6, 0, 24 }, { "makeupDb", 0, 0, 24 }, { "mix", 1, 0, 1 } };
const ParamInfo kTransient[] = { { "attack", 0, -100, 100 }, { "sustain", 0, -100, 100 }, { "outDb", 0, -24, 24 } };
const ParamInfo kSat[] = { { "driveDb", 6, 0, 36 }, { "mix", 1, 0, 1 }, { "outDb", 0, -24, 12 } };
const ParamInfo kClip[] = { { "ceilingDb", 0, -24, 0 }, { "softness", 0, 0, 1 }, { "driveDb", 0, 0, 24 } };
const ParamInfo kLimiter[] = { { "ceilingDb", -0.3f, -24, 0 }, { "releaseMs", 50, 5, 1000 }, { "inputDb", 0, 0, 24 } };

inline float dbToLin (double db) noexcept { return (float) std::pow (10.0, db / 20.0); }
inline float coef (double ms, double fs) noexcept { return ms <= 0 ? 1.0f : (float) (1.0 - std::exp (-1.0 / (ms * 0.001 * fs))); }
inline float peakOf (const float* L, const float* R, int n) noexcept
{
    float p = 0; for (int i = 0; i < n; ++i) p = std::max (p, std::max (std::abs (L[i]), std::abs (R[i]))); return p;
}
inline void biquadRun (Biquad& b, float* L, float* R, int n) noexcept
{
    for (int i = 0; i < n; ++i)
    {
        const float xl = L[i], xr = R[i];
        const float yl = b.b0 * xl + b.zL1; b.zL1 = b.b1 * xl - b.a1 * yl + b.zL2; b.zL2 = b.b2 * xl - b.a2 * yl; L[i] = yl;
        const float yr = b.b0 * xr + b.zR1; b.zR1 = b.b1 * xr - b.a1 * yr + b.zR2; b.zR2 = b.b2 * xr - b.a2 * yr; R[i] = yr;
    }
}
bool biquadQuiet (const Biquad& b) noexcept { return b.zL1 == 0 && b.zL2 == 0 && b.zR1 == 0 && b.zR2 == 0; }   // exactly at rest
} // namespace

BlockType blockTypeFromName (const char* n) noexcept
{
    for (int t = 1; t <= (int) BlockType::Limiter; ++t) if (std::strcmp (n, blockTypeName ((BlockType) t)) == 0) return (BlockType) t;
    return BlockType::None;
}
const char* blockTypeName (BlockType t) noexcept
{
    switch (t) { case BlockType::Eq3: return "eq3"; case BlockType::Comp: return "comp"; case BlockType::Transient: return "transient";
                 case BlockType::Sat: return "sat"; case BlockType::Clip: return "clip"; case BlockType::Limiter: return "limiter"; default: return ""; }
}
int paramCount (BlockType t) noexcept
{
    switch (t) { case BlockType::Eq3: return 8; case BlockType::Comp: return 7; case BlockType::Transient: return 3; case BlockType::Sat: return 3;
                 case BlockType::Clip: return 3; case BlockType::Limiter: return 3; default: return 0; }
}
const ParamInfo* paramInfo (BlockType t) noexcept
{
    switch (t) { case BlockType::Eq3: return kEq3; case BlockType::Comp: return kComp; case BlockType::Transient: return kTransient;
                 case BlockType::Sat: return kSat; case BlockType::Clip: return kClip; case BlockType::Limiter: return kLimiter; default: return nullptr; }
}
int paramIndex (BlockType t, const char* name) noexcept
{
    const auto* p = paramInfo (t);
    for (int i = 0; i < paramCount (t); ++i) if (std::strcmp (p[i].name, name) == 0) return i;
    return -1;
}

// ---- RBJ cookbook biquads (normalised by a0)
void Biquad::setPeak (double fs, double f, double q, double g) noexcept
{
    const double A = std::pow (10.0, g / 40.0), w = 2 * kPi * f / fs, al = std::sin (w) / (2 * q), c = std::cos (w);
    const double a0 = 1 + al / A;
    b0 = (float) ((1 + al * A) / a0); b1 = (float) (-2 * c / a0); b2 = (float) ((1 - al * A) / a0); a1 = (float) (-2 * c / a0); a2 = (float) ((1 - al / A) / a0);
}
void Biquad::setLowShelf (double fs, double f, double g) noexcept
{
    const double A = std::pow (10.0, g / 40.0), w = 2 * kPi * f / fs, c = std::cos (w), s = std::sin (w), al = s / 2 * std::sqrt (2.0), sq = 2 * std::sqrt (A) * al;
    const double a0 = (A + 1) + (A - 1) * c + sq;
    b0 = (float) (A * ((A + 1) - (A - 1) * c + sq) / a0); b1 = (float) (2 * A * ((A - 1) - (A + 1) * c) / a0); b2 = (float) (A * ((A + 1) - (A - 1) * c - sq) / a0);
    a1 = (float) (-2 * ((A - 1) + (A + 1) * c) / a0); a2 = (float) (((A + 1) + (A - 1) * c - sq) / a0);
}
void Biquad::setHighShelf (double fs, double f, double g) noexcept
{
    const double A = std::pow (10.0, g / 40.0), w = 2 * kPi * f / fs, c = std::cos (w), s = std::sin (w), al = s / 2 * std::sqrt (2.0), sq = 2 * std::sqrt (A) * al;
    const double a0 = (A + 1) - (A - 1) * c + sq;
    b0 = (float) (A * ((A + 1) + (A - 1) * c + sq) / a0); b1 = (float) (-2 * A * ((A - 1) + (A + 1) * c) / a0); b2 = (float) (A * ((A + 1) + (A - 1) * c - sq) / a0);
    a1 = (float) (2 * ((A - 1) - (A + 1) * c) / a0); a2 = (float) (((A + 1) - (A - 1) * c - sq) / a0);
}
double Biquad::magnitudeDb (double fs, double f) const noexcept
{
    const double w = 2 * kPi * f / fs, c1 = std::cos (w), s1 = std::sin (w), c2 = std::cos (2 * w), s2 = std::sin (2 * w);
    const double nr = b0 + b1 * c1 + b2 * c2, ni = -(b1 * s1 + b2 * s2), dr = 1 + a1 * c1 + a2 * c2, di = -(a1 * s1 + a2 * s2);
    return 10.0 * std::log10 ((nr * nr + ni * ni) / (dr * dr + di * di));
}

void SlotState::reset (BlockType t) noexcept
{
    type = t; coeffsValid = false; for (auto& b : bq) { b.reset(); b.setIdentity(); }
    env1 = env2 = 0; gain = gainTarget = 1; gainStep = 0; ctlLeft = 0; asleep = false; silentBlocks = 0;
}

SvfCoeffs svfCoeffs (double fs, double cutoffHz, double res, bool highPass) noexcept
{
    SvfCoeffs c;
    const double fc = std::clamp (cutoffHz, 10.0, 0.49 * fs);
    c.g = (float) std::tan (kPi * fc / fs);
    c.k = (float) (1.41421356 * (1.0 - 0.97 * std::clamp (res, 0.0, 1.0)));   // res 0 = Butterworth (-3 dB at fc)
    c.a1 = 1.0f / (1.0f + c.g * (c.g + c.k)); c.a2 = c.g * c.a1; c.a3 = c.g * c.a2;
    c.highPass = highPass; c.active = true;
    return c;
}

bool process (SlotState& st, BlockType type, const float* p, double fs, float* L, float* R, int n, std::uint64_t absStart) noexcept
{
    if (type == BlockType::None || n <= 0) return false;
    if (st.type != type) st.reset (type);
    if (absStart != ~0ull) st.ctlLeft = (int) ((kCtl - (int) (absStart % (std::uint64_t) kCtl)) % kCtl);
    // Sleep (13 §4.7): only when the input is exactly silent AND the block is exactly at rest, so that skipping the block
    // gives bit-identical results to processing it – whatever the block size (beta: block-size invariance). The
    // control-rate clock keeps running while asleep.
    const float inPeak = peakOf (L, R, n);
    if (inPeak == 0.0f)
    {
        const bool settled = st.env1 == 0 && st.env2 == 0 && st.gain == st.gainTarget && st.gainStep == 0
                             && biquadQuiet (st.bq[0]) && biquadQuiet (st.bq[1]) && biquadQuiet (st.bq[2])
                             && (type != BlockType::Limiter || st.gain == 1.0f);
        if (settled && st.coeffsValid && std::memcmp (st.lastParams.data(), p, sizeof (float) * (size_t) paramCount (type)) == 0)
        {
            st.asleep = true;
            st.ctlLeft = ((st.ctlLeft - n) % kCtl + kCtl) % kCtl;   // as if n samples had been processed (own clock)
            return false;
        }
    }
    st.asleep = false;
    const int np = paramCount (type);
    const bool changed = ! st.coeffsValid || std::memcmp (st.lastParams.data(), p, sizeof (float) * (size_t) np) != 0;
    if (changed) { std::memcpy (st.lastParams.data(), p, sizeof (float) * (size_t) np); }
    switch (type)
    {
        case BlockType::Eq3:
        {
            if (changed)
            {
                // GPT-BETA-01: a band at exactly 0 dB is bypassed AND its filter history cleared, so re-enabling it starts
                // from rest (it never replays audio from before), and a silent block with the band off can sleep.
                if (p[1] == 0) { st.bq[0].setIdentity(); st.bq[0].reset(); } else st.bq[0].setLowShelf (fs, p[0], p[1]);
                if (p[3] == 0) { st.bq[1].setIdentity(); st.bq[1].reset(); } else st.bq[1].setPeak (fs, std::min<double> (p[2], 0.45 * fs), p[4], p[3]);
                if (p[6] == 0) { st.bq[2].setIdentity(); st.bq[2].reset(); } else st.bq[2].setHighShelf (fs, std::min<double> (p[5], 0.45 * fs), p[6]);
                st.coeffsValid = true;
            }
            if (p[1] != 0) biquadRun (st.bq[0], L, R, n);
            if (p[3] != 0) biquadRun (st.bq[1], L, R, n);
            if (p[6] != 0) biquadRun (st.bq[2], L, R, n);
            if (p[7] != 0) { const float g = dbToLin (p[7]); for (int i = 0; i < n; ++i) { L[i] *= g; R[i] *= g; } }
            return true;
        }
        case BlockType::Comp:
        {
            const float aA = coef (p[2], fs), aR = coef (p[3], fs);
            const float thr = p[0], ratio = p[1], knee = p[4], makeup = p[5], mix = p[6];
            st.coeffsValid = true;
            for (int i = 0; i < n; ++i)
            {
                const float x = std::max (std::abs (L[i]), std::abs (R[i]));
                st.env1 += (x > st.env1 ? aA : aR) * (x - st.env1);
                if (st.env1 < 1e-15f) st.env1 = 0;   // reach rest exactly (sleep condition)
                if (st.ctlLeft <= 0)
                {   // control-rate gain computer (soft knee), linear interpolation to the next point
                    st.gain = st.gainTarget;   // the previous segment ends exactly on its target
                    const float e = std::max (st.env1, 1e-9f);
                    const float lv = 20.0f * std::log10 (e), over = lv - thr;
                    float gr;
                    if (2 * over < -knee) gr = 0;
                    else if (2 * std::abs (over) <= knee && knee > 0) { const float t = over + knee / 2; gr = (1 - 1 / ratio) * t * t / (2 * knee); }
                    else gr = (1 - 1 / ratio) * over;
                    st.gainTarget = dbToLin (makeup - gr);
                    st.gainStep = st.gainTarget == st.gain ? 0.0f : (st.gainTarget - st.gain) / (float) kCtl; st.ctlLeft = kCtl;
                }
                st.gain += st.gainStep; --st.ctlLeft;
                const float g = (1 - mix) + mix * st.gain;
                L[i] *= g; R[i] *= g;
            }
            return true;
        }
        case BlockType::Transient:
        {
            const float fA = coef (1.0, fs), fR = coef (20.0, fs), sA = coef (30.0, fs), sR = coef (200.0, fs);
            const float atk = p[0] / 100.0f, sus = p[1] / 100.0f, out = dbToLin (p[2]);
            st.coeffsValid = true;
            for (int i = 0; i < n; ++i)
            {
                const float x = std::max (std::abs (L[i]), std::abs (R[i]));
                st.env1 += (x > st.env1 ? fA : fR) * (x - st.env1);
                st.env2 += (x > st.env2 ? sA : sR) * (x - st.env2);
                if (st.env1 < 1e-15f) st.env1 = 0;
                if (st.env2 < 1e-15f) st.env2 = 0;
                if (st.ctlLeft <= 0)
                {
                    st.gain = st.gainTarget;
                    const float d = 20.0f * std::log10 (std::max (st.env1, 1e-9f) / std::max (st.env2, 1e-9f));   // > 0 on attacks
                    const float gdb = atk * std::clamp (d, 0.0f, 24.0f) + sus * std::clamp (-d, 0.0f, 24.0f);
                    st.gainTarget = dbToLin (gdb) * out;
                    st.gainStep = st.gainTarget == st.gain ? 0.0f : (st.gainTarget - st.gain) / (float) kCtl; st.ctlLeft = kCtl;
                }
                st.gain += st.gainStep; --st.ctlLeft;
                L[i] *= st.gain; R[i] *= st.gain;
            }
            return true;
        }
        case BlockType::Sat:
        {
            const float drive = dbToLin (p[0]), mix = p[1], out = dbToLin (p[2]);
            st.coeffsValid = true;
            for (int i = 0; i < n; ++i)
            {
                L[i] = ((1 - mix) * L[i] + mix * softSat (L[i] * drive)) * out;
                R[i] = ((1 - mix) * R[i] + mix * softSat (R[i] * drive)) * out;
            }
            return true;
        }
        case BlockType::Clip:
        {
            const float c = dbToLin (p[0]), soft = p[1], drive = dbToLin (p[2]);
            const float t = c * (1 - 0.9f * soft);   // knee start
            st.coeffsValid = true;
            auto clip = [c, t, soft] (float x)
            {
                const float a = std::abs (x);
                if (a <= t) return x;
                float y = soft <= 0 ? c : t + (c - t) * softSat ((a - t) / (c - t));   // slope 1 at the knee, reaches c
                y = std::min (y, c);
                return x < 0 ? -y : y;
            };
            for (int i = 0; i < n; ++i) { L[i] = clip (L[i] * drive); R[i] = clip (R[i] * drive); }
            return true;
        }
        case BlockType::Limiter:
        {
            const float c = dbToLin (p[0]) * 0.999999f, aR = coef (p[1], fs), in = dbToLin (p[2]);
            st.coeffsValid = true;
            for (int i = 0; i < n; ++i)
            {
                const float l = L[i] * in, r = R[i] * in;
                const float pk = std::max (std::abs (l), std::abs (r));
                st.gain += aR * (1.0f - st.gain);                 // release towards unity
                if (1.0f - st.gain < 1e-6f) st.gain = 1.0f;       // reach rest exactly
                if (pk * st.gain > c) st.gain = c / pk;           // instant attack: the output never exceeds the ceiling
                L[i] = l * st.gain; R[i] = r * st.gain;
                st.env1 = 1.0f - st.gain;                         // "state settled" for sleep
                st.gainTarget = st.gain;
            }
            return true;
        }
        default: return false;
    }
}
} // namespace sd::dsp
