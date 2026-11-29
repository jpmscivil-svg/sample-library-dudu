// Sampler Dudu – AVX SRC dot products (GPT-M1-10). Compiled with AVX code generation (-mavx / /arch:AVX); called only
// after a runtime CPU/OS check (Engine.cpp). Self-contained: intrinsics and plain loops only, no shared inline code.
#include "SrcDot.h"
#include <immintrin.h>

namespace sd
{
namespace
{
inline float reduce (__m256 v)
{
    const __m256 s = _mm256_add_ps (v, _mm256_permute2f128_ps (v, v, 1));                 // lane j: p[j] + p[j+4]
    const __m256 t = _mm256_add_ps (s, _mm256_shuffle_ps (s, s, _MM_SHUFFLE (2, 3, 0, 1)));   // lane 0: q0 + q1, lane 2: q2 + q3
    const __m256 u = _mm256_add_ps (t, _mm256_shuffle_ps (t, t, _MM_SHUFFLE (1, 0, 3, 2)));   // lane 0: (q0 + q1) + (q2 + q3)
    return _mm256_cvtss_f32 (u);
}
template <bool Stereo>
void run (const DotIn& d, float* a, float* b)
{
    for (int k = 0; k < d.count; ++k)
    {
        const float* r0 = d.table + (std::int64_t) d.ph[k] * d.taps; const float* r1 = r0 + d.taps;
        const float* s0 = d.sL + (d.ip[k] - (d.half - 1)); const float* s1 = d.sR + (d.ip[k] - (d.half - 1));
        const __m256 wv = _mm256_set1_ps (d.w[k]);
        __m256 al = _mm256_setzero_ps(), bl = _mm256_setzero_ps();
        for (int t = 0; t < d.taps; t += 8)
        {
            const __m256 k0 = _mm256_loadu_ps (r0 + t), k1 = _mm256_loadu_ps (r1 + t);
            const __m256 kk = _mm256_add_ps (k0, _mm256_mul_ps (wv, _mm256_sub_ps (k1, k0)));
            al = _mm256_add_ps (al, _mm256_mul_ps (_mm256_loadu_ps (s0 + t), kk));
            if (Stereo) bl = _mm256_add_ps (bl, _mm256_mul_ps (_mm256_loadu_ps (s1 + t), kk));
        }
        a[k] = reduce (al);
        if (Stereo) b[k] = reduce (bl);
    }
    _mm256_zeroupper();
}
} // namespace
void dotAvxStereo (const DotIn& d, float* a, float* b) { run<true> (d, a, b); }
void dotAvxMono (const DotIn& d, float* a) { run<false> (d, a, a); }
} // namespace sd
