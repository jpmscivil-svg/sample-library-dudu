// L0b WP4: exact facts and exact duplicates END TO END - files on disk -> real leased scan workers (one deny-write open)
// -> scanner -> index. T-FACT-1 is proven on the library code in test_facts.cpp; here the same 18-case families are
// written as real files (bit-exact integer and float WAV written by hand, so no encoder rounding can blur a case) and
// read back from container_facts. T-DUP-1a: exact groups by ContentHash and by PcmId, with 0 false positives on a set
// of near-identical negatives (1 LSB, polarity, gain, 1-sample shift, swapped channels, other rate, mono vs dual-mono,
// one frame shorter, one frame longer).
#include "T.h"
#include "JuceUtil.h"
#include "scan/WorkerIdentifier.h"
#include "util/MiniJson.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
using I = std::vector<std::int32_t>;
constexpr double kPi = 3.14159265358979323846;
constexpr int SR = 48000, N = 9600;

void le (std::string& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }
// bit-exact PCM WAV: integer samples at their container width (8-bit stored unsigned, as WAV requires)
void writeIntWav (const fsys::path& p, const std::vector<I>& ch, int bits, int rate = SR)
{
    const int nch = (int) ch.size(), bps = bits / 8; const auto frames = ch[0].size();
    std::string d;
    for (size_t i = 0; i < frames; ++i)
        for (int c = 0; c < nch; ++c)
            le (d, bits == 8 ? (std::uint64_t) (std::uint8_t) (ch[(size_t) c][i] + 128) : (std::uint64_t) (std::uint32_t) ch[(size_t) c][i], bps);
    std::string h = "RIFF"; le (h, 36 + d.size(), 4); h += "WAVEfmt "; le (h, 16, 4); le (h, 1, 2); le (h, (std::uint64_t) nch, 2);
    le (h, (std::uint64_t) rate, 4); le (h, (std::uint64_t) (rate * nch * bps), 4); le (h, (std::uint64_t) (nch * bps), 2); le (h, (std::uint64_t) bits, 2);
    h += "data"; le (h, d.size(), 4);
    std::ofstream (p, std::ios::binary) << h << d;
}
void writeFloatWav (const fsys::path& p, const std::vector<std::vector<float>>& ch, int rate = SR)
{
    const int nch = (int) ch.size(); const auto frames = ch[0].size();
    std::string d;
    for (size_t i = 0; i < frames; ++i) for (int c = 0; c < nch; ++c) { std::uint32_t u; std::memcpy (&u, &ch[(size_t) c][i], 4); le (d, u, 4); }
    std::string h = "RIFF"; le (h, 50 + d.size(), 4); h += "WAVEfmt "; le (h, 18, 4); le (h, 3, 2); le (h, (std::uint64_t) nch, 2);
    le (h, (std::uint64_t) rate, 4); le (h, (std::uint64_t) (rate * nch * 4), 4); le (h, (std::uint64_t) (nch * 4), 2); le (h, 32, 2); le (h, 0, 2);
    h += "fact"; le (h, 4, 4); le (h, frames, 4);
    h += "data"; le (h, d.size(), 4);
    std::ofstream (p, std::ios::binary) << h << d;
}
std::vector<double> tone() { std::vector<double> t (N); for (int i = 0; i < N; ++i) t[(size_t) i] = 0.5 * std::sin (2 * kPi * 440.0 * i / SR) + 0.2 * std::sin (2 * kPi * 1234.5 * i / SR); return t; }
I quant (const std::vector<double>& x, int bits) { I v (x.size()); const double s = std::ldexp (1.0, bits - 1); for (size_t i = 0; i < x.size(); ++i) v[i] = (std::int32_t) std::clamp (std::llround (x[i] * s), (long long) -s, (long long) s - 1); return v; }
I shl (I v, int b) { for (auto& s : v) s = (std::int32_t) ((std::uint32_t) s << b); return v; }

