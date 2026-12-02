#include "Corpus.h"
#include "sd/Sha256.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <fstream>
#include <random>

namespace fsys = std::filesystem;
namespace sldc
{
namespace
{
// Integer-only generation: std::mt19937_64 output is specified bit-for-bit by the standard, distributions and libm are
// not, so neither is used. The same Spec gives the same bytes on Windows and Linux.
struct Rng
{
    std::mt19937_64 g;
    explicit Rng (std::uint64_t s) : g (s) {}
    std::uint64_t u() { return g(); }
    int below (int n) { return (int) (u() % (std::uint64_t) n); }
    bool chance (double p) { return (double) (u() >> 11) * (1.0 / 9007199254740992.0) < p; }
};

fsys::path U (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
fsys::path P (const std::string& root, const std::string& rel) { return U (root) / U (rel); }
std::string hex (const std::string& bytes) { sd::Sha256 h; h.update (bytes.data(), bytes.size()); return h.finishHex(); }
void le (std::string& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }
void be (std::string& b, std::uint64_t v, int n) { for (int i = n - 1; i >= 0; --i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }

struct Audio { int rate = 48000, channels = 1, bits = 16; bool isFloat = false; std::vector<std::vector<std::int32_t>> ch; };   // samples at their bit depth

std::string wav (const Audio& a)
{
    const int bps = a.isFloat ? 4 : a.bits / 8, nch = a.channels; const auto frames = a.ch[0].size();
    std::string d; d.reserve (frames * (size_t) (nch * bps));
    for (size_t i = 0; i < frames; ++i)
        for (int c = 0; c < nch; ++c)
        {
            const std::int32_t s = a.ch[(size_t) c][i];
            if (a.isFloat) { const float f = (float) s / 8388608.0f; std::uint32_t u; std::memcpy (&u, &f, 4); le (d, u, 4); }
            else if (a.bits == 8) le (d, (std::uint8_t) (s + 128), 1);
            else le (d, (std::uint32_t) s, bps);
        }
    std::string h = "RIFF"; le (h, (a.isFloat ? 50 : 36) + d.size(), 4); h += "WAVEfmt ";
    le (h, a.isFloat ? 18 : 16, 4); le (h, a.isFloat ? 3 : 1, 2); le (h, (std::uint64_t) nch, 2); le (h, (std::uint64_t) a.rate, 4);
    le (h, (std::uint64_t) (a.rate * nch * bps), 4); le (h, (std::uint64_t) (nch * bps), 2); le (h, (std::uint64_t) (a.isFloat ? 32 : a.bits), 2);
    if (a.isFloat) { le (h, 0, 2); h += "fact"; le (h, 4, 4); le (h, frames, 4); }
    h += "data"; le (h, d.size(), 4);
    return h + d;
}
// 80-bit IEEE extended for the integer rates used here
std::string ext80 (std::uint32_t v)
{
    std::string r; if (v == 0) return std::string (10, '\0');
    int e = 31; while (! (v & 0x80000000u)) { v <<= 1; --e; }
    be (r, (std::uint64_t) (16383 + e), 2); be (r, (std::uint64_t) v << 32, 8);
    return r;
}
std::string aiff (const Audio& a)
{
    const int bps = a.bits / 8, nch = a.channels; const auto frames = a.ch[0].size();
    std::string d; d.reserve (frames * (size_t) (nch * bps));
    for (size_t i = 0; i < frames; ++i) for (int c = 0; c < nch; ++c) be (d, (std::uint32_t) a.ch[(size_t) c][i], bps);
    std::string comm; be (comm, (std::uint64_t) nch, 2); be (comm, frames, 4); be (comm, (std::uint64_t) a.bits, 2); comm += ext80 ((std::uint32_t) a.rate);
    std::string body = "AIFF";
    body += "COMM"; be (body, comm.size(), 4); body += comm;
    body += "SSND"; be (body, d.size() + 8, 4); be (body, 0, 4); be (body, 0, 4); body += d;
    std::string f = "FORM"; be (f, body.size(), 4); return f + body;
}
// audio identity as the tests understand it: rate, channels, domain and the samples left-justified to 32 bits
std::string audioKey (const Audio& a)
{
    std::string k = std::to_string (a.rate) + "|" + std::to_string (a.channels) + "|" + (a.isFloat ? "F32" : a.bits == 24 ? "I24" : "I32") + "|";
    std::string s; s.reserve (a.ch[0].size() * (size_t) a.channels * 4);
    const int shift = a.isFloat ? 0 : 32 - a.bits;
    for (size_t i = 0; i < a.ch[0].size(); ++i) for (int c = 0; c < a.channels; ++c) le (s, (std::uint32_t) a.ch[(size_t) c][i] << shift, 4);
    return k + hex (s);
}
Audio make (Rng& r, const Spec& sp)
{
    Audio a;
    const int kinds[] = { 16, 16, 24, 24, 8, 32, 0 };   // 0 = 32-bit float (samples on the 24-bit grid)
    const int k = kinds[r.below (7)];
    a.isFloat = k == 0; a.bits = a.isFloat ? 24 : k;
    a.rate = (r.u() & 1) ? 48000 : 44100; a.channels = 1 + r.below (2);
    const int frames = sp.minFrames + r.below (std::max (1, sp.maxFrames - sp.minFrames + 1));
    const std::int64_t full = std::int64_t (1) << (a.bits - 1);
    const std::int64_t amp = full / 4 + (std::int64_t) (r.u() % (std::uint64_t) (full / 2));
    a.ch.assign ((size_t) a.channels, std::vector<std::int32_t> ((size_t) frames));
    for (int c = 0; c < a.channels; ++c)
    {
        // integer triangle oscillator + small LCG noise + linear decay: pitched, percussive or noisy material
        const std::uint32_t step = 0x01000000u + (std::uint32_t) (r.u() % 0x20000000u);
        const std::int64_t noise = (r.u() & 3) == 0 ? amp / 2 : amp / 64 + 1;
        std::uint32_t ph = (std::uint32_t) r.u(), lcg = (std::uint32_t) r.u();
        for (int i = 0; i < frames; ++i)
        {
            ph += step; lcg = lcg * 1664525u + 1013904223u;
            const std::int64_t tri = (ph & 0x80000000u) ? (std::int64_t) (0xFFFFFFFFu - ph) - 0x40000000 : (std::int64_t) ph - 0x40000000;   // +-2^30
            std::int64_t v = tri * amp / 0x40000000 + ((std::int64_t) (lcg >> 1) - 0x40000000) * noise / 0x40000000;
            v = v * (frames - i) / frames;
            a.ch[(size_t) c][(size_t) i] = (std::int32_t) std::clamp<std::int64_t> (v, -full, full - 1);
        }
    }
    return a;
}
bool put (const std::string& root, const std::string& rel, const std::string& bytes, std::string& error)
{
    const auto p = P (root, rel);
    std::error_code ec; fsys::create_directories (p.parent_path(), ec);
    if (ec) { error = "mkdir:" + rel + ":" + ec.message(); return false; }
    std::ofstream o (p, std::ios::binary | std::ios::trunc);
    o.write (bytes.data(), (std::streamsize) bytes.size());
    if (! o) { error = "write:" + rel; return false; }
    return true;
}
const char* kStems[] = { "tone", "hit", "pad", "voice", "pluck", "noise", "swell", "click", "drone", "bell", "bow", "breath" };
const char* kNonAscii[] = { "Se\xC3" "\xB1" "al", "\xE5" "\xA3" "\xB0", "\xCE" "\xA9" "mega", "caf\xC3" "\xA9", "\xD0" "\x9F" "\xD1" "\x80" "\xD0" "\xB8" "\xD0" "\xB2" "\xD0" "\xB5" "\xD1" "\x82", "\xC3" "\xBC" "-\xC3" "\xB6" };
} // namespace

std::string Manifest::digest() const
{
    auto e = entries; std::sort (e.begin(), e.end(), [] (const Entry& a, const Entry& b) { return a.rel < b.rel; });
    sd::Sha256 h;
    for (auto& x : e) { const auto line = x.rel + "\t" + std::to_string (x.size) + "\t" + x.sha256 + "\t" + x.audioKey + "\t" + x.kind + "\n"; h.update (line.data(), line.size()); }
    return h.finishHex();
}

std::string Manifest::toJson() const
{
    auto esc = [] (const std::string& s) { std::string o; for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; } return o; };
    std::string j = "{\"format\":\"sld-corpus-manifest\",\"digest\":\"" + digest() + "\",\"total_bytes\":" + std::to_string (totalBytes) + ",\"entries\":[";
    for (size_t i = 0; i < entries.size(); ++i)
    {
        auto& x = entries[i];
        j += (i ? ",\n" : "\n") + std::string ("{\"rel\":\"") + esc (x.rel) + "\",\"size\":" + std::to_string (x.size) + ",\"sha256\":\"" + x.sha256
             + "\",\"audio_key\":\"" + x.audioKey + "\",\"kind\":\"" + x.kind + "\"}";
    }
    return j + "]}\n";
}

bool synthetic (const std::string& root, const Spec& sp, Manifest& out, std::string& error)
{
    out = {};
    Rng r (sp.seed);
    struct Orig { Audio a; std::string rel, bytes; bool isAiff; };
    std::vector<size_t> origIdx;   // entries that are originals with their audio kept compactly (only the most recent few)
    std::vector<Orig> recent;      // a bounded window of originals the copies draw from (keeps memory flat at 100 k)
    const auto dirFor = [&] (int leaf)
    {
        std::string d;
        int x = leaf;
        for (int lv = 0; lv < sp.depth; ++lv) { d = "g" + std::to_string (x % sp.fanout) + (d.empty() ? "" : "/" + d); x /= sp.fanout; }
        return d;
    };
    int written = 0, leaf = 0, inLeaf = 0;
    auto add = [&] (const std::string& rel, const std::string& bytes, const std::string& key, const char* kind)
    {
        if (! put (root, rel, bytes, error)) return false;
        out.entries.push_back ({ rel, (std::uint64_t) bytes.size(), hex (bytes), key, kind });
        out.totalBytes += bytes.size();
        if (++inLeaf >= sp.perDir) { inLeaf = 0; ++leaf; }
        ++written;
        return true;
    };
    while (written < sp.files)
    {
        const std::string dir = dirFor (leaf);
        const std::string stem = std::string (kStems[r.below (12)]) + "_" + std::to_string (written);
        const bool canCopy = ! recent.empty();
        const auto roll = (double) (r.u() >> 11) * (1.0 / 9007199254740992.0);
        double acc = 0;
        if (canCopy && roll < (acc += sp.byteCopies))
        {
            auto& o = recent[(size_t) r.below ((int) recent.size())];
            const auto name = o.rel.substr (o.rel.rfind ('/') + 1);
            const auto rel = dir + "/" + name;
            if (std::find_if (out.entries.begin() + (std::ptrdiff_t) std::max<size_t> (out.entries.size(), 64) - 64, out.entries.end(), [&] (const Entry& e) { return e.rel == rel; }) == out.entries.end()
                && ! fsys::exists (P (root, rel)))
            { if (! add (rel, o.bytes, audioKey (o.a), "byte_copy")) return false; continue; }
        }
        else if (canCopy && roll < (acc += sp.renamedCopies))
        {
            auto& o = recent[(size_t) r.below ((int) recent.size())];
            if (! add (dir + "/" + stem + "-renamed" + (o.isAiff ? ".aif" : ".wav"), o.bytes, audioKey (o.a), "renamed_copy")) return false;
            continue;
        }
        else if (canCopy && roll < (acc += sp.crossContainer))
        {
            auto& o = recent[(size_t) r.below ((int) recent.size())];
            if (! o.a.isFloat && (o.a.bits == 16 || o.a.bits == 24))
            {
                if (! add (dir + "/" + stem + (o.isAiff ? "-as.wav" : "-as.aif"), o.isAiff ? wav (o.a) : aiff (o.a), audioKey (o.a), "cross_container")) return false;
                continue;
            }
        }
        else if (canCopy && roll < (acc += sp.nearNeighbours))
        {
            auto a = recent[(size_t) r.below ((int) recent.size())].a;
            auto& s = a.ch[0][(size_t) r.below ((int) a.ch[0].size())];
            const std::int32_t mx = (std::int32_t) ((std::int64_t (1) << (a.bits - 1)) - 1);
            s = s < mx ? s + 1 : s - 1;                                                     // exactly one LSB in one sample
            if (! add (dir + "/" + stem + "-near.wav", wav (a), audioKey (a), "near_neighbour")) return false;
            continue;
        }
        // an original
        Orig o; o.a = make (r, sp);
        o.isAiff = ! o.a.isFloat && o.a.bits != 8 && o.a.bits != 32 && r.below (4) == 0;
        std::string name = stem;
        if (sp.nonAsciiNames && r.below (25) == 0) name = std::string (kNonAscii[r.below (6)]) + "_" + name;
        o.rel = dir + "/" + name + (o.isAiff ? ".aif" : ".wav");
        o.bytes = o.isAiff ? aiff (o.a) : wav (o.a);
        if (! add (o.rel, o.bytes, audioKey (o.a), "original")) return false;
        if (recent.size() < 64) recent.push_back (std::move (o));
        else recent[(size_t) r.below (64)] = std::move (o);
    }
    // a few non-audio files the scanner must ignore
    if (! put (root, "readme.txt", "synthetic corpus, seed " + std::to_string (sp.seed) + "\n", error)) return false;
    out.entries.push_back ({ "readme.txt", 0, "", "", "other" });
    out.entries.back().size = (std::uint64_t) fsys::file_size (P (root, "readme.txt"));
    std::ifstream in (P (root, "readme.txt"), std::ios::binary); std::string b ((std::istreambuf_iterator<char> (in)), {}); out.entries.back().sha256 = hex (b);
    return true;
}

// ------------------------------------------------------------------------------------------------------ hostile (T-DEC-3)
namespace
{
std::string wavHeader (int fmt, int ch, std::uint32_t rate, int bits, std::uint32_t dataBytes, int blockAlign = -1)
{
    std::string h = "RIFF"; le (h, 36 + dataBytes, 4); h += "WAVEfmt "; le (h, 16, 4); le (h, (std::uint64_t) fmt, 2); le (h, (std::uint64_t) ch, 2);
    le (h, rate, 4); const int ba = blockAlign >= 0 ? blockAlign : ch * ((bits + 7) / 8); le (h, (std::uint64_t) rate * (std::uint64_t) ba, 4); le (h, (std::uint64_t) ba, 2); le (h, (std::uint64_t) bits, 2);
    h += "data"; le (h, dataBytes, 4); return h;
}
struct Bits { std::string b; int nbits = 0; void put (std::uint64_t v, int n) { for (int i = n - 1; i >= 0; --i) { if (nbits % 8 == 0) b.push_back (0); if ((v >> i) & 1) b.back() |= (char) (0x80 >> (nbits % 8)); ++nbits; } } };
std::string flacHeader (std::uint32_t rate, int ch, int bits, std::uint64_t total)
{
    Bits s; s.put (4096, 16); s.put (4096, 16); s.put (0, 24); s.put (0, 24); s.put (rate, 20); s.put ((std::uint64_t) (ch - 1), 3); s.put ((std::uint64_t) (bits - 1), 5); s.put (total, 36);
    std::string h = "fLaC"; h.push_back ((char) 0x80); be (h, 34, 3); h += s.b; h += std::string (16, '\0'); return h;
}
std::string randomBytes (std::mt19937_64& g, size_t n) { std::string s (n, '\0'); for (auto& c : s) c = (char) g(); return s; }
} // namespace

bool hostile (const std::string& root, std::vector<Hostile>& out, std::string& error, int mutated)
{
    out.clear();
    std::mt19937_64 g (3141592653ull);
    auto add = [&] (const std::string& rel, const std::string& bytes, const char* expect, const char* what) { out.push_back ({ rel, expect, what }); return put (root, rel, bytes, error); };
    Audio ok; ok.rate = 48000; ok.channels = 2; ok.bits = 16; ok.ch.assign (2, std::vector<std::int32_t> (480));
    for (int i = 0; i < 480; ++i) { ok.ch[0][(size_t) i] = (i * 97) % 20000 - 10000; ok.ch[1][(size_t) i] = (i * 53) % 16000 - 8000; }
    const auto valid = wav (ok);
    bool b = true;
    b &= add ("Containers/empty.wav", "", "rejected", "zero bytes");
    b &= add ("Containers/tiny.wav", "RIFF\x01", "rejected", "five bytes");
    b &= add ("Containers/random.wav", randomBytes (g, 4096), "rejected", "random bytes");
    b &= add ("Containers/random.aif", randomBytes (g, 4096), "rejected", "random bytes");
    b &= add ("Containers/random.flac", "fLaC" + randomBytes (g, 4096), "rejected", "FLAC magic then random bytes");
    b &= add ("Headers/truncated.wav", wavHeader (1, 2, 48000, 16, 400000) + std::string (400, '\x11" "'), "rejected", "data chunk claims 100000 frames, 100 present");
    b &= add ("Headers/lying-size.wav", wavHeader (1, 2, 48000, 16, 0xFFFFFFF0u) + std::string (1000, '\x22" "'), "any", "data size 4 GB");
    {
        std::string v = "RIFF"; le (v, 0, 4); v += "WAVE"; for (int i = 0; i < 6000; ++i) { v += "junk"; le (v, 0, 4); }
        b &= add ("Headers/junk-chunks.wav", v, "rejected", "6000 empty chunks, no fmt/data");
        std::string w = "RIFF"; le (w, 0, 4); w += "WAVE"; w += "junk"; le (w, 0xFFFFFFF0u, 4); w += std::string (64, '\0');
        b &= add ("Headers/huge-chunk.wav", w, "rejected", "chunk claiming 4 GB");
    }
    b &= add ("Headers/channels-65535.wav", wavHeader (1, 65535, 48000, 16, 65535 * 2 * 4) + std::string (65535 * 8, '\0'), "rejected", "65535 channels");
    b &= add ("Headers/channels-0.wav", wavHeader (1, 0, 48000, 16, 64) + std::string (64, '\0'), "rejected", "0 channels");
    b &= add ("Headers/rate-0.wav", wavHeader (1, 2, 0, 16, 64) + std::string (64, '\0'), "rejected", "sample rate 0");
    b &= add ("Headers/rate-4G.wav", wavHeader (1, 2, 0xFFFFFFFFu, 16, 64) + std::string (64, '\0'), "rejected", "sample rate 4294967295");
    b &= add ("Headers/bits-0.wav", wavHeader (1, 2, 48000, 0, 64, 4) + std::string (64, '\0'), "rejected", "0 bits");
    b &= add ("Headers/bits-12.wav", wavHeader (1, 1, 48000, 12, 64) + std::string (64, '\0'), "any", "12-bit PCM");
    b &= add ("Headers/blockalign-0.wav", wavHeader (1, 2, 48000, 16, 64, 0) + std::string (64, '\0'), "any", "block align 0");
    b &= add ("Headers/no-frames.wav", wavHeader (1, 2, 48000, 16, 0), "rejected", "valid header, zero frames");
    b &= add ("Headers/odd-data.wav", wavHeader (1, 2, 48000, 16, 63) + std::string (63, '\x33" "'), "any", "data not a multiple of the block");
    b &= add ("Encodings/adpcm.wav", wavHeader (2, 1, 48000, 4, 256) + std::string (256, '\x44" "'), "rejected", "MS ADPCM");
    b &= add ("Encodings/float64.wav", wavHeader (3, 1, 48000, 64, 512) + std::string (512, '\0'), "rejected", "64-bit float");
    {
        std::string h = "RIFF"; le (h, 60 + 64, 4); h += "WAVEfmt "; le (h, 40, 4); le (h, 0xFFFE, 2); le (h, 2, 2); le (h, 48000, 4); le (h, 48000 * 4, 4); le (h, 4, 2); le (h, 16, 2);
        le (h, 22, 2); le (h, 16, 2); le (h, 3, 4); h += std::string ("\x99" "\x88" "\x77" "\x66" "\x55" "\x44" "\x33" "\x22" "\x11" "\x00" "\xAA" "\xBB" "\xCC" "\xDD" "\xEE" "\xFF", 16); h += "data"; le (h, 64, 4);
        b &= add ("Encodings/extensible-unknown.wav", h + std::string (64, '\0'), "rejected", "WAVE_FORMAT_EXTENSIBLE with an unknown subformat GUID");
    }
    {
        std::string d; const float vals[] = { 0.5f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), 1e30f, -0.0f };
        for (int i = 0; i < 480; ++i) { std::uint32_t u; std::memcpy (&u, &vals[i % 6], 4); le (d, u, 4); }
        b &= add ("Encodings/float-nonfinite.wav", wavHeader (3, 1, 48000, 32, (std::uint32_t) d.size()) + d, "any", "NaN, Inf and 1e30 samples");
    }
    b &= add ("Bombs/flac-2e36-samples.flac", flacHeader (768000, 8, 24, (1ull << 36) - 1) + randomBytes (g, 256), "any", "FLAC claiming 2^36 frames of 8 ch at 768 kHz");
    b &= add ("Bombs/flac-zero-rate.flac", flacHeader (0, 2, 16, 1000), "rejected", "FLAC sample rate 0");
    b &= add ("Bombs/wav-768k-64ch.wav", wavHeader (1, 64, 768000, 24, 64 * 3 * 16) + std::string (64 * 3 * 16, '\x01" "'), "any", "64 channels at 768 kHz, 16 frames");
    {
        std::string comm; be (comm, 2, 2); be (comm, 10, 4); be (comm, 16, 2); comm += "\x7F" "\xFF" + std::string (8, '\xFF');
        std::string body = "AIFFCOMM"; be (body, comm.size(), 4); body += comm; body += "SSND"; be (body, 48, 4); be (body, 0, 8); body += std::string (40, '\0');
        std::string f = "FORM"; be (f, body.size(), 4);
        b &= add ("Bombs/aiff-nan-rate.aif", f + body, "rejected", "AIFF 80-bit rate NaN");
    }
    // names and nesting: valid audio that must be identified
    b &= add ("Names/" + std::string (150, 'x') + ".wav", valid, "identified", "150-character name");
    b &= add (std::string ("Names/Se\xC3" "\xB1" "al-\xE5" "\xA3" "\xB0" "-\xCE" "\xA9" "mega-caf\xC3" "\xA9" ".wav"), valid, "identified", "non-ASCII name (NFC)");
    b &= add ("Names/UPPER.WAV", valid, "identified", "upper-case extension");
    b &= add ("Names/with space .wav", valid, "identified", "space before the extension");
    {
        std::string deep = "Deep"; for (int i = 0; i < 24; ++i) deep += "/n" + std::to_string (i);
        b &= add (deep + "/deep.wav", valid, "identified", "nested 25 levels");
    }
    b &= add ("Names/fake.wav/inside.wav", valid, "identified", "a folder named fake.wav");
    b &= add ("Names/notes.txt", "not audio", "ignored", "other extension");
#ifndef _WIN32
    b &= add ("Names/bad-\xC3\x28-utf8.wav", valid, "skipped_name", "name that is not valid UTF-8");
#endif
    b &= add ("Names/noextension", valid, "ignored", "no extension");
    // mutated valid files: whatever each becomes, it must end in a defined state without harming the scan
    const std::string seeds[] = { valid, aiff (ok), wav ([&] { Audio a = ok; a.bits = 24; for (auto& c : a.ch) for (auto& s : c) s *= 256; return a; }()),
                                  wav ([&] { Audio a = ok; a.isFloat = true; for (auto& c : a.ch) for (auto& s : c) s *= 256; return a; }()) };
    for (int i = 0; i < mutated && b; ++i)
    {
        auto v = seeds[(size_t) i % 4];
        const int muts = 1 + (int) (g() % 8);
        for (int k = 0; k < muts; ++k)
        {
            const auto pos = (size_t) (g() % v.size());
            switch (g() % 4)
            {
                case 0: v[pos] = (char) g(); break;
                case 1: v[pos] ^= (char) (1u << (g() % 8)); break;
                case 2: v.resize (pos + 1); break;
                default: v[pos] = (g() & 1) ? '\xFF' : '\0'; break;
            }
        }
        b &= add ("Mutated/m" + std::to_string (i) + ((i % 4) == 1 ? ".aif" : ".wav"), v, "any", "mutated valid file");
    }
    return b;
}
} // namespace sldc
