#include "sd/Audio.h"
#include "sd/Md5.h"
#include "sd/Sha256.h"
#include <cmath>
#include <cstring>

namespace sd
{
juce::String statusText (SampleStatus s)
{
    switch (s)
    {
        case SampleStatus::Ok: return "ok";
        case SampleStatus::Missing: return "missing";
        case SampleStatus::Changed: return "audio changed since the kit was saved";
        case SampleStatus::Unreadable: return "unreadable";
        case SampleStatus::Truncated: return "truncated file";
        case SampleStatus::Empty: return "empty audio";
        case SampleStatus::NonFinite: return "contains NaN/Inf samples";
        case SampleStatus::Unsupported: return "unsupported format";
        case SampleStatus::TooLarge: return "too large";
        case SampleStatus::Damaged: return "damaged audio (checksum mismatch)";
    }
    return {};
}

juce::AudioFormatManager& formatManager()
{
    static juce::AudioFormatManager* fm = []
    {
        auto* m = new juce::AudioFormatManager();
        m->registerFormat (new juce::WavAudioFormat(), true);
        m->registerFormat (new juce::AiffAudioFormat(), false);
        m->registerFormat (new juce::FlacAudioFormat(), false);
        return m;
    }();
    return *fm;
}

ContainerInfo inspectContainer (const juce::File& file)
{
    ContainerInfo w;
    juce::FileInputStream in (file);
    if (! in.openedOk()) return w;
    const juce::int64 fileSize = in.getTotalLength();
    char hdr[12] {};
    if (in.read (hdr, 12) != 12) return w;
    if ((std::memcmp (hdr, "RIFF", 4) == 0 || std::memcmp (hdr, "RF64", 4) == 0) && std::memcmp (hdr + 8, "WAVE", 4) == 0)
    {
        w.kind = ContainerInfo::Wav;
        const bool rf64 = std::memcmp (hdr, "RF64", 4) == 0;
        juce::int64 ds64Data = -1;
        while (! in.isExhausted())
        {
            char id[4]; if (in.read (id, 4) != 4) break;
            const juce::uint32 size = (juce::uint32) in.readInt();
            const juce::int64 bodyStart = in.getPosition();
            if (std::memcmp (id, "ds64", 4) == 0) { in.readInt64(); ds64Data = in.readInt64(); }
            if (std::memcmp (id, "fmt ", 4) == 0 && size >= 24)
            {
                const int tag = (juce::uint16) in.readShort();
                if (tag == 0xFFFE) { in.setPosition (bodyStart + 20); w.channelMask = (juce::uint32) in.readInt(); w.hasMask = true; }
            }
            if (std::memcmp (id, "data", 4) == 0)
            {
                const juce::int64 declared = (rf64 && size == 0xFFFFFFFFu && ds64Data >= 0) ? ds64Data : (juce::int64) size;
                w.truncated = bodyStart + declared > fileSize;
                break;
            }
            in.setPosition (bodyStart + (juce::int64) size + (size & 1));
        }
    }
    else if (std::memcmp (hdr, "FORM", 4) == 0 && (std::memcmp (hdr + 8, "AIFF", 4) == 0 || std::memcmp (hdr + 8, "AIFC", 4) == 0))
    {
        w.kind = ContainerInfo::Aiff;
        juce::int64 frames = -1; int ch = 0, bits = 0;
        while (! in.isExhausted())
        {
            char id[4]; if (in.read (id, 4) != 4) break;
            const juce::uint32 size = (juce::uint32) in.readIntBigEndian();
            const juce::int64 bodyStart = in.getPosition();
            if (std::memcmp (id, "COMM", 4) == 0) { ch = (juce::uint16) in.readShortBigEndian(); frames = (juce::uint32) in.readIntBigEndian(); bits = (juce::uint16) in.readShortBigEndian(); }
            if (std::memcmp (id, "SSND", 4) == 0)
            {
                if (bodyStart + (juce::int64) size > fileSize) { w.truncated = true; break; }
                const juce::uint32 off = (juce::uint32) in.readIntBigEndian();
                if (frames >= 0) w.truncated = bodyStart + 8 + (juce::int64) off + frames * ch * ((bits + 7) / 8) > fileSize;
                break;
            }
            in.setPosition (bodyStart + (juce::int64) size + (size & 1));
        }
    }
    else if (std::memcmp (hdr, "fLaC", 4) == 0)
    {
        w.kind = ContainerInfo::Flac;
        // first metadata block must be STREAMINFO (type 0, 34 bytes); MD5 = last 16 bytes
        const uint8_t type = (uint8_t) hdr[4] & 0x7f;
        if (type == 0)
        {
            in.setPosition (8 + 18);
            uint8_t md5[16]; if (in.read (md5, 16) == 16)
            {
                std::memcpy (w.flacMd5.data(), md5, 16);
                for (auto b : md5) w.hasFlacMd5 |= b != 0;
            }
        }
    }
    return w;
}

namespace
{
constexpr int kBlock = 65536;

// Pass 1 decides the domain exactly as the Python reference (m0/exp/dudu_fp2.py) does.
struct DomainScan { bool is24 = true, is32 = true, anyNonFinite = false; juce::int64 nonFinite = 0; };

void writeLe (Sha256& h, juce::uint64 v, int bytes) { uint8_t b[8]; for (int i = 0; i < bytes; ++i) b[i] = (uint8_t) (v >> (8 * i)); h.update (b, (size_t) bytes); }
} // namespace

DecodeResult decodeSample (const juce::File& file, bool keepAudio, juce::int64 maxFrames)
{
    DecodeResult r;
    if (! file.existsAsFile()) { r.status = SampleStatus::Missing; r.message = "file not found"; return r; }
    // file hash (container bytes)
    {
        juce::FileInputStream in (file);
        if (! in.openedOk()) { r.status = SampleStatus::Unreadable; r.message = "cannot open"; return r; }
        Sha256 h; juce::HeapBlock<char> buf (1 << 16);
        for (;;) { const int n = in.read (buf, 1 << 16); if (n <= 0) break; h.update (buf, (size_t) n); }
        r.fileHash = h.finishHex();
    }
    const auto wav = inspectContainer (file);
    if (wav.truncated) { r.status = SampleStatus::Truncated; r.message = "the header declares more audio than the file contains"; return r; }
    std::unique_ptr<juce::AudioFormatReader> reader (formatManager().createReaderFor (file));
    if (reader == nullptr) { r.status = SampleStatus::Unreadable; r.message = "not a readable WAV/AIFF/FLAC file"; return r; }
    const int nch = (int) reader->numChannels;
    const juce::int64 frames = reader->lengthInSamples;
    r.fileChannels = nch; r.frames = frames; r.rate = reader->sampleRate;
    if (frames <= 0 || nch <= 0) { r.status = SampleStatus::Empty; r.message = "no audio frames"; return r; }
    if (frames > maxFrames) { r.status = SampleStatus::TooLarge; r.message = "more than the supported number of frames"; return r; }
    if (reader->bitsPerSample > 32 || (reader->usesFloatingPointData && reader->bitsPerSample == 64)) { r.status = SampleStatus::Unsupported; r.message = "64-bit float audio is not supported"; return r; }
    const bool isFloat = reader->usesFloatingPointData;
    r.fp.layout = wav.hasMask ? wav.channelMask : (nch == 1 ? 0x4u : nch == 2 ? 0x3u : 0u);

    juce::HeapBlock<int> block ((size_t) nch * kBlock);
    juce::HeapBlock<int*> ptrs ((size_t) nch);
    for (int c = 0; c < nch; ++c) ptrs[c] = block.get() + (size_t) c * kBlock;

    // ---- pass 1: domain
    DomainScan scan;
    for (juce::int64 pos = 0; pos < frames; pos += kBlock)
    {
        const int n = (int) juce::jmin<juce::int64> (kBlock, frames - pos);
        if (! reader->read (ptrs.get(), nch, pos, n, false)) { r.status = SampleStatus::Truncated; r.message = "decoder stopped early"; return r; }
        for (int c = 0; c < nch; ++c)
            for (int i = 0; i < n; ++i)
            {
                if (! isFloat) { if ((ptrs[c][i] & 0xff) != 0) scan.is24 = false; continue; }
                const float f = reinterpret_cast<const float*> (ptrs[c])[i];
                if (! std::isfinite (f)) { scan.anyNonFinite = true; ++scan.nonFinite; continue; }
                const double x = (double) f;
                if (scan.is24) { const double q = x * 8388608.0; if (q != std::round (q) || std::abs (q) > 8388608.0) scan.is24 = false; }
                if (scan.is32) { const double q = x * 2147483648.0; if (q != std::round (q) || std::abs (q) > 2147483648.0) scan.is32 = false; }
            }
    }
    if (scan.anyNonFinite) scan.is24 = scan.is32 = false;
    const char* dom = scan.is24 ? "I24" : (scan.is32 || ! isFloat) ? "I32" : "F32";
    r.fp.domain = dom; r.fp.nonFinite = scan.nonFinite;

    // ---- pass 2: hash (and keep the playback copy)
    Sha256 h;
    h.update ("DUDU-PCM-2", 10); h.update (dom, 3);
    writeLe (h, (juce::uint32) juce::roundToInt (reader->sampleRate), 4); writeLe (h, (juce::uint16) nch, 2);
    writeLe (h, (juce::uint64) frames, 8); writeLe (h, r.fp.layout, 4);
    std::shared_ptr<SampleData> sd;
    const bool playable = keepAudio && nch <= 2 && ! scan.anyNonFinite;
    if (playable)
    {
        sd = std::make_shared<SampleData>();
        sd->channels = nch; sd->frames = frames; sd->rate = reader->sampleRate; sd->sourcePath = file.getFullPathName();
        for (int c = 0; c < nch; ++c) sd->chan[c].assign ((size_t) frames + 2 * SampleData::kPad, 0.0f);
    }
    Md5 md5; const bool checkMd5 = wav.kind == ContainerInfo::Flac && wav.hasFlacMd5 && ! isFloat;
    const int fbits = (int) reader->bitsPerSample, fbytes = (fbits + 7) / 8;
    std::vector<uint8_t> md5row (checkMd5 ? (size_t) nch * (size_t) fbytes * kBlock : 0);
    for (juce::int64 pos = 0; pos < frames; pos += kBlock)
    {
        const int n = (int) juce::jmin<juce::int64> (kBlock, frames - pos);
        if (! reader->read (ptrs.get(), nch, pos, n, false)) { r.status = SampleStatus::Truncated; r.message = "decoder stopped early"; return r; }
        if (checkMd5)
        {
            size_t k = 0;
            for (int i = 0; i < n; ++i)
                for (int c = 0; c < nch; ++c)
                {
                    const juce::int32 v = ptrs[c][i] >> (32 - fbits);
                    for (int b = 0; b < fbytes; ++b) md5row[k++] = (uint8_t) ((juce::uint32) v >> (8 * b));
                }
            md5.update (md5row.data(), k);
        }
        for (int i = 0; i < n; ++i)
            for (int c = 0; c < nch; ++c)
            {
                const int iv = ptrs[c][i];
                if (! isFloat)
                {
                    if (dom[1] == '2') writeLe (h, (juce::uint32) (iv >> 8), 4);
                    else writeLe (h, (juce::uint64) (juce::int64) iv, 8);
                    if (sd) sd->chan[c][(size_t) (pos + i + SampleData::kPad)] = (float) ((double) iv / 2147483648.0);
                }
                else
                {
                    const float f = reinterpret_cast<const float*> (ptrs[c])[i];
                    if (dom[0] == 'I' && dom[1] == '2') writeLe (h, (juce::uint32) (juce::int32) std::llround ((double) f * 8388608.0), 4);
                    else if (dom[0] == 'I') writeLe (h, (juce::uint64) std::llround ((double) f * 2147483648.0), 8);
                    else { juce::uint32 bits; std::memcpy (&bits, &f, 4); if (std::isnan (f)) bits = 0x7FC00000u; writeLe (h, bits, 4); }
                    if (sd) sd->chan[c][(size_t) (pos + i + SampleData::kPad)] = f;
                }
            }
    }
    r.fp.digest = h.finishHex();
    if (checkMd5 && md5.finish() != wav.flacMd5) { r.status = SampleStatus::Damaged; r.message = "FLAC audio checksum mismatch (truncated or damaged file)"; return r; }
    r.unverified = wav.kind == ContainerInfo::Flac && ! wav.hasFlacMd5;
    if (scan.anyNonFinite) { r.status = SampleStatus::NonFinite; r.message = juce::String (scan.nonFinite) + " NaN/Inf samples – not playable"; return r; }
    if (keepAudio && nch > 2) { r.status = SampleStatus::Unsupported; r.message = "more than 2 channels"; return r; }
    if (sd) { sd->pcmDigest = r.fp.digest; sd->fileHash = r.fileHash; r.data = SampleStore::get().intern (sd); }
    r.status = SampleStatus::Ok;
    return r;
}

DecodeResult fingerprintFile (const juce::File& file) { return decodeSample (file, false); }

ResolveResult resolveSample (const SampleRef& ref, const juce::File& kitDir, const juce::Array<juce::File>& searchFolders)
{
    ResolveResult rr;
    juce::Array<juce::File> cands;
    if (ref.absPath.isNotEmpty() && juce::File::isAbsolutePath (ref.absPath)) cands.add (juce::File (ref.absPath));
    if (ref.relPath.isNotEmpty() && kitDir != juce::File()) cands.add (kitDir.getChildFile (ref.relPath));
    const auto name = juce::File (ref.absPath.isNotEmpty() ? ref.absPath : ref.relPath).getFileName();
    for (auto& d : searchFolders)
        if (name.isNotEmpty())
            for (auto& f : d.findChildFiles (juce::File::findFiles, true, name)) cands.addIfNotAlreadyThere (f);
    bool sawChanged = false;
    for (auto& f : cands)
    {
        rr.tried.add (f.getFullPathName());
        if (! f.existsAsFile()) continue;
        auto d = decodeSample (f);
        if (d.status != SampleStatus::Ok)
        {
            if (! sawChanged) { rr.status = d.status; rr.file = f; rr.decoded = d; }
            continue;
        }
        if (ref.pcmDigest.isEmpty() || juce::String (d.fp.digest) == ref.pcmDigest) { rr.status = SampleStatus::Ok; rr.file = f; rr.decoded = d; return rr; }
        if (! sawChanged) { sawChanged = true; rr.status = SampleStatus::Changed; rr.file = f; rr.decoded = d; rr.decoded.data.reset(); }   // never substitute
    }
    return rr;
}

SampleStore& SampleStore::get() { static SampleStore s; return s; }

std::shared_ptr<const SampleData> SampleStore::intern (std::shared_ptr<const SampleData> s)
{
    std::lock_guard<std::mutex> l (m);
    auto& w = byDigest[s->pcmDigest];
    if (auto existing = w.lock()) return existing;
    w = s;
    for (auto it = byDigest.begin(); it != byDigest.end();) it = it->second.expired() ? byDigest.erase (it) : std::next (it);
    return s;
}

size_t SampleStore::liveCount() { std::lock_guard<std::mutex> l (m); size_t n = 0; for (auto& kv : byDigest) n += kv.second.expired() ? 0 : 1; return n; }
} // namespace sd
