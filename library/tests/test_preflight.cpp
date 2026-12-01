// Preflight header parser (runs inside workers): T-PRE-* cases + a bounded mutation fuzz (ASan/UBSan on Linux CI).
#include "T.h"
#include "worker/Preflight.h"
#include <cstring>
#include <random>
#include <vector>

using namespace sld::worker;

namespace
{
struct Mem : ByteSource
{
    std::vector<unsigned char> b;
    std::uint64_t size() const override { return b.size(); }
    std::size_t readAt (std::uint64_t off, void* buf, std::size_t n) override
    {
        if (off >= b.size()) return 0;
        const std::size_t k = (std::size_t) std::min<std::uint64_t> (n, b.size() - off);
        std::memcpy (buf, b.data() + off, k); return k;
    }
};
void put (std::vector<unsigned char>& v, const char* s) { v.insert (v.end(), s, s + 4); }
void le (std::vector<unsigned char>& v, std::uint64_t x, int n) { for (int i = 0; i < n; ++i) v.push_back ((unsigned char) (x >> (8 * i))); }
void be (std::vector<unsigned char>& v, std::uint64_t x, int n) { for (int i = n - 1; i >= 0; --i) v.push_back ((unsigned char) (x >> (8 * i))); }

std::vector<unsigned char> wav (int tag, int ch, int rate, int bits, std::uint32_t frames, bool extensible = false, std::uint32_t declareExtra = 0,
                                bool rf64 = false, bool fmtAfterData = false)
{
    std::vector<unsigned char> v;
    const int bytes = (bits + 7) / 8; const std::uint64_t dataBytes = (std::uint64_t) frames * ch * bytes;
    put (v, rf64 ? "RF64" : "RIFF"); le (v, rf64 ? 0xFFFFFFFFu : 0, 4); put (v, "WAVE");
    if (rf64) { put (v, "ds64"); le (v, 28, 4); le (v, 0, 8); le (v, dataBytes + declareExtra, 8); le (v, frames, 8); le (v, 0, 4); }
    auto fmt = [&]
    {
        put (v, "fmt "); le (v, extensible ? 40 : 16, 4);
        le (v, extensible ? 0xFFFE : tag, 2); le (v, ch, 2); le (v, rate, 4); le (v, (std::uint64_t) rate * ch * bytes, 4); le (v, ch * bytes, 2); le (v, bits, 2);
        if (extensible)
        {
            le (v, 22, 2); le (v, bits, 2); le (v, ch == 2 ? 3 : 4, 4); le (v, tag, 2);
            const unsigned char tail[14] = { 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
            v.insert (v.end(), tail, tail + 14);
        }
    };
    if (! fmtAfterData) fmt();
    put (v, "LIST"); le (v, 4, 4); put (v, "INFO");
    put (v, "data"); le (v, rf64 ? 0xFFFFFFFFu : (std::uint32_t) (dataBytes + declareExtra), 4);
    v.insert (v.end(), (size_t) dataBytes, 0);
    if (dataBytes & 1) v.push_back (0);
    if (fmtAfterData) fmt();
    return v;
}

std::vector<unsigned char> aiff (const char* comp, int ch, double rate, int bits, std::uint32_t frames)
{
    std::vector<unsigned char> v;
    const bool aifc = comp != nullptr;
    put (v, "FORM"); be (v, 0, 4); put (v, aifc ? "AIFC" : "AIFF");
    put (v, "COMM"); be (v, aifc ? 22 : 18, 4); be (v, ch, 2); be (v, frames, 4); be (v, bits, 2);
    int e = 0; const double m = std::frexp (rate, &e);   // rate = m * 2^e, m in [0.5,1)
    be (v, (std::uint64_t) (16383 + e - 1), 2); be (v, (std::uint64_t) std::ldexp (m, 64), 8);
    if (aifc) put (v, comp);
    const std::uint64_t dataBytes = (std::uint64_t) frames * ch * ((bits + 7) / 8);
    put (v, "SSND"); be (v, 8 + dataBytes, 4); be (v, 0, 4); be (v, 0, 4);
    v.insert (v.end(), (size_t) dataBytes, 0);
    return v;
}

std::vector<unsigned char> flac (int rate, int ch, int bits, std::uint64_t frames)
{
    std::vector<unsigned char> v; put (v, "fLaC");
    v.push_back (0x80); be (v, 34, 3);                      // last metadata block, STREAMINFO
    be (v, 4096, 2); be (v, 4096, 2); be (v, 0, 3); be (v, 0, 3);
    const std::uint64_t x = ((std::uint64_t) rate << 44) | ((std::uint64_t) (ch - 1) << 41) | ((std::uint64_t) (bits - 1) << 36) | frames;
    be (v, x, 8); v.insert (v.end(), 16, 0);
    v.insert (v.end(), 64, 0);
    return v;
}

PreflightInfo pf (std::vector<unsigned char> b, PreflightLimits lim = {}) { Mem m; m.b = std::move (b); return preflight (m, lim); }
} // namespace

TEST (Preflight, WavVariants)
{
    auto a = pf (wav (1, 2, 44100, 16, 1000));
    CHECK (a.supported); CHECK_EQ (a.format, std::string ("wav")); CHECK_EQ (a.channels, 2); CHECK_EQ (a.bits, 16); CHECK_EQ (a.frames, (std::uint64_t) 1000);
    auto b = pf (wav (1, 2, 96000, 24, 333, true));
    CHECK (b.supported); CHECK (b.hasMask); CHECK_EQ (b.channelMask, (std::uint32_t) 3); CHECK_EQ (b.bits, 24); CHECK_EQ (b.frames, (std::uint64_t) 333);
    auto c = pf (wav (3, 1, 48000, 32, 100));
    CHECK (c.supported); CHECK (c.isFloat);
    auto d = pf (wav (3, 1, 48000, 64, 100));
    CHECK (! d.supported); CHECK_EQ (d.reason, std::string ("float64_not_supported"));
    auto e = pf (wav (2, 1, 48000, 4, 100));
    CHECK (! e.supported); CHECK_EQ (e.reason, std::string ("unsupported_encoding"));
    auto f = pf (wav (1, 1, 44100, 16, 100, false, 0, false, true));   // fmt after data
    CHECK (f.supported); CHECK_EQ (f.frames, (std::uint64_t) 100);
    auto g = pf (wav (1, 1, 44100, 8, 101));                            // odd data size + pad
    CHECK (g.supported); CHECK_EQ (g.frames, (std::uint64_t) 101);
}

TEST (Preflight, TruncationAndRf64)
{
    auto t = pf (wav (1, 2, 44100, 16, 1000, false, 4000));
    CHECK (! t.supported); CHECK (t.truncated); CHECK_EQ (t.reason, std::string ("truncated")); CHECK_EQ (t.framesPresent, (std::uint64_t) 1000);
    auto r = pf (wav (1, 2, 44100, 24, 500, false, 0, true));
    CHECK (r.supported); CHECK_EQ (r.format, std::string ("rf64")); CHECK_EQ (r.frames, (std::uint64_t) 500);
    auto rt = pf (wav (1, 2, 44100, 24, 500, false, 60, true));
    CHECK (rt.truncated); CHECK (! rt.supported);
    auto v = wav (1, 2, 44100, 24, 500, false, 0, true);
    std::memcpy (v.data() + 12, "junk", 4);                              // RF64 without ds64
    auto n = pf (v);
    CHECK (! n.supported); CHECK_EQ (n.reason, std::string ("rf64_without_ds64"));
}

TEST (Preflight, AiffAifcFlac)
{
    auto a = pf (aiff (nullptr, 2, 44100.0, 16, 200));
    CHECK (a.supported); CHECK_EQ (a.format, std::string ("aiff")); CHECK_EQ (a.rate, 44100.0); CHECK_EQ (a.frames, (std::uint64_t) 200);
    auto s = pf (aiff ("sowt", 1, 48000.0, 24, 10));
    CHECK (s.supported); CHECK (! s.bigEndian);
    auto f = pf (aiff ("fl32", 1, 96000.0, 32, 10));
    CHECK (f.supported); CHECK (f.isFloat);
    auto u = pf (aiff ("ulaw", 1, 8000.0, 8, 10));
    CHECK (! u.supported); CHECK_EQ (u.reason, std::string ("unsupported_encoding"));
    auto fl = pf (flac (44100, 2, 24, 123456));
    CHECK (fl.supported); CHECK_EQ (fl.channels, 2); CHECK_EQ (fl.bits, 24); CHECK_EQ (fl.rate, 44100.0); CHECK_EQ (fl.frames, (std::uint64_t) 123456);
    auto unk = pf (flac (44100, 2, 16, 0));
    CHECK (unk.supported); CHECK (unk.analysisPartial); CHECK (unk.auditionStreams);
}

TEST (Preflight, LimitsAndLongFiles)
{
    auto ch = pf (wav (1, 65, 48000, 16, 10));
    CHECK (! ch.supported); CHECK_EQ (ch.reason, std::string ("too_many_channels"));
    auto lo = pf (wav (1, 1, 800, 16, 10));
    CHECK (! lo.supported); CHECK_EQ (lo.reason, std::string ("rate_out_of_range"));
    auto hi = pf (flac (768001 & 0xFFFFF, 1, 16, 10));   // 20-bit field: largest representable is 1048575
    CHECK_EQ (hi.reason, std::string ("rate_out_of_range"));
    // 10 minutes, 10 channels, 96 kHz: analysis uses 30 s x 8 channels and is marked partial; never "corrupt"
    auto big = pf (flac (96000, 8, 24, 96000ull * 600));
    CHECK (big.supported); CHECK (big.analysisPartial); CHECK_EQ (big.analysisFrames, (std::uint64_t) 96000 * 30);
    // the analysis decode cap (256 MB of float) binds before 30 s at 768 kHz x 8 ch
    auto cap = pf (flac (768000, 8, 24, 768000ull * 60));
    CHECK (cap.supported); CHECK_EQ (cap.analysisFrames, (std::uint64_t) ((256ull << 20) / (8 * 4)));
    auto empty = pf (wav (1, 1, 44100, 16, 0));
    CHECK (! empty.supported); CHECK_EQ (empty.reason, std::string ("no_audio_frames"));
}

TEST (Preflight, HostileHeadersAreBounded)
{
    // thousands of tiny chunks: the walk stops at kMaxChunks without finding data
    std::vector<unsigned char> v; put (v, "RIFF"); le (v, 0, 4); put (v, "WAVE");
    for (int i = 0; i < 6000; ++i) { put (v, "junk"); le (v, 0, 4); }
    auto r = pf (v);
    CHECK (! r.supported); CHECK (r.headerBytesRead <= kMaxHeaderRead);
    // chunk claiming 4 GB is skipped by offset, never read
    std::vector<unsigned char> w; put (w, "RIFF"); le (w, 0, 4); put (w, "WAVE"); put (w, "junk"); le (w, 0xFFFFFFF0u, 4);
    auto r2 = pf (w);
    CHECK (! r2.supported); CHECK (r2.headerBytesRead < 64);
    auto g = pf (std::vector<unsigned char> (100, 0x41));
    CHECK_EQ (g.reason, std::string ("unrecognised_container"));
    CHECK_EQ (pf (std::vector<unsigned char> (5, 0)).reason, std::string ("too_small"));
}

TEST (Preflight, MutationFuzzNeverCrashesOrOverreads)
{
    std::vector<std::vector<unsigned char>> seeds { wav (1, 2, 44100, 16, 64), wav (1, 2, 44100, 24, 64, true), wav (1, 2, 44100, 24, 64, false, 0, true),
                                                    aiff (nullptr, 2, 44100.0, 16, 64), aiff ("sowt", 1, 48000.0, 16, 8), flac (44100, 2, 16, 64) };
    std::mt19937_64 rng (20261201);
    int supported = 0, n = 0;
    for (int it = 0; it < 30000; ++it)
    {
        auto v = seeds[(size_t) it % seeds.size()];
        const int muts = 1 + (int) (rng() % 8);
        for (int k = 0; k < muts; ++k)
        {
            const auto pos = (size_t) (rng() % v.size());
            switch (rng() % 4)
            {
                case 0: v[pos] = (unsigned char) rng(); break;
                case 1: v[pos] ^= (unsigned char) (1u << (rng() % 8)); break;
                case 2: v.resize (pos + 1); break;
                default: v[pos] = (rng() & 1) ? 0xFF : 0x00; break;
            }
            if (v.empty()) v.push_back (0);
        }
        auto r = pf (v);
        ++n; supported += r.supported;
        CHECK (r.headerBytesRead <= kMaxHeaderRead);
        if (r.supported) { CHECK (r.channels >= 1 && r.channels <= 64); CHECK (r.rate >= 1000 && r.rate <= 768000); CHECK (! r.truncated); }
    }
    sldt::note ("fuzz_cases", std::to_string (n));
    sldt::note ("fuzz_still_supported", std::to_string (supported));
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-007
TEST (Preflight, N09_007_InvalidNumbersNeverReachAConversion)
{
    auto aiffRate = [] (std::vector<unsigned char> rate10)
    {
        std::vector<unsigned char> v; put (v, "FORM"); be (v, 0, 4); put (v, "AIFF");
        put (v, "COMM"); be (v, 18, 4); be (v, 1, 2); be (v, 1, 4); be (v, 16, 2); v.insert (v.end(), rate10.begin(), rate10.end());
        put (v, "SSND"); be (v, 10, 4); be (v, 0, 4); be (v, 0, 4); v.push_back (0); v.push_back (0);
        return pf (v);
    };
    // R-007: extended exponent 0x7ffe, mantissa 0x8000000000000000 -> infinity
    auto inf = aiffRate ({ 0x7f, 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0 });
    CHECK (! inf.supported); CHECK_EQ (inf.reason, std::string ("rate_out_of_range")); CHECK_EQ (inf.analysisFrames, (std::uint64_t) 0);
    CHECK_EQ (aiffRate ({ 0x7f, 0xff, 0xc0, 0, 0, 0, 0, 0, 0, 0 }).reason, std::string ("rate_out_of_range"));   // NaN encoding
    CHECK_EQ (aiffRate ({ 0xc0, 0x0e, 0xac, 0x44, 0, 0, 0, 0, 0, 0 }).reason, std::string ("rate_out_of_range")); // -44100
    CHECK_EQ (aiffRate ({ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }).reason, std::string ("rate_out_of_range"));             // zero
    CHECK_EQ (aiffRate ({ 0x40, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }).reason, std::string ("rate_out_of_range"));  // huge
    CHECK (aiffRate ({ 0x40, 0x0e, 0xac, 0x44, 0, 0, 0, 0, 0, 0 }).supported);                                  // 44100: valid
    // RF64 data size near 2^64: offset + size must not wrap
    {
        auto v = wav (1, 2, 44100, 24, 4, false, 0, true);
        for (int i = 0; i < 8; ++i) v[20 + 8 + i] = 0xff;   // ds64 dataSize = 0xffff...ff
        auto r = pf (v);
        CHECK (! r.supported); CHECK (r.truncated || ! r.reason.empty());
    }
    // block align that disagrees with channels x bytes
    { auto v = wav (1, 2, 44100, 16, 10); v[32] = 3; CHECK_EQ (pf (v).reason, std::string ("bad_block_align")); }
    // zero channels, absurd bit depth
    { auto v = wav (1, 1, 44100, 16, 10); v[22] = 0; v[23] = 0; CHECK_EQ (pf (v).reason, std::string ("no_channels")); }
    { auto v = wav (1, 1, 44100, 16, 10); v[34] = 0xff; v[35] = 0xff; CHECK (! pf (v).supported); }
    // FLAC with rate 0 and with the maximum frame count
    CHECK_EQ (pf (flac (0, 2, 16, 10)).reason, std::string ("rate_out_of_range"));
    { auto r = pf (flac (768000, 8, 24, 0xFFFFFFFFFull)); CHECK (r.supported); CHECK (r.auditionStreams); }
}