struct World
{
    fsys::path base, src;
    fs::RootRegistry reg; store::Index idx;
    explicit World (const char* name) : base (sldt::tempDir (name)), src (base / "Src")
    {
        fsys::create_directories (base / "Data"); fsys::create_directories (src);
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    }
    scan::ScanReport scan()
    {
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (idx.open (reg, "data").ok);
        fs::SafeWriter w (reg);
        worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data");
        scan::WorkerIdentifier id (pool);
        scan::Scanner sc (idx, reg, id);
        auto r = sc.scanRoot ("src", { 2, 8 });
        sldt::note ("scan", "completed=" + std::to_string (r.completed) + " identified=" + std::to_string (r.identified) + " unsupported=" + std::to_string (r.unsupported)
                    + " failed=" + std::to_string (r.failed) + " quarantined=" + std::to_string (r.quarantined) + " error=" + r.error);
        CHECK (pool.liveCount() <= 2);
        return r;
    }
    mj::Value facts (const std::string& rel)
    {
        std::vector<store::Row> rows;
        idx.db().query ("SELECT c.json FROM files f JOIN container_facts c ON c.content_hash = f.content_hash WHERE f.root_id = 'src' AND f.rel_path = ?", { rel }, rows);
        mj::Value v; std::string e;
        if (rows.size() != 1 || ! mj::parse (std::get<std::string> (rows[0][0]), v, e)) { sldt::note ("no_facts", rel); return mj::Value::null(); }
        return v;
    }
    std::string pcm (const std::string& rel)
    {
        std::vector<store::Row> rows; idx.db().query ("SELECT pcm_id FROM files WHERE root_id = 'src' AND rel_path = ?", { rel }, rows);
        return rows.size() == 1 && std::holds_alternative<std::string> (rows[0][0]) ? std::get<std::string> (rows[0][0]) : std::string ("<none>");
    }
};
std::string str (const mj::Value& o, const char* k) { auto& v = o.get (k); return v.type == mj::Type::String ? v.s : std::string ("<missing>"); }
std::int64_t num (const mj::Value& o, const char* k) { auto& v = o.get (k); return v.type == mj::Type::Int ? v.i : -999; }
bool flag (const mj::Value& o, const char* k) { auto& v = o.get (k); return v.type == mj::Type::Bool && v.b; }
std::int64_t at (const mj::Value& o, const char* k, size_t i) { auto& v = o.get (k); return v.type == mj::Type::Array && i < v.a.size() ? (v.a[i].type == mj::Type::Bool ? (std::int64_t) v.a[i].b : v.a[i].i) : -999; }
size_t len (const mj::Value& o, const char* k) { auto& v = o.get (k); return v.type == mj::Type::Array ? v.a.size() : 999; }
} // namespace

