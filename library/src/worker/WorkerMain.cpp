#include "WorkerMain.h"
#include "util/Base64.h"
#include "similarity/Descriptor.h"
#include "Ipc.h"
#include "Preflight.h"
#include "sd/Sha256.h"
#include "util/MiniJson.h"
#include "util/Platform.h"
#include "fs/SafeWriter.h"
#include <cerrno>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>
#ifdef SLD_WORKER_JUCE
 #include "sd/Audio.h"
 #include "sd/Md5.h"
 #include <array>
 #include "facts/ExactFacts.h"
#endif

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <fcntl.h>
 #include <sys/resource.h>
 #include <sys/stat.h>
 #include <unistd.h>
#endif

namespace sld::worker
{
namespace
{
PipeHandle gIn {}, gOut {};
std::string gRole, gScratch;

void send (const mj::Value& v) { writeFrame (gOut, mj::write (v)); }
mj::Value reply (std::int64_t id) { mj::Value r = mj::Value::object(); r.set ("id", mj::Value::integer (id)); return r; }
void sendError (std::int64_t id, const std::string& e)
{
    auto r = reply (id); r.set ("ok", mj::Value::boolean (false)); r.set ("error", mj::Value::string (e)); send (r);
}
void sendResult (std::int64_t id, mj::Value result)
{
    auto r = reply (id); r.set ("ok", mj::Value::boolean (true)); r.set ("result", std::move (result)); send (r);
}
void sendProgress (std::int64_t id, std::uint64_t bytes)
{
    // N20 R11-02: progress is MONOTONIC per request. A pass that counts from 0 again (the exact-facts pass after the hash
    // and PcmId passes) continues from the last value sent, so the host's stall watchdog sees it advance; a worker that
    // really stops still stalls (the same value is never an advance).
    static std::int64_t curId = -1; static std::uint64_t last = 0, offset = 0;
    if (id != curId) { curId = id; last = 0; offset = 0; }
    if (bytes + offset < last) offset = last;
    const std::uint64_t out = bytes + offset;
    last = out;
    auto r = reply (id); r.set ("progress", mj::Value::integer ((std::int64_t) out)); send (r);
}

// ---- the stable read: one deny-write handle for all passes (N01 §5.3)
struct SourceFile
{
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    std::string error;   // "busy", "not_found", "link", "not_regular", "open_failed"
    struct Meta { std::uint64_t volume = 0, idHi = 0, idLo = 0, size = 0, links = 0; std::int64_t mtime = 0, ctime = 0; bool ok = false; };

