#include "WorkerMain.h"
#include "Ipc.h"
#include "Preflight.h"
#include "sd/Sha256.h"
#include "util/MiniJson.h"
#include "util/Platform.h"
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>
#ifdef SLD_WORKER_JUCE
 #include "sd/Audio.h"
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
    auto r = reply (id); r.set ("progress", mj::Value::integer ((std::int64_t) bytes)); send (r);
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
    struct Meta { std::uint64_t volume = 0, idHi = 0, idLo = 0, size = 0; std::int64_t mtime = 0, ctime = 0; bool ok = false; };

    bool open (const std::string& path)
    {
#ifdef _WIN32
        h = CreateFileW (plat::widen (path).c_str(), GENERIC_READ, FILE_SHARE_READ /* deny write + delete */, nullptr, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            const DWORD e = GetLastError();
            error = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? "busy" : e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? "not_found" : "open_failed";
            return false;
        }
        FILE_BASIC_INFO b {}; FILE_STANDARD_INFO s {};
        if (! GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b) || ! GetFileInformationByHandleEx (h, FileStandardInfo, &s, sizeof s))
        { error = "open_failed"; return false; }
        if (b.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { error = "link"; return false; }
        if (s.Directory) { error = "not_regular"; return false; }
#else
        fd = ::open (path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
        if (fd < 0) { error = errno == ELOOP ? "link" : errno == ENOENT ? "not_found" : "open_failed"; return false; }
        struct stat st {}; if (fstat (fd, &st) != 0 || ! S_ISREG (st.st_mode)) { error = "not_regular"; return false; }
        fcntl (fd, F_SETFL, fcntl (fd, F_GETFL) & ~O_NONBLOCK);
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
        m.size = (std::uint64_t) s.EndOfFile.QuadPart; m.mtime = b.LastWriteTime.QuadPart; m.ctime = b.ChangeTime.QuadPart;
#else
        struct stat st {}; if (fstat (fd, &st) != 0) return m;
        m.volume = (std::uint64_t) st.st_dev; m.idLo = (std::uint64_t) st.st_ino; m.size = (std::uint64_t) st.st_size;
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
    return v;
}
bool sameMeta (const SourceFile::Meta& a, const SourceFile::Meta& b)
{
    return a.ok && b.ok && a.volume == b.volume && a.idHi == b.idHi && a.idLo == b.idLo && a.size == b.size && a.mtime == b.mtime && a.ctime == b.ctime;
}

void opHash (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    if (! f.open (req.get ("path").s)) { sendError (id, f.error); return; }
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
    if (! f.open (req.get ("path").s)) { sendError (id, f.error); return; }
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
// PcmId (DUDU-PCM-2) through the pinned core decoder, with the deny-write sentinel held for the whole decode.
const char* statusCode (sd::SampleStatus s)
{
    switch (s)
    {
        case sd::SampleStatus::Ok: return "ok"; case sd::SampleStatus::Missing: return "missing"; case sd::SampleStatus::Changed: return "changed";
        case sd::SampleStatus::Unreadable: return "unreadable"; case sd::SampleStatus::Truncated: return "truncated"; case sd::SampleStatus::Empty: return "empty";
        case sd::SampleStatus::NonFinite: return "nonfinite"; case sd::SampleStatus::Unsupported: return "unsupported"; case sd::SampleStatus::TooLarge: return "too_large";
        case sd::SampleStatus::Damaged: return "damaged";
    }
    return "unknown";
}

void opFingerprint (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    const auto& path = req.get ("path").s;
    if (! f.open (path)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    const auto d = sd::fingerprintFile (juce::File (juce::String::fromUTF8 (path.c_str())));
    const auto after = f.meta();
    mj::Value r = mj::Value::object();
    r.set ("status", mj::Value::string (statusCode (d.status)));
    r.set ("pcm_id", mj::Value::string (d.fp.digest)); r.set ("domain", mj::Value::string (d.fp.domain));
    r.set ("layout", mj::Value::integer ((std::int64_t) d.fp.layout)); r.set ("nonfinite", mj::Value::integer ((std::int64_t) d.fp.nonFinite));
    r.set ("content_hash", mj::Value::string (d.fileHash));
    r.set ("frames", mj::Value::integer ((std::int64_t) d.frames)); r.set ("rate", mj::Value::real (d.rate)); r.set ("channels", mj::Value::integer (d.fileChannels));
    r.set ("unverified", mj::Value::boolean (d.unverified));
    r.set ("stable", mj::Value::boolean (sameMeta (before, after)));
    r.set ("fs", metaJson (before));
    sendResult (id, r);
}
// Exact facts: the whole file, streamed in blocks through the pinned core's format readers (sentinel held).
void opFacts (std::int64_t id, const mj::Value& req)
{
    SourceFile f;
    const auto& path = req.get ("path").s;
    if (! f.open (path)) { sendError (id, f.error); return; }
    const auto before = f.meta();
    std::unique_ptr<juce::AudioFormatReader> rd (sd::formatManager().createReaderFor (juce::File (juce::String::fromUTF8 (path.c_str()))));
    if (! rd) { sendError (id, "unreadable"); return; }
    const int nch = (int) rd->numChannels, bits = (int) rd->bitsPerSample;
    const bool isFloat = rd->usesFloatingPointData;
    if (nch < 1 || nch > 64 || rd->lengthInSamples <= 0) { sendError (id, "unsupported"); return; }
    if (! isFloat && (bits < 1 || bits > 32)) { sendError (id, "unsupported"); return; }
    if (isFloat && bits != 32) { sendError (id, "unsupported"); return; }
    facts::Accumulator acc (nch, bits, isFloat, rd->sampleRate);
    constexpr int kBlock = 65536;
    std::vector<std::vector<int>> buf ((size_t) nch, std::vector<int> (kBlock));
    std::vector<int*> ptr; for (auto& b : buf) ptr.push_back (b.data());
    std::vector<const std::int32_t*> ip; for (auto& b : buf) ip.push_back (reinterpret_cast<const std::int32_t*> (b.data()));
    std::vector<const float*> fp; for (auto& b : buf) fp.push_back (reinterpret_cast<const float*> (b.data()));
    auto lastSend = plat::nowMs();
    for (juce::int64 pos = 0; pos < rd->lengthInSamples; pos += kBlock)
    {
        const int n = (int) std::min<juce::int64> (kBlock, rd->lengthInSamples - pos);
        if (! rd->read (ptr.data(), nch, pos, n, false)) { sendError (id, "truncated"); return; }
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
    mj::Value o = mj::Value::object();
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
    o.set ("stable", mj::Value::boolean (sameMeta (before, after)));
    sendResult (id, o);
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
#ifdef SLD_WORKER_JUCE
        else if (op == "fingerprint" && gRole == "scan") opFingerprint (id, req);
        else if (op == "facts" && gRole == "scan") opFacts (id, req);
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
