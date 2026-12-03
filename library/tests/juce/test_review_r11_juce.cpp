// Adversarial review R11 (of f77fd36), JUCE worker part: a failure = defect. Synthetic data only.
#include "T.h"
#include "scan/WorkerIdentifier.h"
#include "util/Platform.h"
#include "util/MiniJson.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
std::string s8r (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
void le (std::ofstream& f, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) f.put ((char) (v >> (8 * i))); }
// a valid 24-bit PCM WAV (WAVE_FORMAT_EXTENSIBLE) of `frames` x `ch` with low-level noise (written in 1 MB blocks)
void writeBigWav (const fsys::path& p, int ch, std::uint64_t frames)
{
    std::ofstream f (p, std::ios::binary);
    const std::uint64_t data = frames * (std::uint64_t) ch * 3;
    f.write ("RIFF", 4); le (f, 4 + 8 + 40 + 8 + data, 4); f.write ("WAVE", 4);
    f.write ("fmt ", 4); le (f, 40, 4); le (f, 0xFFFE, 2); le (f, (std::uint64_t) ch, 2); le (f, 48000, 4); le (f, 48000ull * ch * 3, 4); le (f, (std::uint64_t) ch * 3, 2); le (f, 24, 2);
    le (f, 22, 2); le (f, 24, 2); le (f, 0, 4);
    const unsigned char guid[16] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
    f.write ((const char*) guid, 16);
    f.write ("data", 4); le (f, data, 4);
    std::vector<char> blk (1u << 20); std::mt19937 rng (7);
    for (auto& c : blk) c = (char) (rng() & 0x0F);                               // quiet, non-silent, never full scale
    for (std::uint64_t left = data; left > 0;) { const auto n = (size_t) std::min<std::uint64_t> (left, blk.size()); f.write (blk.data(), (std::streamsize) n); left -= n; }
}
} // namespace

// R11-D: opIdentify reports progress as bytes during the hash pass and as fileBytes + frames during the two PcmId passes,
// then calls factsOn, which reports pos + n (FRAMES, from 0). The host counts progress only when it INCREASES
// (Worker::wait), so the whole exact-facts pass of every file is invisible to the stall watchdog: a valid file whose facts
// pass alone takes longer than WorkerLimits::stallMs (30 s in the product) is killed as "stalled" and QUARANTINED, while
// every pass is making progress. Shown with stallMs lowered so the file stays small; the measured durations give the
// product threshold.
TEST (ReviewR11Juce, ExactFactsPassIsInvisibleToTheStallWatchdog)
{
    const auto base = fsys::path (sldt::tempDir ("r11-d"));
    fsys::create_directories (base / "Src");
    std::uint64_t frames = 6'000'000; if (const char* e = std::getenv ("SLD_R11_FRAMES")) frames = std::strtoull (e, nullptr, 10);
    writeBigWav (base / "Src" / "multitrack.wav", 8, frames);
    const auto bytes = fsys::file_size (base / "Src" / "multitrack.wav");
    const auto st = plat::statNoFollow (s8r (base / "Src"));
    scan::IdentifyRequest q; q.rootId = "src"; q.rootPath = s8r (base / "Src"); q.rel = "multitrack.wav"; q.rootIdentity = { st.volume, st.idHigh, st.idLow };
    // 1. control: generous watchdog - the file is valid and identifies; the time of each kind of pass is measured
    double tIdentify = 0, tFacts = 0;
    {
        worker::WorkerLimits lim; lim.stallMs = 600000;
        worker::WorkerPool pool (SLD_PRODUCT_EXE, nullptr, {}, lim);
        scan::WorkerIdentifier id (pool);
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = id.identify (q);
        tIdentify = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
        sldt::note ("control", "status=" + std::to_string ((int) r.status) + " detail=" + r.detail + " facts=" + std::string (r.factsJson.empty() ? "none" : "present"));
        CHECK (r.status == scan::IdentifyResult::Ok);
        std::string err; auto lease = pool.lease ("scan", err, 10000);
        mj::Value req = mj::Value::object(); req.set ("op", mj::Value::string ("facts")); req.set ("root", mj::Value::string (q.rootPath));
        mj::Value rid = mj::Value::object(); rid.set ("volume", mj::Value::integer ((std::int64_t) st.volume)); rid.set ("id_hi", mj::Value::integer ((std::int64_t) st.idHigh)); rid.set ("id_lo", mj::Value::integer ((std::int64_t) st.idLow));
        req.set ("root_id", rid); req.set ("rel", mj::Value::string (q.rel));
        const auto t1 = std::chrono::steady_clock::now();
        if (lease) { const auto c = lease.get()->call (req, 0); CHECK (c.kind == worker::CallResult::Ok); }
        tFacts = std::chrono::duration<double> (std::chrono::steady_clock::now() - t1).count();
    }
    // 2. a watchdog shorter than the facts pass but far longer than any gap between progress frames of a pass (50 ms)
    const int stall = std::max (1000, (int) (tFacts * 1000 * 0.6));
    worker::WorkerLimits lim; lim.stallMs = stall;
    worker::WorkerPool pool (SLD_PRODUCT_EXE, nullptr, {}, lim);
    scan::WorkerIdentifier id (pool);
    const auto r = id.identify (q);
    sldt::note ("measured", std::to_string (bytes >> 20) + " MiB 8ch/24-bit WAV: identify " + std::to_string (tIdentify).substr (0, 5) + " s, facts pass alone "
                            + std::to_string (tFacts).substr (0, 5) + " s (" + std::to_string ((long long) ((double) (bytes >> 20) / tFacts)) + " MiB/s); stallMs=" + std::to_string (stall)
                            + " -> status=" + std::to_string ((int) r.status) + " detail=" + r.detail
                            + "; product stallMs 30000 => any file whose facts pass exceeds 30 s (~" + std::to_string ((long long) (30.0 * (double) (bytes >> 20) / tFacts)) + " MiB at this speed, less on a slow/uncached disk) is quarantined");
    CHECK (r.status != scan::IdentifyResult::Quarantined);                    // a progressing, valid file is never "stalled"
}