    // N09 SLD-G1a-008: {root, root_id:{volume,id_hi,id_lo}, rel}; opened beneath the root by handles, no link
    // anywhere, deny-write; this ONE handle serves every pass (admission, hash, decode) of the request.
    bool open (const mj::Value& req)
    {
        const auto& rid = req.get ("root_id");
        if (req.get ("root").type != mj::Type::String || req.get ("rel").type != mj::Type::String || rid.type != mj::Type::Object)
        { error = "bad_request"; return false; }
        fs::FileIdentity id { (std::uint64_t) rid.get ("volume").i, (std::uint64_t) rid.get ("id_hi").i, (std::uint64_t) rid.get ("id_lo").i };
        auto r = fs::openReadBeneath (req.get ("root").s, id, req.get ("rel").s);
        if (! r.status.ok) { error = r.status.error; return false; }
#ifdef _WIN32
        h = (HANDLE) r.native;
#else
        fd = (int) r.native;
#endif
        return true;
    }
    Meta meta() const
    {
        Meta m;
#ifdef _WIN32
        FILE_ID_INFO id {}; FILE_BASIC_INFO b {}; FILE_STANDARD_INFO s {};
        if (! GetFileInformationByHandleEx (h, FileIdInfo, &id, sizeof id) || ! GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b)
            || ! GetFileInformationByHandleEx (h, FileStandardInfo, &s, sizeof s)) return m;
        m.volume = id.VolumeSerialNumber; std::memcpy (&m.idLo, id.FileId.Identifier, 8); std::memcpy (&m.idHi, id.FileId.Identifier + 8, 8);
        m.size = (std::uint64_t) s.EndOfFile.QuadPart; m.mtime = b.LastWriteTime.QuadPart; m.ctime = b.ChangeTime.QuadPart; m.links = s.NumberOfLinks;
#else
        struct stat st {}; if (fstat (fd, &st) != 0) return m;
        m.volume = (std::uint64_t) st.st_dev; m.idLo = (std::uint64_t) st.st_ino; m.size = (std::uint64_t) st.st_size; m.links = (std::uint64_t) st.st_nlink;
        m.mtime = (std::int64_t) st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
        m.ctime = (std::int64_t) st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec;
#endif
        m.ok = true; return m;
    }
    std::size_t readAt (std::uint64_t off, void* buf, std::size_t n) const
    {
#ifdef _WIN32
        OVERLAPPED ov {}; ov.Offset = (DWORD) off; ov.OffsetHigh = (DWORD) (off >> 32);
        DWORD got = 0; if (! ReadFile (h, buf, (DWORD) n, &got, &ov)) return 0; return got;
#else
        std::size_t done = 0;
        while (done < n)
        {
            const ssize_t r = ::pread (fd, static_cast<char*> (buf) + done, n - done, (off_t) (off + done));
            if (r < 0) { if (errno == EINTR) continue; return done; }
            if (r == 0) break;
            done += (std::size_t) r;
        }
        return done;
#endif
    }
    ~SourceFile()
    {
#ifdef _WIN32
        if (h != INVALID_HANDLE_VALUE) CloseHandle (h);
#else
        if (fd >= 0) ::close (fd);
#endif
    }
};

struct FileByteSource : ByteSource
{
    const SourceFile& f; std::uint64_t n;
    FileByteSource (const SourceFile& file, std::uint64_t size) : f (file), n (size) {}
    std::uint64_t size() const override { return n; }
    std::size_t readAt (std::uint64_t off, void* buf, std::size_t len) override { return f.readAt (off, buf, len); }
};

mj::Value metaJson (const SourceFile::Meta& m)
{
    mj::Value v = mj::Value::object();
    v.set ("volume", mj::Value::integer ((std::int64_t) m.volume)); v.set ("id_hi", mj::Value::integer ((std::int64_t) m.idHi));
    v.set ("id_lo", mj::Value::integer ((std::int64_t) m.idLo)); v.set ("size", mj::Value::integer ((std::int64_t) m.size));
    v.set ("mtime", mj::Value::integer (m.mtime));
    v.set ("ctime", mj::Value::integer (m.ctime));                  // L0c B2-02: ChangeTime (same units as mtime) binds chunks
    v.set ("links", mj::Value::integer ((std::int64_t) m.links));   // L0b W4: names of the same file (hard links)
    return v;
}
bool sameMeta (const SourceFile::Meta& a, const SourceFile::Meta& b)
{
    return a.ok && b.ok && a.volume == b.volume && a.idHi == b.idHi && a.idLo == b.idLo && a.size == b.size && a.mtime == b.mtime && a.ctime == b.ctime;
}

// L0c C2 (design D2 4.2): the edit-time identity check of LOCATION-scoped edits. One request per directory: each name is
// opened beneath the root exactly as for reading (handles, no link, deny-write) and only its METADATA is returned -
// FsInstanceId, size, LastWrite, ChangeTime. No content is read; nothing is re-hashed in the edit path.
void opMetaCheck (std::int64_t id, const mj::Value& req)
{
    const auto& rels = req.get ("rels");
    if (rels.type != mj::Type::Array || rels.a.size() > 1000) { sendError (id, "bad_request"); return; }
    mj::Value items = mj::Value::array();
    for (auto& rel : rels.a)
    {
        mj::Value one = mj::Value::object();
        one.set ("rel", rel);
        mj::Value sub = mj::Value::object();
        sub.set ("root", req.get ("root")); sub.set ("root_id", req.get ("root_id")); sub.set ("rel", rel);
        SourceFile f;
        if (! f.open (sub)) { one.set ("error", mj::Value::string (f.error)); items.a.push_back (std::move (one)); continue; }
        const auto m = f.meta();
        if (! m.ok) { one.set ("error", mj::Value::string ("stat_failed")); items.a.push_back (std::move (one)); continue; }
        mj::Value fs = metaJson (m);
#ifdef _WIN32
        fs.set ("mtime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) m.mtime)));
        fs.set ("ctime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) m.ctime)));
#else
        fs.set ("mtime_ns", mj::Value::integer (m.mtime));
        fs.set ("ctime_ns", mj::Value::integer (m.ctime));
#endif
        one.set ("fs", fs);
        items.a.push_back (std::move (one));
    }
    mj::Value res = mj::Value::object();
    res.set ("items", items);
    sendResult (id, res);
}

void opHash (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    if (! before.ok) { sendError (id, "stat_failed"); return; }
    sd::Sha256 h;
    std::vector<unsigned char> buf (1u << 20);
    std::uint64_t off = 0; auto lastSend = plat::nowMs();
    for (;;)
    {
        const auto n = f.readAt (off, buf.data(), buf.size());
        if (n == 0) break;
        h.update (buf.data(), n); off += n;
        if (plat::nowMs() - lastSend >= 50) { sendProgress (id, off); lastSend = plat::nowMs(); }
    }
#ifdef SLD_WORKER_TEST_OPS
    if (const auto hold = req.get ("test_hold_ms").i; hold > 0)
    {
        auto r = reply (id); r.set ("holding", mj::Value::boolean (true)); send (r);
        std::this_thread::sleep_for (std::chrono::milliseconds (hold));
    }
#endif
    const auto after = f.meta();
    mj::Value res = mj::Value::object();
    res.set ("sha256", mj::Value::string (h.finishHex()));
    res.set ("bytes", mj::Value::integer ((std::int64_t) off));
    res.set ("stable", mj::Value::boolean (sameMeta (before, after) && off == before.size));
    res.set ("fs", metaJson (before));
#ifdef _WIN32
    res.set ("write_denied_during_read", mj::Value::boolean (true));
#else
    res.set ("write_denied_during_read", mj::Value::boolean (false));   // Linux CI: detected, not prevented
#endif
    sendResult (id, res);
}

void opPreflight (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto m = f.meta();
    FileByteSource src (f, m.size);
    const auto p = preflight (src);
    mj::Value r = mj::Value::object();
    r.set ("format", mj::Value::string (p.format)); r.set ("encoding", mj::Value::string (p.encoding));
    r.set ("channels", mj::Value::integer (p.channels)); r.set ("bits", mj::Value::integer (p.bits));
    r.set ("float", mj::Value::boolean (p.isFloat)); r.set ("rate", mj::Value::real (p.rate));
    r.set ("frames", mj::Value::integer ((std::int64_t) p.frames)); r.set ("frames_present", mj::Value::integer ((std::int64_t) p.framesPresent));
    r.set ("truncated", mj::Value::boolean (p.truncated)); r.set ("supported", mj::Value::boolean (p.supported));
    r.set ("reason", mj::Value::string (p.reason));
    r.set ("analysis_frames", mj::Value::integer ((std::int64_t) p.analysisFrames)); r.set ("analysis_partial", mj::Value::boolean (p.analysisPartial));
    r.set ("audition_streams", mj::Value::boolean (p.auditionStreams));
    r.set ("header_bytes_read", mj::Value::integer ((std::int64_t) p.headerBytesRead));
    r.set ("fs", metaJson (m));
    sendResult (id, r);
}

#ifdef SLD_WORKER_JUCE
// ---- N09 SLD-G1a-008: admission and decoding on the SAME deny-write handle -----------------------------------------
// The pinned core's fingerprintFile() opens files by path, so the DUDU-PCM-2 computation is ported here onto a
// juce::InputStream over our handle (byte-for-byte the same algorithm; parity with the core is a test). Admission is
// the header preflight on that handle; only admitted files are decoded. Progress is reported during every pass.
class HandleStream : public juce::InputStream
{
public:
    HandleStream (const SourceFile& f, std::uint64_t size) : f_ (f), size_ ((juce::int64) size) {}
    juce::int64 getTotalLength() override { return size_; }
    bool isExhausted() override { return pos_ >= size_; }
    juce::int64 getPosition() override { return pos_; }
    bool setPosition (juce::int64 p) override { pos_ = juce::jlimit<juce::int64> (0, size_, p); return true; }
    int read (void* dest, int n) override
    {
        if (n <= 0 || pos_ >= size_) return 0;
        const auto got = f_.readAt ((std::uint64_t) pos_, dest, (size_t) std::min<juce::int64> (n, size_ - pos_));
        pos_ += (juce::int64) got; return (int) got;
    }
private:
    const SourceFile& f_; juce::int64 size_, pos_ = 0;
};

std::string reasonToStatus (const PreflightInfo& p)
{
    if (p.truncated) return "truncated";
    if (p.reason == "float64_not_supported" || p.reason == "too_many_channels" || p.reason == "unsupported_bit_depth" || p.reason == "unsupported_encoding") return "unsupported";
    if (p.reason == "no_audio_frames") return "empty";
    return "unreadable";
}

struct Admitted
{
    PreflightInfo pf;
    std::unique_ptr<juce::AudioFormatReader> reader;
    std::string status = "ok";
};

Admitted admit (const SourceFile& f, std::uint64_t size)
{
    Admitted a;
    FileByteSource src (f, size);
    a.pf = preflight (src);
    if (! a.pf.supported) { a.status = reasonToStatus (a.pf); return a; }
    a.reader.reset (sd::formatManager().createReaderFor (std::make_unique<HandleStream> (f, size)));
    if (! a.reader) { a.status = "unreadable"; return a; }
    if ((int) a.reader->numChannels != a.pf.channels || a.reader->lengthInSamples <= 0) { a.status = "unreadable"; a.reader.reset(); }
    return a;
}

std::string fileSha (const SourceFile& f, std::int64_t id, std::uint64_t& bytes)
{
    sd::Sha256 h; std::vector<unsigned char> buf (1u << 20); std::uint64_t off = 0; auto last = plat::nowMs();
    for (;;)
    {
        const auto n = f.readAt (off, buf.data(), buf.size()); if (n == 0) break;
        h.update (buf.data(), n); off += n;
        if (plat::nowMs() - last >= 50) { sendProgress (id, off); last = plat::nowMs(); }
    }
    bytes = off; return h.finishHex();
}

void writeLe (sd::Sha256& h, std::uint64_t v, int bytes) { std::uint8_t b[8]; for (int i = 0; i < bytes; ++i) b[i] = (std::uint8_t) (v >> (8 * i)); h.update (b, (size_t) bytes); }

// N01 §5.3 / L0b: every pass of one request uses the SAME deny-write handle (identify = fingerprint + facts)
mj::Value fingerprintOn (std::int64_t id, const SourceFile& f, const SourceFile::Meta& before, std::string* formatOut = nullptr)
{
    mj::Value r = mj::Value::object();
    std::uint64_t fileBytes = 0;
    const auto contentHash = fileSha (f, id, fileBytes);
    r.set ("content_hash", mj::Value::string (contentHash));
    auto a = admit (f, before.size);
    std::string status = a.status, digest, domainName; std::uint32_t layout = 0; std::int64_t nonFinite = 0; bool unverified = false;
    juce::int64 frames = 0; double rate = 0; int nch = 0;
    if (a.reader)
    {
        auto& rd = *a.reader;
        nch = (int) rd.numChannels; frames = rd.lengthInSamples; rate = rd.sampleRate;
        const bool isFloat = rd.usesFloatingPointData;
        if (frames > ((juce::int64) 1 << 31)) status = "too_large";
        else if (rd.bitsPerSample > 32 || (isFloat && rd.bitsPerSample == 64)) status = "unsupported";
        else
        {
            layout = a.pf.hasMask ? a.pf.channelMask : (nch == 1 ? 0x4u : nch == 2 ? 0x3u : 0u);
            constexpr int kBlock = 65536;
            std::vector<std::vector<int>> buf ((size_t) nch, std::vector<int> (kBlock));
            std::vector<int*> ptrs; for (auto& b : buf) ptrs.push_back (b.data());
            bool is24 = true, is32 = true, anyNonFinite = false;
            auto last = plat::nowMs(); std::uint64_t done = 0, total = (std::uint64_t) frames * 2;
            for (juce::int64 pos = 0; pos < frames && status == "ok"; pos += kBlock)          // pass 1: domain
            {
                const int n = (int) std::min<juce::int64> (kBlock, frames - pos);
                if (! rd.read (ptrs.data(), nch, pos, n, false)) { status = "truncated"; break; }
                for (int c = 0; c < nch; ++c)
                    for (int i = 0; i < n; ++i)
                    {
                        if (! isFloat) { if ((ptrs[(size_t) c][i] & 0xff) != 0) is24 = false; continue; }
                        const float fl = reinterpret_cast<const float*> (ptrs[(size_t) c])[i];
                        if (! std::isfinite (fl)) { anyNonFinite = true; ++nonFinite; continue; }
                        const double x = (double) fl;
                        if (is24) { const double q = x * 8388608.0; if (q != std::round (q) || std::abs (q) > 8388608.0) is24 = false; }
                        if (is32) { const double q = x * 2147483648.0; if (q != std::round (q) || std::abs (q) > 2147483648.0) is32 = false; }
                    }
                done += (std::uint64_t) n;
                if (plat::nowMs() - last >= 50) { sendProgress (id, fileBytes + done); last = plat::nowMs(); }
            }
            if (anyNonFinite) is24 = is32 = false;
            const char* dom = is24 ? "I24" : (is32 || ! isFloat) ? "I32" : "F32";
            domainName = dom;
            sd::Sha256 h;
            h.update ("DUDU-PCM-2", 10); h.update (dom, 3);
            writeLe (h, (std::uint32_t) juce::roundToInt (rd.sampleRate), 4); writeLe (h, (std::uint16_t) nch, 2);
            writeLe (h, (std::uint64_t) frames, 8); writeLe (h, layout, 4);
            // FLAC: verify the STREAMINFO MD5 over the decoded integer audio (as the core does)
            std::array<std::uint8_t, 16> flacMd5 {}; bool hasMd5 = false;
            if (a.pf.format == "flac") { if (f.readAt (26, flacMd5.data(), 16) == 16) for (auto x : flacMd5) hasMd5 |= x != 0; }
            const bool checkMd5 = a.pf.format == "flac" && hasMd5 && ! isFloat;
            sd::Md5 md5;
            const int fbits = (int) rd.bitsPerSample, fbytes = (fbits + 7) / 8;
            std::vector<std::uint8_t> md5row (checkMd5 ? (size_t) nch * (size_t) fbytes * kBlock : 0);
            for (juce::int64 pos = 0; pos < frames && status == "ok"; pos += kBlock)          // pass 2: hash
            {
                const int n = (int) std::min<juce::int64> (kBlock, frames - pos);
                if (! rd.read (ptrs.data(), nch, pos, n, false)) { status = "truncated"; break; }
                if (checkMd5)
                {
                    size_t k = 0;
                    for (int i = 0; i < n; ++i)
                        for (int c = 0; c < nch; ++c)
                        {
                            const juce::int32 v = ptrs[(size_t) c][i] >> (32 - fbits);
                            for (int b = 0; b < fbytes; ++b) md5row[k++] = (std::uint8_t) ((juce::uint32) v >> (8 * b));
                        }
                    md5.update (md5row.data(), k);
                }
                for (int i = 0; i < n; ++i)
                    for (int c = 0; c < nch; ++c)
                    {
                        const int iv = ptrs[(size_t) c][i];
                        if (! isFloat)
                        {
                            if (dom[1] == '2') writeLe (h, (juce::uint32) (iv >> 8), 4);
                            else writeLe (h, (juce::uint64) (juce::int64) iv, 8);
                        }
                        else
                        {
                            const float fl = reinterpret_cast<const float*> (ptrs[(size_t) c])[i];
                            if (dom[0] == 'I' && dom[1] == '2') writeLe (h, (juce::uint32) (juce::int32) std::llround ((double) fl * 8388608.0), 4);
                            else if (dom[0] == 'I') writeLe (h, (juce::uint64) std::llround ((double) fl * 2147483648.0), 8);
                            else { juce::uint32 bits; std::memcpy (&bits, &fl, 4); if (std::isnan (fl)) bits = 0x7FC00000u; writeLe (h, bits, 4); }
                        }
                    }
                done += (std::uint64_t) n;
                if (plat::nowMs() - last >= 50) { sendProgress (id, fileBytes + done); last = plat::nowMs(); }
            }
            (void) total;
            if (status == "ok")
            {
                digest = h.finishHex();
                if (checkMd5 && md5.finish() != flacMd5) status = "damaged";
                else if (anyNonFinite) status = "nonfinite";
                unverified = a.pf.format == "flac" && ! hasMd5;
            }
        }
    }
    const auto after = f.meta();
    r.set ("status", mj::Value::string (status));
    r.set ("pcm_id", mj::Value::string (digest)); r.set ("domain", mj::Value::string (domainName));
    r.set ("layout", mj::Value::integer ((std::int64_t) layout)); r.set ("nonfinite", mj::Value::integer (nonFinite));
    r.set ("frames", mj::Value::integer ((std::int64_t) frames)); r.set ("rate", mj::Value::real (rate)); r.set ("channels", mj::Value::integer (nch));
    r.set ("unverified", mj::Value::boolean (unverified));
    r.set ("admission", mj::Value::string (a.pf.supported ? "admitted" : a.pf.reason));
    r.set ("stable", mj::Value::boolean (sameMeta (before, after) && fileBytes == before.size));
    r.set ("fs", metaJson (before));
    r.set ("bytes", mj::Value::integer ((std::int64_t) fileBytes));
    if (formatOut) *formatOut = a.pf.format;
    return r;
}

void opFingerprint (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    sendResult (id, fingerprintOn (id, f, before));
}

// Exact facts: the whole file, streamed in blocks from the same admitted handle. Returns false with an error code.
// L0c C6 facts v2 (design D2 4.7, B1-11): sampler metadata from the container's chunk directory only - WAV/RF64 smpl +
// inst, AIFF INST + MARK, FLAC APPLICATION "riff" blocks carrying smpl/inst. Bounded: <= 1024 chunks / 128 blocks and
// <= 64 KiB per metadata chunk; nothing else is read. Anything else (or nothing found) is "unknown".
namespace meta
{
std::uint32_t le32 (const unsigned char* p) { return (std::uint32_t) p[0] | (std::uint32_t) p[1] << 8 | (std::uint32_t) p[2] << 16 | (std::uint32_t) p[3] << 24; }
std::uint32_t be32 (const unsigned char* p) { return (std::uint32_t) p[3] | (std::uint32_t) p[2] << 8 | (std::uint32_t) p[1] << 16 | (std::uint32_t) p[0] << 24; }
std::uint16_t be16 (const unsigned char* p) { return (std::uint16_t) ((p[0] << 8) | p[1]); }
mj::Value range (int lo, int hi) { mj::Value a = mj::Value::array(); a.a.push_back (mj::Value::integer (lo)); a.a.push_back (mj::Value::integer (hi)); return a; }
void parseSmpl (const std::vector<unsigned char>& d, mj::Value& out)
{
    if (d.size() < 36) return;
    const auto unity = le32 (d.data() + 12), frac = le32 (d.data() + 16), loops = le32 (d.data() + 28);
    if (unity <= 127) out.set ("root_note", mj::Value::integer (unity));
    out.set ("fine_tune_cents", mj::Value::real ((double) frac / 4294967296.0 * 100.0));
    mj::Value L = mj::Value::array();
    for (std::uint32_t i = 0; i < loops && i < 64 && 36 + 24 * (i + 1) <= d.size(); ++i)
    {
        const auto* q = d.data() + 36 + 24 * i;
        mj::Value lp = mj::Value::object();
        lp.set ("type", mj::Value::integer (le32 (q + 4))); lp.set ("start", mj::Value::integer (le32 (q + 8))); lp.set ("end", mj::Value::integer (le32 (q + 12)));
        L.a.push_back (std::move (lp));
    }
    out.set ("loops", L);
    out.set ("source", mj::Value::string ("smpl"));
}
void parseInstWav (const std::vector<unsigned char>& d, mj::Value& out)
{
    if (d.size() < 7) return;
    if (d[0] <= 127 && out.get ("root_note").type == mj::Type::Null) out.set ("root_note", mj::Value::integer (d[0]));
    out.set ("inst_fine_tune_cents", mj::Value::integer ((std::int8_t) d[1])); out.set ("gain_db", mj::Value::integer ((std::int8_t) d[2]));
    if (d[3] <= d[4] && d[4] <= 127) out.set ("key_range", range (d[3], d[4]));
    if (d[5] >= 1 && d[5] <= d[6] && d[6] <= 127) out.set ("vel_range", range (d[5], d[6]));
    out.set ("inst", mj::Value::boolean (true));
}
bool readChunk (const SourceFile& f, std::uint64_t off, std::uint64_t size, std::uint64_t fileSize, std::vector<unsigned char>& d)
{
    if (size > 65536 || off + size > fileSize) return false;
    d.resize ((size_t) size);
    return f.readAt (off, d.data(), d.size()) == d.size();
}
void riffChunks (const SourceFile& f, std::uint64_t from, std::uint64_t end, std::uint64_t fileSize, mj::Value& out)
{
    std::uint64_t off = from, ds64Data = 0; int n = 0;
    std::vector<unsigned char> d;
    while (off + 8 <= end && n++ < 1024)
    {
        unsigned char h[8];
        if (f.readAt (off, h, 8) != 8) break;
        const std::string id ((const char*) h, 4);
        std::uint64_t size = le32 (h + 4);
        if (id == "data" && size == 0xFFFFFFFFu && ds64Data) size = ds64Data;
        if (id == "ds64" && readChunk (f, off + 8, std::min<std::uint64_t> (size, 28), fileSize, d) && d.size() >= 16)
            ds64Data = (std::uint64_t) le32 (d.data() + 8) | (std::uint64_t) le32 (d.data() + 12) << 32;
        if (id == "smpl" && readChunk (f, off + 8, std::min<std::uint64_t> (size, 36 + 24 * 64), fileSize, d)) parseSmpl (d, out);
        if (id == "inst" && readChunk (f, off + 8, std::min<std::uint64_t> (size, 7), fileSize, d)) parseInstWav (d, out);
        if (size > end - off - 8) break;                              // B2-22: a chunk past the end ends the walk (no wrap)
        off += 8 + size + (size & 1);
    }
}
mj::Value sampler (const SourceFile& f, std::uint64_t size, const std::string& format)
{
    mj::Value out = mj::Value::object();
    unsigned char h[12] {};
    if (size >= 12 && f.readAt (0, h, 12) == 12)
    {
        const std::string a ((const char*) h, 4), b ((const char*) h + 8, 4);
        if ((a == "RIFF" || a == "RF64") && b == "WAVE") riffChunks (f, 12, size, size, out);
        else if (a == "FORM" && (b == "AIFF" || b == "AIFC"))
        {
            std::uint64_t off = 12; int n = 0; std::vector<unsigned char> d;
            while (off + 8 <= size && n++ < 1024)
            {
                unsigned char c[8];
                if (f.readAt (off, c, 8) != 8) break;
                const std::string id ((const char*) c, 4); const std::uint64_t len = be32 (c + 4);
                if (id == "INST" && readChunk (f, off + 8, std::min<std::uint64_t> (len, 20), size, d) && d.size() >= 20)
                {
                    if (d[0] <= 127) out.set ("root_note", mj::Value::integer (d[0]));
                    out.set ("inst_fine_tune_cents", mj::Value::integer ((std::int8_t) d[1]));
                    if (d[2] <= d[3] && d[3] <= 127) out.set ("key_range", range (d[2], d[3]));
                    if (d[4] >= 1 && d[4] <= d[5] && d[5] <= 127) out.set ("vel_range", range (d[4], d[5]));
                    out.set ("gain_db", mj::Value::integer ((std::int16_t) be16 (d.data() + 6)));
                    out.set ("sustain_loop_mode", mj::Value::integer (be16 (d.data() + 8)));
                    out.set ("source", mj::Value::string ("INST"));
                }
                if (id == "MARK" && readChunk (f, off + 8, len, size, d) && d.size() >= 2)
                    out.set ("markers", mj::Value::integer (std::min<int> (be16 (d.data()), 256)));
                off += 8 + len + (len & 1);
            }
        }
        else if (std::string ((const char*) h, 4) == "fLaC")
        {
            std::uint64_t off = 4; int n = 0; std::vector<unsigned char> d; bool last = false;
            while (! last && off + 4 <= size && n++ < 128)
            {
                unsigned char c[4];
                if (f.readAt (off, c, 4) != 4) break;
                last = (c[0] & 0x80) != 0; const int type = c[0] & 0x7f;
                const std::uint64_t len = (std::uint64_t) c[1] << 16 | (std::uint64_t) c[2] << 8 | c[3];
                if (type == 2 && len >= 12 && len <= 65536 && readChunk (f, off + 4, len, size, d) && std::string ((const char*) d.data(), 4) == "riff")
                {   // an embedded RIFF chunk (flac --keep-foreign-metadata)
                    const std::string id ((const char*) d.data() + 4, 4); const std::uint32_t csz = le32 (d.data() + 8);
                    std::vector<unsigned char> body (d.begin() + 12, d.begin() + 12 + std::min<std::size_t> (csz, d.size() - 12));
                    if (id == "smpl") parseSmpl (body, out);
                    if (id == "inst") parseInstWav (body, out);
                }
                off += 4 + len;
            }
        }
    }
    (void) format;
    if (out.o.empty()) return mj::Value::string ("unknown");
    return out;
}
} // namespace meta

bool factsOn (std::int64_t id, const SourceFile& f, const SourceFile::Meta& before, mj::Value& o, std::string& err)
{
    auto a = admit (f, before.size);
    if (! a.reader) { err = "not_admitted: " + a.status + " " + a.pf.reason; return false; }
    auto& rd = *a.reader;
    const int nch = (int) rd.numChannels, bits = (int) rd.bitsPerSample;
    const bool isFloat = rd.usesFloatingPointData;
    if ((! isFloat && (bits < 1 || bits > 32)) || (isFloat && bits != 32)) { err = "unsupported"; return false; }
    facts::Accumulator acc (nch, bits, isFloat, rd.sampleRate);
    constexpr int kBlock = 65536;
    std::vector<std::vector<int>> buf ((size_t) nch, std::vector<int> (kBlock));
    std::vector<int*> ptr; for (auto& b : buf) ptr.push_back (b.data());
    std::vector<const std::int32_t*> ip; for (auto& b : buf) ip.push_back (reinterpret_cast<const std::int32_t*> (b.data()));
    std::vector<const float*> fp; for (auto& b : buf) fp.push_back (reinterpret_cast<const float*> (b.data()));
    auto lastSend = plat::nowMs();
    for (juce::int64 pos = 0; pos < rd.lengthInSamples; pos += kBlock)
    {
        const int n = (int) std::min<juce::int64> (kBlock, rd.lengthInSamples - pos);
        if (! rd.read (ptr.data(), nch, pos, n, false)) { err = "truncated"; return false; }
        if (isFloat) acc.addFloat (fp.data(), n);
        else
        {
            for (auto& b : buf) for (int i = 0; i < n; ++i) b[(size_t) i] >>= (32 - bits);   // native, sign-extended
            acc.addInt (ip.data(), n);
        }
        if (plat::nowMs() - lastSend >= 50) { sendProgress (id, (std::uint64_t) (pos + n)); lastSend = plat::nowMs(); }
    }
    const auto r = acc.finish();
    const auto after = f.meta();
    o = mj::Value::object();
    o.set ("grid", mj::Value::string (r.grid)); o.set ("grid_bits_used", mj::Value::integer (r.gridBitsUsed));
    o.set ("container_bits", mj::Value::integer (r.containerBits)); o.set ("float", mj::Value::boolean (r.isFloat));
    o.set ("channels", mj::Value::integer (r.channels)); o.set ("frames", mj::Value::integer ((std::int64_t) r.frames)); o.set ("rate", mj::Value::real (r.rate));
    o.set ("digital_silence", mj::Value::boolean (r.digitalSilence));
    o.set ("exact_on_16bit_grid", mj::Value::boolean (r.exactOn16BitGrid)); o.set ("exact_on_24bit_grid", mj::Value::boolean (r.exactOn24BitGrid));
    o.set ("nonfinite", mj::Value::integer ((std::int64_t) r.nonFinite)); o.set ("over_full_scale", mj::Value::integer ((std::int64_t) r.overFullScale));
    mj::Value sc = mj::Value::array(); for (int c : r.silentChannels) sc.a.push_back (mj::Value::integer (c));
    o.set ("silent_channels", sc);
    mj::Value ic = mj::Value::array(); for (int c : r.invalidChannels) ic.a.push_back (mj::Value::integer (c));
    o.set ("invalid_channels", ic);
    o.set ("identity_undetermined", mj::Value::boolean (r.identityUndetermined));
    o.set ("identical_channels", mj::Value::boolean (r.identicalChannels)); o.set ("inverted_copy", mj::Value::boolean (r.invertedCopy));
    mj::Value ft = mj::Value::array(), fs = mj::Value::array(), pk = mj::Value::array();
    for (size_t c = 0; c < r.flatTopRuns.size(); ++c)
    { ft.a.push_back (mj::Value::integer ((std::int64_t) r.flatTopRuns[c])); fs.a.push_back (mj::Value::boolean (r.atFullScale[c])); pk.a.push_back (mj::Value::real (r.peak[c])); }
    o.set ("flat_top_runs", ft); o.set ("at_full_scale", fs); o.set ("peak", pk);
    o.set ("leading_silence_frames", mj::Value::integer ((std::int64_t) r.leadingSilenceFrames));
    // facts v2 (L-P7: compact) - RMS per channel as integer millionths of full scale; sampler metadata only when the
    // container has some (absent = unknown); the version is the row's column, not repeated here
    mj::Value rm = mj::Value::array(); for (double x : r.rms) rm.a.push_back (mj::Value::integer ((std::int64_t) std::llround (x * 1e6)));
    o.set ("rms_u", rm);
    if (auto sm = meta::sampler (f, before.size, a.pf.format); sm.type == mj::Type::Object) o.set ("sampler", sm);
    o.set ("stable", mj::Value::boolean (sameMeta (before, after)));
    return true;
}

void opFacts (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    mj::Value o; std::string err;
    if (! factsOn (id, f, before, o, err)) { sendError (id, err); return; }
    mj::Value fs = metaJson (before);                                          // facts_upgrade binds the result to the indexed file
#ifdef _WIN32
    fs.set ("mtime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.mtime)));
    fs.set ("ctime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.ctime)));
#else
    fs.set ("mtime_ns", mj::Value::integer (before.mtime));
    fs.set ("ctime_ns", mj::Value::integer (before.ctime));
#endif
    o.set ("fs", fs);
    sendResult (id, o);
}

// L0b (N01 §5.3, N11/N12 G1b entry constraint): ONE open with deny-write (Windows) serves the content hash, the PcmId
// and the exact facts; identity, size, LastWrite and ChangeTime are compared before and after every pass. The result
// echoes the request (root id, rel) so the host can bind it to its own record; times are reported in ns since the Unix
// epoch on every platform.
void opIdentify (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    if (! before.ok) { sendError (id, "stat_failed"); return; }
    std::string format;
    auto r = fingerprintOn (id, f, before, &format);
    r.set ("format", mj::Value::string (format));
    if (r.get ("status").s == "ok")
    {
        mj::Value facts; std::string err;
        if (factsOn (id, f, before, facts, err)) r.set ("facts", facts);
        else r.set ("facts_error", mj::Value::string (err));
    }
    const auto after = f.meta();
    r.set ("stable", mj::Value::boolean (sameMeta (before, after) && r.get ("bytes").i == (std::int64_t) before.size));
    r.set ("rel", req.get ("rel"));
    r.set ("root_id", req.get ("root_id"));
    mj::Value fs = metaJson (before);
#ifdef _WIN32
    fs.set ("mtime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.mtime)));
    fs.set ("ctime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.ctime)));
#else
    fs.set ("mtime_ns", mj::Value::integer (before.mtime));
    fs.set ("ctime_ns", mj::Value::integer (before.ctime));
#endif
    r.set ("fs", fs);
#ifdef _WIN32
    r.set ("write_denied_during_read", mj::Value::boolean (true));
#else
    r.set ("write_denied_during_read", mj::Value::boolean (false));   // Linux CI: detected, not prevented
#endif
    sendResult (id, r);
}

// L0b WP5 (N01 §4: audition decode only in workers; L-P4): one CHUNK per request - at most 65536 frames of the first two
// channels, float32 interleaved, base64. The host streams by asking for consecutive chunks, so no file is ever decoded
// whole (audition of long files streams). Non-finite samples are played as silence and out-of-range ones are clamped
// (never sent to a speaker), and how many were changed is reported. The result echoes the request and the file's
// identity, size and LastWrite so the host can refuse audio from a file that is no longer the indexed one.
// L0c C5 (design D2 4.4, B1-09): kit preview samples. The playback values of the pinned core's decodeSample(), produced
// here on the deny-write handle (the core opens by path): integer audio -> (float) (iv / 2^31), float audio -> the stored
// float, NO clamping. One chunk (<= 1 Mi frames) per request, planar float32 little-endian, base64. Playability (status,
// channels <= 2, non-finite, truncation, FLAC checksum, identity) is decided by the "fingerprint" op on the same lease;
// every chunk carries the file's metadata so the host binds all chunks to that one file.
void opKitDecode (std::int64_t id, const mj::Value& req)
{
    if (req.get ("start").type != mj::Type::Int || req.get ("frames").type != mj::Type::Int) { sendError (id, "bad_request"); return; }
    const auto start = req.get ("start").i, want = req.get ("frames").i;
    if (start < 0 || want < 1 || want > (1 << 20)) { sendError (id, "bad_request"); return; }
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    if (! before.ok) { sendError (id, "stat_failed"); return; }
    auto a = admit (f, before.size);
    if (! a.reader) { sendError (id, "not_playable:" + a.status); return; }
    auto& rd = *a.reader;
    const int nch = (int) rd.numChannels;
    if (nch < 1 || nch > 2) { sendError (id, "not_playable:channels"); return; }
    const bool isFloat = rd.usesFloatingPointData;
    const juce::int64 total = rd.lengthInSamples;
    const int n = (int) std::max<juce::int64> (0, std::min<juce::int64> (want, total - start));
    std::string pcm ((size_t) n * (size_t) nch * 4, '\0');
    std::int64_t nonFinite = 0;
    constexpr int kBlock = 65536;
    std::vector<std::vector<int>> buf ((size_t) nch, std::vector<int> (kBlock));
    std::vector<int*> ptrs; for (auto& b : buf) ptrs.push_back (b.data());
    auto* out = reinterpret_cast<unsigned char*> (pcm.data());
    for (int done = 0; done < n; done += kBlock)
    {
        const int m = std::min (kBlock, n - done);
        if (! rd.read (ptrs.data(), nch, start + done, m, false)) { sendError (id, "truncated"); return; }
        for (int c = 0; c < nch; ++c)
            for (int i = 0; i < m; ++i)
            {
                float v;
                if (! isFloat) v = (float) ((double) ptrs[(size_t) c][i] / 2147483648.0);
                else v = reinterpret_cast<const float*> (ptrs[(size_t) c])[i];
                if (! std::isfinite (v)) ++nonFinite;
                std::uint32_t u; std::memcpy (&u, &v, 4);
                auto* o = out + ((size_t) c * (size_t) n + (size_t) (done + i)) * 4;   // planar: channel c, frame done+i
                for (int b = 0; b < 4; ++b) o[b] = (unsigned char) (u >> (8 * b));
            }
    }
    const auto after = f.meta();
    mj::Value r = mj::Value::object();
    r.set ("rate", mj::Value::real (rd.sampleRate));
    r.set ("channels", mj::Value::integer (nch));
    r.set ("total_frames", mj::Value::integer ((std::int64_t) total));
    r.set ("start", mj::Value::integer (start));
    r.set ("frames", mj::Value::integer (n));
    r.set ("pcm", mj::Value::string (b64::encode (pcm.data(), pcm.size())));
    r.set ("nonfinite", mj::Value::integer (nonFinite));
    r.set ("stable", mj::Value::boolean (sameMeta (before, after)));
    r.set ("fs", metaJson (before));
    sendResult (id, r);
}

// L0d D1 (N01 §3 / §8): descriptor v1 for similarity - at most the first 30 s, the first 8 channels mixed to mono,
// analysis decode <= 256 MB float (30 s x 8 ch x 768 kHz is the bound). Non-finite samples refuse (no descriptor).
void opDescriptor (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    if (! before.ok) { sendError (id, "stat_failed"); return; }
    auto a = admit (f, before.size);
    if (! a.reader) { sendError (id, "not_playable:" + a.status); return; }
    auto& rd = *a.reader;
    const int nch = (int) std::min<unsigned int> (8u, rd.numChannels);
    const double rate = rd.sampleRate;
    if (! (rate >= 1000.0 && rate <= 768000.0)) { sendError (id, "not_playable:rate"); return; }
    const juce::int64 total = std::min<juce::int64> (rd.lengthInSamples, (juce::int64) std::llround (rate * 30.0));
    std::vector<float> mono ((size_t) std::max<juce::int64> (0, total), 0.0f);
    constexpr int kBlock = 65536;
    juce::AudioBuffer<float> buf (std::max (1, (int) rd.numChannels), kBlock);
    for (juce::int64 pos = 0; pos < total; pos += kBlock)
    {
        const int n = (int) std::min<juce::int64> (kBlock, total - pos);
        if (! rd.read (&buf, 0, n, pos, true, true)) { sendError (id, "truncated"); return; }
        for (int i = 0; i < n; ++i)
        {
            double s = 0; for (int c = 0; c < nch; ++c) { const float v = buf.getSample (c, i); if (! std::isfinite (v)) { sendError (id, "not_playable:nonfinite"); return; } s += v; }
            mono[(size_t) (pos + i)] = (float) (s / nch);
        }
    }
    const auto v = similarity::computeDescriptor (mono.data(), (std::int64_t) mono.size(), rate);
    const auto after = f.meta();
    mj::Value r = mj::Value::object();
    r.set ("descriptor", mj::Value::string (similarity::encode (v)));
    r.set ("version", mj::Value::integer (similarity::kDescriptorVersion));
    r.set ("partial", mj::Value::boolean (rd.lengthInSamples > total));                 // "analysis: partial (long file)"
    r.set ("stable", mj::Value::boolean (sameMeta (before, after)));
    mj::Value fs = metaJson (before);
#ifdef _WIN32
    fs.set ("mtime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.mtime)));
    fs.set ("ctime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.ctime)));
#else
    fs.set ("mtime_ns", mj::Value::integer (before.mtime));
    fs.set ("ctime_ns", mj::Value::integer (before.ctime));
#endif
    r.set ("fs", fs);
    sendResult (id, r);
}

void opAuditionDecode (std::int64_t id, const mj::Value& req)
{
    if (req.get ("start").type != mj::Type::Int || req.get ("frames").type != mj::Type::Int) { sendError (id, "bad_request"); return; }
    const auto start = req.get ("start").i, want = req.get ("frames").i;
    if (start < 0 || want < 1 || want > 65536) { sendError (id, "bad_request"); return; }
    SourceFile f;
    if (! f.open (req)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    if (! before.ok) { sendError (id, "stat_failed"); return; }
    auto a = admit (f, before.size);
    if (! a.reader) { sendError (id, "not_playable:" + a.status); return; }
    auto& rd = *a.reader;
    const int nch = (int) std::min<unsigned int> (2u, rd.numChannels);
    const juce::int64 total = rd.lengthInSamples;
    const int n = (int) std::max<juce::int64> (0, std::min<juce::int64> (want, total - start));
    std::string pcm;
    std::int64_t sanitized = 0;
    if (n > 0)
    {
        juce::AudioBuffer<float> buf (nch, n);
        if (! rd.read (&buf, 0, n, start, true, nch > 1)) { sendError (id, "truncated"); return; }
        pcm.resize ((size_t) n * (size_t) nch * 4);
        auto* out = reinterpret_cast<unsigned char*> (pcm.data());
        for (int i = 0; i < n; ++i)
            for (int c = 0; c < nch; ++c)
            {
                float v = buf.getSample (c, i);
                if (! std::isfinite (v)) { v = 0.0f; ++sanitized; }
                else if (v > 1.0f || v < -1.0f) { v = v > 0 ? 1.0f : -1.0f; ++sanitized; }
                std::uint32_t u; std::memcpy (&u, &v, 4);
                for (int b = 0; b < 4; ++b) *out++ = (unsigned char) (u >> (8 * b));
            }
    }
    const auto after = f.meta();
    mj::Value r = mj::Value::object();
    r.set ("rate", mj::Value::real (rd.sampleRate));
    r.set ("channels", mj::Value::integer (nch));
    r.set ("source_channels", mj::Value::integer ((std::int64_t) rd.numChannels));
    r.set ("total_frames", mj::Value::integer ((std::int64_t) total));
    r.set ("start", mj::Value::integer (start));
    r.set ("frames", mj::Value::integer (n));
    r.set ("pcm", mj::Value::string (b64::encode (pcm.data(), pcm.size())));
    r.set ("sanitized", mj::Value::integer (sanitized));
    r.set ("stable", mj::Value::boolean (sameMeta (before, after)));
    r.set ("rel", req.get ("rel"));
    r.set ("root_id", req.get ("root_id"));
    mj::Value fs = metaJson (before);
#ifdef _WIN32
    fs.set ("mtime_ns", mj::Value::integer (plat::fileTimeToUnixNs ((std::int64_t) before.mtime)));
#else
    fs.set ("mtime_ns", mj::Value::integer (before.mtime));
#endif
    r.set ("fs", fs);
    sendResult (id, r);
}
#endif

void opSelfcheck (std::int64_t id)
{
    mj::Value r = mj::Value::object();
    r.set ("role", mj::Value::string (gRole));
#ifdef _WIN32
    HANDLE tok = nullptr;
    if (OpenProcessToken (GetCurrentProcess(), TOKEN_QUERY, &tok))
    {
        DWORD len = 0; GetTokenInformation (tok, TokenIntegrityLevel, nullptr, 0, &len);
        std::vector<unsigned char> b (len);
        if (len && GetTokenInformation (tok, TokenIntegrityLevel, b.data(), len, &len))
        {
            auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*> (b.data());
            const DWORD rid = *GetSidSubAuthority (tml->Label.Sid, (DWORD) (*GetSidSubAuthorityCount (tml->Label.Sid) - 1));
            r.set ("integrity_rid", mj::Value::integer ((std::int64_t) rid));
        }
        len = 0; GetTokenInformation (tok, TokenPrivileges, nullptr, 0, &len);
        std::vector<unsigned char> pb (len);
        if (len && GetTokenInformation (tok, TokenPrivileges, pb.data(), len, &len))
            r.set ("privileges", mj::Value::integer ((std::int64_t) reinterpret_cast<TOKEN_PRIVILEGES*> (pb.data())->PrivilegeCount));
        CloseHandle (tok);
    }
    BOOL inJob = FALSE; IsProcessInJob (GetCurrentProcess(), nullptr, &inJob);
    r.set ("in_job", mj::Value::boolean (inJob != FALSE));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li {};
    if (QueryInformationJobObject (nullptr, JobObjectExtendedLimitInformation, &li, sizeof li, nullptr))
    {
        r.set ("job_memory_limit", mj::Value::integer ((std::int64_t) li.JobMemoryLimit));
        r.set ("active_process_limit", mj::Value::integer ((std::int64_t) li.BasicLimitInformation.ActiveProcessLimit));
        r.set ("kill_on_close", mj::Value::boolean ((li.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0));
        r.set ("breakaway_ok", mj::Value::boolean ((li.BasicLimitInformation.LimitFlags & (JOB_OBJECT_LIMIT_BREAKAWAY_OK | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK)) != 0));
    }
#else
    r.set ("integrity_rid", mj::Value::integer (-1));
    r.set ("in_job", mj::Value::boolean (false));
#endif
    sendResult (id, r);
}

#ifdef SLD_WORKER_TEST_OPS
// Adversarial behaviours used only by the boundary tests (compiled into sld_testworker, never into the product exe).
bool testOp (std::int64_t id, const std::string& op, const mj::Value& req)
{
    if (op == "test_crash")
    {
#ifdef _WIN32
        *(volatile int*) (std::uintptr_t) req.get ("addr").i = 1;
#endif
        std::abort();
    }
    if (op == "test_alloc")
    {
        const auto mb = (std::size_t) req.get ("mb").i;
        std::vector<char> v (mb << 20);
        for (std::size_t i = 0; i < v.size(); i += 4096) v[i] = (char) i;
        sendResult (id, mj::Value::integer ((std::int64_t) v.size()));
        return true;
    }
    if (op == "test_hang") { for (;;) std::this_thread::sleep_for (std::chrono::seconds (1)); }
    if (op == "test_spin")
    {
        for (std::uint64_t i = 1;; ++i) { sendProgress (id, i); std::this_thread::sleep_for (std::chrono::milliseconds (20)); }
    }
    if (op == "test_garbage")
    {
        const unsigned char hdr[4] = { 0xff, 0xff, 0xff, 0x7f };
#ifdef _WIN32
        DWORD w; WriteFile ((HANDLE) gOut, hdr, 4, &w, nullptr);
#else
        (void) ! ::write (gOut, hdr, 4);
#endif
        std::this_thread::sleep_for (std::chrono::seconds (60));
        return true;
    }
    if (op == "test_badjson") { writeFrame (gOut, "{\"id\":"); return true; }
    // N09 SLD-G1a-006 adversarial frames
    if (op == "test_flood_stale")       // frames for an older request id, forever
    {
        const std::string big (req.get ("bytes").i > 0 ? (size_t) req.get ("bytes").i : 16, 'x');
        for (;;) { auto r = reply (id - 1); r.set ("progress", mj::Value::integer (1)); writeFrame (gOut, mj::write (r)); if (big.size() > 16) writeFrame (gOut, "{\"id\":" + std::to_string (id - 1) + ",\"progress\":\"" + big + "\"}"); }
    }
    if (op == "test_flood_same_progress") { for (;;) sendProgress (id, 5); }
    if (op == "test_flood_big")         // valid but huge frames that the host must not queue without limit
    {
        const std::string big ((size_t) 15 << 20, 'y');
        for (;;) { mj::Value r = reply (id - 1); r.set ("pad", mj::Value::string (big)); writeFrame (gOut, mj::write (r)); }
    }
    if (op == "test_unknown_frame") { auto r = reply (id); r.set ("surprise", mj::Value::integer (1)); send (r); std::this_thread::sleep_for (std::chrono::seconds (60)); return true; }
    if (op == "test_future_id") { auto r = reply (id + 5); r.set ("ok", mj::Value::boolean (true)); r.set ("result", mj::Value::integer (1)); send (r); std::this_thread::sleep_for (std::chrono::seconds (60)); return true; }
    if (op == "test_partial_then_exit") { const unsigned char hdr[4] = { 100, 0, 0, 0 }; 
#ifdef _WIN32
        DWORD w; WriteFile ((HANDLE) gOut, hdr, 4, &w, nullptr); WriteFile ((HANDLE) gOut, "{\"id\"", 6, &w, nullptr);
#else
        (void) ! ::write (gOut, hdr, 4); (void) ! ::write (gOut, "{\"id\"", 6);
#endif
        std::_Exit (0); }
    if (op == "test_stop_reading") { sendResult (id, mj::Value::integer (1)); std::this_thread::sleep_for (std::chrono::seconds (60)); return true; }   // replies, then never reads again
    if (op == "test_slow_ok") { std::this_thread::sleep_for (std::chrono::milliseconds (req.get ("ms").i)); sendResult (id, mj::Value::integer (1)); return true; }
    if (op == "test_trywrite")
    {
        const std::string p = req.get ("path").s;
#ifdef _WIN32
        HANDLE h = CreateFileW (plat::widen (p).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool ok = h != INVALID_HANDLE_VALUE; const DWORD e = ok ? 0 : GetLastError();
        if (ok) CloseHandle (h);
        mj::Value r = mj::Value::object(); r.set ("created", mj::Value::boolean (ok)); r.set ("error", mj::Value::integer ((std::int64_t) e));
#else
        const int fd = ::open (p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        const bool ok = fd >= 0; const int e = ok ? 0 : errno; if (ok) ::close (fd);
        mj::Value r = mj::Value::object(); r.set ("created", mj::Value::boolean (ok)); r.set ("error", mj::Value::integer (e));
#endif
        sendResult (id, r);
        return true;
    }
    if (op == "test_exit") { std::exit ((int) req.get ("code").i); }
    return false;
}
#endif

int loop()
{
    for (;;)
    {
        std::string frame;
        const auto st = readFrame (gIn, frame);
        if (st == ReadStatus::Eof) return 0;
        if (st != ReadStatus::Ok) return 2;
        mj::Value req; std::string err;
        if (! mj::parse (frame, req, err)) { sendError (-1, "bad_request_json"); continue; }
        const auto id = req.get ("id").i;
        const auto& op = req.get ("op").s;
        if (op == "selfcheck") opSelfcheck (id);
        else if (op == "hash" && gRole == "scan") opHash (id, req);
        else if (op == "preflight" && gRole == "scan") opPreflight (id, req);
        else if (op == "meta_check" && gRole == "scan") opMetaCheck (id, req);   // metadata only (no decoder needed)
#ifdef SLD_WORKER_JUCE
        else if (op == "fingerprint" && gRole == "scan") opFingerprint (id, req);
        else if (op == "facts" && gRole == "scan") opFacts (id, req);
        else if (op == "facts_upgrade" && gRole == "scan") opFacts (id, req);   // facts v2 for rows indexed with v1
        else if (op == "identify" && gRole == "scan") opIdentify (id, req);
        else if (op == "audition_decode" && gRole == "audition") opAuditionDecode (id, req);
        else if (op == "kit_decode" && gRole == "scan") opKitDecode (id, req);
        else if (op == "descriptor" && gRole == "scan") opDescriptor (id, req);
#endif
        else if (op == "shutdown") return 0;
#ifdef SLD_WORKER_TEST_OPS
        else if (testOp (id, op, req)) {}
#endif
        else sendError (id, "unknown_op_for_role");
    }
}
} // namespace

bool isWorkerInvocation (int argc, char** argv) { return argc >= 3 && std::strcmp (argv[1], "--worker") == 0; }

int workerMain (int argc, char** argv)
{
    if (! isWorkerInvocation (argc, argv)) return 64;
    gRole = argv[2];
    if (gRole != "scan" && gRole != "audition" && gRole != "render") return 64;
    for (int i = 3; i + 1 < argc; ++i) if (std::strcmp (argv[i], "--scratch") == 0) gScratch = argv[i + 1];
#ifdef _WIN32
    SetErrorMode (SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    gIn = GetStdHandle (STD_INPUT_HANDLE); gOut = GetStdHandle (STD_OUTPUT_HANDLE);
    SetStdHandle (STD_OUTPUT_HANDLE, nullptr);
#else
    // keep the IPC pipe private: anything printed to stdout by accident goes to /dev/null, not into the protocol
    gIn = 0; gOut = ::dup (1);
    const int devnull = ::open ("/dev/null", O_WRONLY | O_CLOEXEC);
    if (devnull >= 0) { ::dup2 (devnull, 1); ::close (devnull); }
    ::fcntl (gOut, F_SETFD, FD_CLOEXEC);
#endif
    try { return loop(); }
    catch (const std::bad_alloc&) { std::_Exit (kExitLimit); }
}
} // namespace sld::worker