TEST (ScanFacts, TFact1_EndToEndThroughRealWorkersAndTheScanner)
{
    World w ("scanfacts");
    const auto t = tone(); const auto q16 = quant (t, 16);
    const auto d = w.src;
    fsys::create_directories (d / "Grid"); fsys::create_directories (d / "Float"); fsys::create_directories (d / "Channels"); fsys::create_directories (d / "Level");
    writeIntWav (d / "Grid/g16in24.wav", { shl (q16, 8) }, 24);                                      // 1
    { auto late = shl (q16, 8); late[late.size() - 10] += 1; writeIntWav (d / "Grid/late24.wav", { late }, 24); }   // 2
    {
        std::mt19937 rng (5); std::normal_distribution<double> nd (0, 2.0 / (1 << 23));
        auto x = t; for (auto& s : x) s += nd (rng);
        writeIntWav (d / "Grid/full24.wav", { quant (x, 24) }, 24);                                   // 3
    }
    writeIntWav (d / "Grid/b8.wav", { quant (t, 8) }, 8);                                             // 4
    writeIntWav (d / "Grid/b16.wav", { q16 }, 16);                                                    // 5
    writeIntWav (d / "Grid/g24in32.wav", { shl (quant (t, 24), 8) }, 32);                             // 6
    { std::vector<float> f (q16.size()); for (size_t i = 0; i < f.size(); ++i) f[i] = (float) q16[i] / 32768.0f; writeFloatWav (d / "Float/on16.wav", { f }); }   // 7
    { std::vector<float> f (t.size()); for (size_t i = 0; i < f.size(); ++i) f[i] = (float) t[i]; writeFloatWav (d / "Float/free.wav", { f }); }                  // 8
    writeIntWav (d / "Level/silence24.wav", { I (N, 0) }, 24);                                        // 9
    const auto q = shl (q16, 8);
    writeIntWav (d / "Channels/identical.wav", { q, q }, 24);                                         // 10
    { I n (q.size()); for (size_t i = 0; i < q.size(); ++i) n[i] = -q[i]; writeIntWav (d / "Channels/inverted.wav", { q, n }, 24); }                          // 11
    { I g (q.size()); for (size_t i = 0; i < q.size(); ++i) g[i] = (std::int32_t) std::llround (0.9 * q[i]); writeIntWav (d / "Channels/gain.wav", { q, g }, 24); }   // 12
    { I s (q.size()); for (size_t i = 1; i < q.size(); ++i) s[i] = q[i - 1]; s[0] = q.back(); writeIntWav (d / "Channels/shift.wav", { q, s }, 24); }         // 13
    writeIntWav (d / "Channels/silentR.wav", { q, I (q.size(), 0) }, 24);                             // 14
    { std::vector<double> c (t.size()); for (size_t i = 0; i < t.size(); ++i) c[i] = std::clamp (t[i] * 3, -0.6, 0.6); writeIntWav (d / "Level/clipped.wav", { quant (c, 24) }, 24); }   // 15
    {
        std::vector<double> sq (t.size()); for (size_t i = 0; i < t.size(); ++i) sq[i] = 0.5 * (std::sin (2 * kPi * 100 * (double) i / SR) >= 0 ? 1 : -1);
        writeIntWav (d / "Level/square.wav", { quant (sq, 16) }, 16);                                 // 16
    }
    {
        std::vector<double> alt (t.size(), 0.0); const double v[] = { 0.99, -0.99, 0.99, -0.99, 0.99, -0.99 };
        for (int i = 0; i < 6; ++i) alt[(size_t) (1000 + i)] = v[i];
        writeIntWav (d / "Level/alternating.wav", { quant (alt, 24) }, 24);                           // 17
    }
    { std::vector<double> qq (t.size()); for (size_t i = 0; i < t.size(); ++i) qq[i] = t[i] * 1e-4; writeIntWav (d / "Level/quiet.wav", { quant (qq, 24) }, 24); }   // 18

    const auto r = w.scan();
    CHECK (r.completed); CHECK_EQ (r.identified, 18); CHECK_EQ (r.failed + r.unsupported + r.quarantined, 0);
    CHECK_EQ (w.idx.db().scalarInt ("SELECT count(*) FROM container_facts").value_or (-1), 18);

    auto f = w.facts ("Grid/g16in24.wav"); CHECK_EQ (str (f, "grid"), std::string ("16-bit grid in 24-bit container"));
    f = w.facts ("Grid/late24.wav");       CHECK_EQ (str (f, "grid"), std::string ("full"));
    f = w.facts ("Grid/full24.wav");       CHECK_EQ (str (f, "grid"), std::string ("full"));
    f = w.facts ("Grid/b8.wav");           CHECK_EQ (str (f, "grid"), std::string ("full")); CHECK_EQ (num (f, "container_bits"), 8);
    f = w.facts ("Grid/b16.wav");          CHECK_EQ (str (f, "grid"), std::string ("full")); CHECK_EQ (num (f, "container_bits"), 16);
    f = w.facts ("Grid/g24in32.wav");      CHECK_EQ (str (f, "grid"), std::string ("24-bit grid in 32-bit container"));
    f = w.facts ("Float/on16.wav");        CHECK_EQ (str (f, "grid"), std::string ("float")); CHECK (flag (f, "exact_on_16bit_grid"));
    f = w.facts ("Float/free.wav");        CHECK_EQ (str (f, "grid"), std::string ("float")); CHECK (! flag (f, "exact_on_16bit_grid"));
    f = w.facts ("Level/silence24.wav");   CHECK_EQ (str (f, "grid"), std::string ("digital silence")); CHECK (flag (f, "digital_silence")); CHECK_EQ (num (f, "grid_bits_used"), 0);
    f = w.facts ("Channels/identical.wav"); CHECK (flag (f, "identical_channels")); CHECK (! flag (f, "inverted_copy"));
    f = w.facts ("Channels/inverted.wav"); CHECK (! flag (f, "identical_channels")); CHECK (flag (f, "inverted_copy"));
    f = w.facts ("Channels/gain.wav");     CHECK (! flag (f, "identical_channels"));
    f = w.facts ("Channels/shift.wav");    CHECK (! flag (f, "identical_channels"));
    f = w.facts ("Channels/silentR.wav");  CHECK_EQ (len (f, "silent_channels"), (size_t) 1); CHECK_EQ (at (f, "silent_channels", 0), 1); CHECK (! flag (f, "identical_channels"));
    f = w.facts ("Level/clipped.wav");     CHECK_EQ (at (f, "at_full_scale", 0), 0); CHECK (at (f, "flat_top_runs", 0) > 0);
    f = w.facts ("Level/square.wav");      CHECK_EQ (at (f, "at_full_scale", 0), 0);
    f = w.facts ("Level/alternating.wav"); CHECK_EQ (at (f, "flat_top_runs", 0), 0);
    f = w.facts ("Level/quiet.wav");       CHECK_EQ (len (f, "silent_channels"), (size_t) 0);
}

