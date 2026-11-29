// Sampler Dudu – SRC dot-product job (private to core/src). Plain data only: SrcAvx.cpp is compiled with AVX enabled
// and must not share inline code with the rest of the program (an AVX copy of a shared inline function could be
// picked by the linker and run on a CPU without AVX).
#pragma once
#include <cstdint>

namespace sd
{
struct DotIn { const float* sL; const float* sR; const float* table; int taps, half, count; const std::int64_t* ip; const int* ph; const float* w; };
// Canonical order (identical bits in every kernel): 8 partial sums over taps t+j (t = 0, 8, 16 …), q[j] = p[j] + p[j+4],
// result (q0 + q1) + (q2 + q3); kernel row interpolation k0 + w*(k1 - k0); separate multiplies and adds (no FMA).
void dotAvxStereo (const DotIn& d, float* a, float* b);   // SrcAvx.cpp – call only when the CPU and OS support AVX
void dotAvxMono (const DotIn& d, float* a);
} // namespace sd
