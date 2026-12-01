#include "Preflight.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdint>

namespace sld::worker
{
namespace
{
struct Reader
{
    ByteSource& s; std::uint64_t budget; std::uint64_t used = 0;
    bool read (std::uint64_t off, void* buf, std::size_t n)
    {
        if (used + n > budget) return false;
        if (off > s.size() || s.size() - off < n) return false;
        used += n;
        return s.readAt (off, buf, n) == n;
    }
};
std::uint16_t le16 (const unsigned char* p) { return (std::uint16_t) (p[0] | (p[1] << 8)); }
std::uint32_t le32 (const unsigned char* p) { return (std::uint32_t) p[0] | ((std::uint32_t) p[1] << 8) | ((std::uint32_t) p[2] << 16) | ((std::uint32_t) p[3] << 24); }
std::uint64_t le64 (const unsigned char* p) { return (std::uint64_t) le32 (p) | ((std::uint64_t) le32 (p + 4) << 32); }
std::uint16_t be16 (const unsigned char* p) { return (std::uint16_t) ((p[0] << 8) | p[1]); }
std::uint32_t be32 (const unsigned char* p) { return ((std::uint32_t) p[0] << 24) | ((std::uint32_t) p[1] << 16) | ((std::uint32_t) p[2] << 8) | p[3]; }

double ieee80 (const unsigned char* p)   // AIFF 80-bit extended
{
    const int expon = ((p[0] & 0x7F) << 8) | p[1];
    std::uint64_t mant = 0; for (int i = 0; i < 8; ++i) mant = (mant << 8) | p[2 + i];
    if (expon == 0 && mant == 0) return 0.0;
    if (expon == 0x7FFF) return -1.0;    // inf/nan -> invalid
    const double v = std::ldexp ((double) mant, expon - 16383 - 63);
    return (p[0] & 0x80) ? -v : v;
}

bool addOk (std::uint64_t a, std::uint64_t b, std::uint64_t& out) { out = a + b; return out >= a; }
bool mulOk (std::uint64_t a, std::uint64_t b, std::uint64_t& out) { if (a != 0 && b > UINT64_MAX / a) return false; out = a * b; return true; }

// N09 SLD-G1a-007: invalid channel counts / rates return BEFORE any arithmetic that depends on them; every size and
// offset product is checked; no floating-point value is converted to an integer unless it is finite and in range.
void finish (PreflightInfo& r, std::uint64_t fileSize, const PreflightLimits& lim)
{
    auto reject = [&] (const char* why) { r.supported = false; if (r.reason.empty()) r.reason = why; };
    if (r.channels < 1) { reject ("no_channels"); return; }
    if (r.channels > lim.maxChannels) { reject ("too_many_channels"); return; }
    if (! std::isfinite (r.rate) || ! (r.rate >= lim.minRate && r.rate <= lim.maxRate)) { reject ("rate_out_of_range"); return; }
    if (r.format != "flac")
    {
        if (r.bits < 1 || r.bits > 64) { reject ("unsupported_bit_depth"); return; }
        const std::uint64_t frameBytes = (std::uint64_t) r.channels * (std::uint64_t) ((r.bits + 7) / 8);
        std::uint64_t end = 0;
        const bool endOk = addOk (r.dataOffset, r.dataBytes, end);
        const std::uint64_t avail = r.dataOffset <= fileSize ? fileSize - r.dataOffset : 0;
        r.framesPresent = std::min (r.dataBytes, avail) / frameBytes;
        r.truncated = ! endOk || end > fileSize || r.dataOffset > fileSize || r.framesPresent < r.frames;
        if (r.truncated) reject ("truncated");
    }
    else r.framesPresent = r.frames;
    if (r.frames == 0 && r.format != "flac") reject ("no_audio_frames");
    if (r.reason.empty()) r.supported = true;
    // rate is finite and <= maxRate here, so these conversions are in range
    const std::uint64_t secFrames = (std::uint64_t) (lim.analysisSeconds * r.rate);
    const std::uint64_t ach = (std::uint64_t) std::min (r.channels, lim.analysisChannels);
    std::uint64_t af = r.frames ? std::min<std::uint64_t> (r.frames, secFrames) : secFrames;
    af = std::min<std::uint64_t> (af, lim.analysisDecodeBytes / (ach * 4));
    r.analysisFrames = af;
    r.analysisPartial = r.frames == 0 || af < r.frames || r.channels > lim.analysisChannels;
    std::uint64_t auditionBytes = 0;
    r.auditionStreams = r.frames == 0 || ! mulOk (r.frames, (std::uint64_t) std::min (r.channels, 2) * 4, auditionBytes) || auditionBytes > lim.auditionDecodeBytes;
}

PreflightInfo parseRiff (Reader& rd, const unsigned char* hdr, const PreflightLimits& lim)
{
    PreflightInfo r;
    const bool rf64 = std::memcmp (hdr, "RF64", 4) == 0, bw64 = std::memcmp (hdr, "BW64", 4) == 0;
    r.format = rf64 ? "rf64" : bw64 ? "bw64" : "wav";
    const std::uint64_t fileSize = rd.s.size();
    std::uint64_t ds64Data = 0, ds64Frames = 0; bool haveDs64 = false, haveFmt = false, haveData = false;
    std::uint16_t tag = 0, blockAlign = 0;
    std::uint64_t off = 12;
    for (int i = 0; i < kMaxChunks && off + 8 <= fileSize; ++i)
    {
        unsigned char ch[8]; if (! rd.read (off, ch, 8)) { r.reason = "header_unreadable"; break; }
        const std::uint32_t sz32 = le32 (ch + 4);
        std::uint64_t sz = sz32;
        if (std::memcmp (ch, "ds64", 4) == 0 && (rf64 || bw64) && sz32 >= 24)
        {
            unsigned char d[24]; if (! rd.read (off + 8, d, 24)) { r.reason = "header_unreadable"; break; }
            ds64Data = le64 (d + 8); ds64Frames = le64 (d + 16); haveDs64 = true;
        }
        else if (std::memcmp (ch, "fmt ", 4) == 0)
        {
            if (sz32 < 16 || sz32 > 4096) { r.reason = "bad_fmt_chunk"; break; }
            unsigned char f[40] {}; if (! rd.read (off + 8, f, std::min<std::uint32_t> (sz32, 40))) { r.reason = "header_unreadable"; break; }
            tag = le16 (f); r.channels = le16 (f + 2); r.rate = (double) le32 (f + 4); blockAlign = le16 (f + 12); r.bits = le16 (f + 14);
            if (tag == 0xFFFE)
            {
                if (sz32 < 40) { r.reason = "bad_extensible_fmt"; break; }
                r.channelMask = le32 (f + 20); r.hasMask = true;
                tag = le16 (f + 24);   // first two bytes of the subformat GUID
                static const unsigned char tail[14] = { 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
                if (std::memcmp (f + 26, tail, 14) != 0) tag = 0xFFFF;
            }
            haveFmt = true;
        }
        else if (std::memcmp (ch, "data", 4) == 0)
        {
            if ((rf64 || bw64) && sz32 == 0xFFFFFFFFu) { if (! haveDs64) { r.reason = "rf64_without_ds64"; break; } sz = ds64Data; }
            r.dataOffset = off + 8; r.dataBytes = sz; haveData = true;
            if (haveFmt) break;
        }
        if ((rf64 || bw64) && sz32 == 0xFFFFFFFFu && std::memcmp (ch, "data", 4) != 0) { r.reason = "unsupported_large_chunk"; break; }
        std::uint64_t next = 0;
        if (! addOk (off, 8, next) || ! addOk (next, sz, next) || ! addOk (next, sz & 1, next) || next <= off) { r.reason = "bad_chunk_size"; break; }
        off = next;
    }
    (void) ds64Frames;
    if (! r.reason.empty()) { r.supported = false; return r; }
    if (! haveFmt || ! haveData) { r.reason = haveFmt ? "no_data_chunk" : "no_fmt_chunk"; r.supported = false; return r; }
    if (tag == 1 && (r.bits == 8 || r.bits == 16 || r.bits == 24 || r.bits == 32)) { r.encoding = "pcm_int"; }
    else if (tag == 3 && r.bits == 32) { r.encoding = "pcm_float"; r.isFloat = true; }
    else if (tag == 3 && r.bits == 64) { r.encoding = "pcm_float"; r.isFloat = true; r.reason = "float64_not_supported"; }
    else { r.encoding = "other"; r.reason = "unsupported_encoding"; }
    const std::uint64_t frameBytes = (std::uint64_t) r.channels * (std::uint64_t) ((std::max (r.bits, 0) + 7) / 8);
    if (r.channels > 0 && blockAlign != frameBytes && r.reason.empty()) r.reason = "bad_block_align";
    r.frames = frameBytes ? r.dataBytes / frameBytes : 0;
    finish (r, fileSize, lim);
    return r;
}

PreflightInfo parseAiff (Reader& rd, const unsigned char* hdr, const PreflightLimits& lim)
{
    PreflightInfo r; r.bigEndian = true;
    const bool aifc = std::memcmp (hdr + 8, "AIFC", 4) == 0;
    r.format = aifc ? "aifc" : "aiff";
    const std::uint64_t fileSize = rd.s.size();
    bool haveComm = false, haveSsnd = false; char comp[5] = "NONE";
    std::uint64_t off = 12;
    for (int i = 0; i < kMaxChunks && off + 8 <= fileSize; ++i)
    {
        unsigned char ch[8]; if (! rd.read (off, ch, 8)) { r.reason = "header_unreadable"; break; }
        const std::uint64_t sz = be32 (ch + 4);
        if (std::memcmp (ch, "COMM", 4) == 0)
        {
            if (sz < 18 || sz > 4096) { r.reason = "bad_comm_chunk"; break; }
            unsigned char c[22] {}; if (! rd.read (off + 8, c, aifc && sz >= 22 ? 22 : 18)) { r.reason = "header_unreadable"; break; }
            r.channels = be16 (c); r.frames = be32 (c + 2); r.bits = be16 (c + 6); r.rate = ieee80 (c + 8);
            if (aifc) { if (sz < 22) { r.reason = "bad_comm_chunk"; break; } std::memcpy (comp, c + 18, 4); }
            haveComm = true;
        }
        else if (std::memcmp (ch, "SSND", 4) == 0)
        {
            if (sz < 8) { r.reason = "bad_ssnd_chunk"; break; }
            unsigned char s[8]; if (! rd.read (off + 8, s, 8)) { r.reason = "header_unreadable"; break; }
            const std::uint32_t dataOff = be32 (s);
            if (dataOff > sz - 8) { r.reason = "bad_ssnd_offset"; break; }
            r.dataOffset = off + 16 + dataOff; r.dataBytes = sz - 8 - dataOff; haveSsnd = true;
        }
        if (haveComm && haveSsnd) break;
        std::uint64_t next = 0;
        if (! addOk (off, 8, next) || ! addOk (next, sz, next) || ! addOk (next, sz & 1, next) || next <= off) { r.reason = "bad_chunk_size"; break; }
        off = next;
    }
    if (! r.reason.empty()) { r.supported = false; return r; }
    if (! haveComm) { r.reason = "no_comm_chunk"; return r; }
    if (! haveSsnd) { r.dataOffset = fileSize; r.dataBytes = 0; }
    const std::string c (comp, 4);
    if (c == "NONE" || c == "twos") r.encoding = "pcm_int";
    else if (c == "sowt") { r.encoding = "pcm_int"; r.bigEndian = false; }
    else if ((c == "fl32" || c == "FL32") && r.bits == 32) { r.encoding = "pcm_float"; r.isFloat = true; }
    else if (c == "fl64" || c == "FL64") { r.encoding = "pcm_float"; r.isFloat = true; r.reason = "float64_not_supported"; }
    else { r.encoding = "other"; r.reason = "unsupported_encoding"; }
    if (r.encoding == "pcm_int" && (r.bits < 1 || r.bits > 32)) r.reason = "unsupported_bit_depth";
    finish (r, fileSize, lim);
    return r;
}

PreflightInfo parseFlac (Reader& rd, const PreflightLimits& lim)
{
    PreflightInfo r; r.format = "flac"; r.encoding = "pcm_int"; r.bigEndian = true;
    unsigned char b[4 + 34];
    if (! rd.read (4, b, sizeof b)) { r.reason = "header_unreadable"; return r; }
    if ((b[0] & 0x7F) != 0) { r.reason = "streaminfo_not_first"; return r; }
    const std::uint32_t len = ((std::uint32_t) b[1] << 16) | ((std::uint32_t) b[2] << 8) | b[3];
    if (len != 34) { r.reason = "bad_streaminfo"; return r; }
    const unsigned char* s = b + 4;
    const std::uint64_t x = ((std::uint64_t) s[10] << 56) | ((std::uint64_t) s[11] << 48) | ((std::uint64_t) s[12] << 40) | ((std::uint64_t) s[13] << 32)
                          | ((std::uint64_t) s[14] << 24) | ((std::uint64_t) s[15] << 16) | ((std::uint64_t) s[16] << 8) | s[17];
    r.rate = (double) (x >> 44);
    r.channels = (int) ((x >> 41) & 0x7) + 1;
    r.bits = (int) ((x >> 36) & 0x1F) + 1;
    r.frames = x & 0xFFFFFFFFFull;
    r.dataOffset = 8 + 34;
    if (r.bits < 4 || r.bits > 32) r.reason = "unsupported_bit_depth";
    finish (r, rd.s.size(), lim);
    return r;
}
} // namespace

PreflightInfo preflight (ByteSource& src, const PreflightLimits& lim)
{
    Reader rd { src, kMaxHeaderRead };
    PreflightInfo r;
    unsigned char hdr[12];
    if (src.size() < 12 || ! rd.read (0, hdr, 12)) { r.format = "unknown"; r.reason = "too_small"; return r; }
    if ((std::memcmp (hdr, "RIFF", 4) == 0 || std::memcmp (hdr, "RF64", 4) == 0 || std::memcmp (hdr, "BW64", 4) == 0) && std::memcmp (hdr + 8, "WAVE", 4) == 0)
        r = parseRiff (rd, hdr, lim);
    else if (std::memcmp (hdr, "FORM", 4) == 0 && (std::memcmp (hdr + 8, "AIFF", 4) == 0 || std::memcmp (hdr + 8, "AIFC", 4) == 0))
        r = parseAiff (rd, hdr, lim);
    else if (std::memcmp (hdr, "fLaC", 4) == 0)
        r = parseFlac (rd, lim);
    else { r.format = "unknown"; r.reason = "unrecognised_container"; }
    r.headerBytesRead = rd.used;
    return r;
}
} // namespace sld::worker
