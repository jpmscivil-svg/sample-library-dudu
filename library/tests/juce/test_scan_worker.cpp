// L0b WP2: the scanner with the PRODUCT identifier - real scan workers (leased, at most 2), one deny-write open per
// file computing ContentHash + PcmId + exact facts, results bound to the request and to the listing.
#include "T.h"
#include "JuceUtil.h"
#include "scan/WorkerIdentifier.h"
#include "util/Platform.h"
#include <filesystem>
#include <fstream>
#include <thread>

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::vector<float> tone (double hz, int n = 24000)
{
    std::vector<float> v ((size_t) n);
    for (int i = 0; i < n; ++i) v[(size_t) i] = (float) std::round (0.4 * std::sin (2 * 3.14159265358979 * hz * i / 48000.0) * 32767) / 32768.0f;
    return v;
}
} // namespace

TEST (ScanWorker, RealWorkersIdentifyEveryFormatAndPcmIdSpansContainers)
{
    const auto base = fsys::path (sldt::tempDir ("scanw"));
    const auto src = base / "Src";
    // genre-neutral material: a pitched tone, a noise burst, a two-channel pad; the same audio in WAV/AIFF/FLAC
    for (auto d : { "Keys", "Vox", "Drums" }) fsys::create_directories (src / d);
    const auto t = tone (220);
    sldj::writeAudio (jf (src / "Keys" / "a220.wav"), { t }, 48000, 24);
    sldj::writeAudio (jf (src / "Keys" / "a220.aif"), { t }, 48000, 24, "aiff");
    sldj::writeAudio (jf (src / "Keys" / "a220.flac"), { t }, 48000, 24, "flac");
    sldj::writeAudio (jf (src / "Vox" / "breath.wav"), { tone (330, 12000), tone (331, 12000) }, 48000, 16);
    sldj::writeAudio (jf (src / "Drums" / "hit.wav"), { tone (60, 4800) }, 44100, 16);
    { std::ofstream (src / "Drums" / "broken.wav", std::ios::binary) << "RIFF\x10\x00\x00\x00WAVEjunk"; }   // not admitted
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg;
    CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
    store::Index idx; CHECK (idx.open (reg, "data").ok);
    fs::SafeWriter w (reg);
    worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data");
    scan::WorkerIdentifier id (pool);
    scan::Scanner sc (idx, reg, id);
    const auto r = sc.scanRoot ("src", { 2, 3 });
    sldt::note ("scan", "completed=" + std::to_string (r.completed) + " identified=" + std::to_string (r.identified) + " unsupported=" + std::to_string (r.unsupported)
                + " failed=" + std::to_string (r.failed) + " quarantined=" + std::to_string (r.quarantined) + " error=" + r.error);
    CHECK (r.completed); CHECK_EQ (r.identified, 5); CHECK_EQ (r.unsupported, 1); CHECK_EQ (r.failed, 0); CHECK_EQ (r.quarantined, 0);
    CHECK (pool.liveCount() <= 2);
    // T-DUP-1a basics: one PcmId across WAV / AIFF / FLAC, three different ContentHashes
    CHECK_EQ (idx.db().scalarInt ("SELECT count(DISTINCT pcm_id) FROM files WHERE rel_path LIKE 'Keys/a220.%'").value_or (-1), 1);
    CHECK_EQ (idx.db().scalarInt ("SELECT count(DISTINCT content_hash) FROM files WHERE rel_path LIKE 'Keys/a220.%'").value_or (-1), 3);
    const auto byPcm = idx.exactGroups (true, 100);
    CHECK_EQ (byPcm.size(), (size_t) 1);
    if (! byPcm.empty()) CHECK_EQ (byPcm[0].total, 3);
    // container facts are stored per ContentHash
    CHECK_EQ (idx.db().scalarInt ("SELECT count(*) FROM container_facts").value_or (-1), 5);
    // the broken file: content identity kept (stable, bound), no PcmId, reason recorded
    std::vector<store::Row> b; idx.db().query ("SELECT state, content_hash IS NOT NULL, pcm_id IS NULL, detail FROM files WHERE rel_path = 'Drums/broken.wav'", {}, b);
    CHECK_EQ (b.size(), (size_t) 1);
    if (! b.empty()) { CHECK (std::get<std::string> (b[0][0]) == "unsupported"); CHECK_EQ (std::get<std::int64_t> (b[0][1]), 1); CHECK_EQ (std::get<std::int64_t> (b[0][2]), 1); sldt::note ("broken_detail", std::get<std::string> (b[0][3])); }
    // rescan: nothing re-identified
    const auto r2 = sc.scanRoot ("src", { 2, 3 });
    CHECK (r2.completed); CHECK_EQ (r2.identified, 0); CHECK_EQ (r2.unchanged, 5);
}

TEST (ScanWorker, LeasesAreExclusiveAndCapped)
{
    const auto base = fsys::path (sldt::tempDir ("scanw-lease"));
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data");
    std::string e1, e2, e3;
    auto a = pool.lease ("scan", e1);
    auto b = pool.lease ("scan", e2);
    CHECK (a && b); CHECK (a.get() != b.get()); CHECK (a.serial() != b.serial());
    auto c = pool.lease ("scan", e3, 200);               // the cap (2) is reached: waits, then refuses
    CHECK (! c); CHECK_EQ (e3, std::string ("worker_cap_reached"));
    // a released lease is reused (no third process), even by another thread
    worker::Worker* first = a.get();
    std::thread t ([&] { a = {}; });
    t.join();
    std::string e4; auto d = pool.lease ("scan", e4, 2000);
    CHECK (d); CHECK (d.get() == first);
    // a retired lease frees its slot for a NEW worker instance
    const auto oldSerial = d.serial();
    d.retire();
    std::string e5; auto f = pool.lease ("scan", e5, 2000);
    CHECK (f); CHECK (f.serial() != oldSerial);
    CHECK (pool.liveCount() <= 2);
}