TEST (ScanFacts, TDup1a_ExactGroupsAcrossFormatsAndContainersWithNoFalsePositives)
{
    World w ("scandup");
    const auto d = w.src;
    for (auto s : { "A", "B", "C", "Neg" }) fsys::create_directories (d / s);
    // genre-neutral source: a pitched two-channel pad
    std::vector<float> l (N), r (N);
    for (int i = 0; i < N; ++i)
    {
        l[(size_t) i] = (float) std::round (0.4 * std::sin (2 * kPi * 261.63 * i / SR) * 32767) / 32768.0f;
        r[(size_t) i] = (float) std::round (0.3 * std::sin (2 * kPi * 329.63 * i / SR + 0.5) * 32767) / 32768.0f;
    }
    sldj::writeAudio (jf (d / "A/pad.wav"), { l, r }, SR, 24);
    fsys::copy_file (d / "A/pad.wav", d / "B/pad-copy.wav");                                          // same bytes
    fsys::copy_file (d / "A/pad.wav", d / "C/pad-renamed.wav");                                       // same bytes
    sldj::writeAudio (jf (d / "A/pad.aif"), { l, r }, SR, 24, "aiff");                                // same audio, other container
    sldj::writeAudio (jf (d / "B/pad.flac"), { l, r }, SR, 24, "flac");
    // negatives: each differs from the pad's audio in exactly one way
    auto lsb = l; lsb[4000] += 1.0f / 8388608.0f;                     sldj::writeAudio (jf (d / "Neg/lsb.wav"), { lsb, r }, SR, 24);
    std::vector<float> nl (l), nr (r); for (auto& s : nl) s = -s; for (auto& s : nr) s = -s;
                                                                      sldj::writeAudio (jf (d / "Neg/polarity.wav"), { nl, nr }, SR, 24);
    std::vector<float> gl (l), gr (r); for (auto& s : gl) s *= 0.999f; for (auto& s : gr) s *= 0.999f;
                                                                      sldj::writeAudio (jf (d / "Neg/gain.wav"), { gl, gr }, SR, 24);
    std::vector<float> sl (N, 0.0f), sr (N, 0.0f); for (int i = 1; i < N; ++i) { sl[(size_t) i] = l[(size_t) i - 1]; sr[(size_t) i] = r[(size_t) i - 1]; }
                                                                      sldj::writeAudio (jf (d / "Neg/shift.wav"), { sl, sr }, SR, 24);
    sldj::writeAudio (jf (d / "Neg/swapped.wav"), { r, l }, SR, 24);
    sldj::writeAudio (jf (d / "Neg/rate44.wav"), { l, r }, 44100, 24);
    sldj::writeAudio (jf (d / "Neg/mono.wav"), { l }, SR, 24);
    sldj::writeAudio (jf (d / "Neg/dualmono.wav"), { l, l }, SR, 24);
    std::vector<float> tl (l.begin(), l.end() - 1), tr (r.begin(), r.end() - 1);
                                                                      sldj::writeAudio (jf (d / "Neg/shorter.wav"), { tl, tr }, SR, 24);
    auto xl = l, xr = r; xl.push_back (0.0f); xr.push_back (0.0f);    sldj::writeAudio (jf (d / "Neg/longer-tail.wav"), { xl, xr }, SR, 24);

    const auto rep = w.scan();
    CHECK (rep.completed); CHECK_EQ (rep.identified, 15); CHECK_EQ (rep.failed + rep.unsupported + rep.quarantined, 0);

    // by ContentHash: exactly one group, the three byte-identical files
    const auto byHash = w.idx.exactGroups (false, 100);
    CHECK_EQ (byHash.size(), (size_t) 1);
    if (! byHash.empty())
    {
        auto m = byHash[0].members; std::sort (m.begin(), m.end());
        CHECK_EQ (m.size(), (size_t) 3);
        if (m.size() == 3) { CHECK_EQ (m[0], std::string ("src:A/pad.wav")); CHECK_EQ (m[1], std::string ("src:B/pad-copy.wav")); CHECK_EQ (m[2], std::string ("src:C/pad-renamed.wav")); }
    }
    // by PcmId: exactly one group, the three copies + AIFF + FLAC; no negative joins it or forms a group of its own
    const auto byPcm = w.idx.exactGroups (true, 100);
    CHECK_EQ (byPcm.size(), (size_t) 1);
    if (! byPcm.empty())
    {
        auto m = byPcm[0].members; std::sort (m.begin(), m.end());
        CHECK_EQ (m.size(), (size_t) 5);
        for (auto& x : m) CHECK (x.rfind ("src:Neg/", 0) != 0);
        sldt::note ("pcm_group", std::to_string (m.size()) + " members");
    }
    // every negative has a PcmId of its own (0 false positives)
    std::map<std::string, std::string> seen;
    for (auto n : { "lsb", "polarity", "gain", "shift", "swapped", "rate44", "mono", "dualmono", "shorter", "longer-tail" })
    {
        const auto p = w.pcm (std::string ("Neg/") + n + ".wav");
        CHECK (p != "<none>"); CHECK (p != w.pcm ("A/pad.wav"));
        CHECK (seen.find (p) == seen.end());
        seen[p] = n;
    }
    CHECK_EQ (seen.size(), (size_t) 10);
    // groups are bounded and paginated
    std::vector<store::DuplicateGroup> page;
    store::GroupPage gp; gp.limit = 1; gp.memberLimit = 2;
    CHECK (w.idx.exactGroups (true, gp, page).ok);
    CHECK_EQ (page.size(), (size_t) 1);
    if (! page.empty()) { CHECK_EQ (page[0].total, 5); CHECK_EQ (page[0].members.size(), (size_t) 2); }
    gp.offset = 1; CHECK (w.idx.exactGroups (true, gp, page).ok); CHECK (page.empty());
    gp.limit = 0;  CHECK (! w.idx.exactGroups (true, gp, page).ok);
}
