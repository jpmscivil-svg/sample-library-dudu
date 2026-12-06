// WO-L1: thin C wrapper around the SHIPPED descriptor v1 and Index (library/src/similarity/Descriptor.{h,cpp}), compiled
// unmodified next to this file by run_eval.py (g++ -O2 -std=c++17 -shared). Same entry points as Fable's F10a wrap.cpp,
// without the scale bench. Nothing in library/src is changed or linked into any shipped target.
#include "similarity/Descriptor.h"
using namespace sld::similarity;
extern "C" {
int sld_dims() { return kDims; }
void sld_desc (const float* mono, long long n, double rate, float* out32)
{ auto v = computeDescriptor (mono, n, rate); for (int i = 0; i < kDims; ++i) out32[i] = v[(size_t) i]; }
void* sld_index_new() { return new Index(); }
void sld_index_free (void* p) { delete (Index*) p; }
void sld_index_add (void* p, long long key, const float* v32)
{ Vec v; for (int i = 0; i < kDims; ++i) v[(size_t) i] = v32[i]; ((Index*) p)->add (key, v); }
void sld_index_finalise (void* p) { ((Index*) p)->finalise(); }
int sld_index_query (void* p, const float* q32, int k, float wt, float we, float wp, long long exclude, long long* keys, float* dist)
{
    Vec q; for (int i = 0; i < kDims; ++i) q[(size_t) i] = q32[i];
    Weights w; w.timbre = wt; w.envelope = we; w.pitch = wp;
    auto h = ((Index*) p)->query (q, k, w, exclude, -1);
    for (size_t i = 0; i < h.size(); ++i) { keys[i] = h[i].key; dist[i] = h[i].distance; }
    return (int) h.size();
}
}
