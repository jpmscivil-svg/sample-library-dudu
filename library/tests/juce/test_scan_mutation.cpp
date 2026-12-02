// L0b / N01 §5.3 / N19 F: T-MUT-1…4 with the PRODUCT identifier (real leased workers, one deny-write open per file).
//  T-MUT-1 writes while the file is read: never verified content that does not belong to the metadata recorded with it.
//  T-MUT-2 replacement between listing and read (new file id under the same name): unstable, never verified; next scan verifies.
//  T-MUT-3 same-size edit with every timestamp put back: invisible to metadata (documented limitation) and caught by a
//          verify scan (re-hash) as a replacement - user data offered, never moved silently.
//  T-MUT-4 hard links: another name for the same file is indexed as its own location; removing a name never loses or
//          moves user data of the other.
#include "T.h"
#include "JuceUtil.h"
#include "scan/WorkerIdentifier.h"
#include "sd/Sha256.h"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string sha (const fsys::path& p) { std::ifstream in (p, std::ios::binary); std::string b ((std::istreambuf_iterator<char> (in)), {}); sd::Sha256 h; h.update (b.data(), b.size()); return h.finishHex(); }
std::vector<float> tone (int n, double hz) { std::vector<float> v ((size_t) n); for (int i = 0; i < n; ++i) v[(size_t) i] = (float) std::round (0.3 * std::sin (6.283185307 * hz * i / 48000) * 32767) / 32768.0f; return v; }
struct Hooked : scan::Identifier
{
    scan::Identifier& inner; std::function<void (const scan::IdentifyRequest&)> before;
    explicit Hooked (scan::Identifier& i) : inner (i) {}
    scan::IdentifyResult identify (const scan::IdentifyRequest& q) override { if (before) before (q); return inner.identify (q); }
};
struct World
{
    fsys::path base, src; fs::RootRegistry reg; store::Index idx; std::unique_ptr<fs::SafeWriter> w; std::unique_ptr<worker::WorkerPool> pool;
    std::unique_ptr<scan::WorkerIdentifier> real; std::unique_ptr<Hooked> hooked;
    explicit World (const char* tag) : base (sldt::tempDir (tag)), src (base / "Src")
    {
        fsys::create_directories (base / "Data"); fsys::create_directories (src);
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (idx.open (reg, "data").ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        pool = std::make_unique<worker::WorkerPool> (SLD_PRODUCT_EXE, w.get(), "data");
        real = std::make_unique<scan::WorkerIdentifier> (*pool); hooked = std::make_unique<Hooked> (*real);
    }
    scan::ScanReport scan (bool verify = false) { scan::Scanner sc (idx, reg, *hooked); scan::ScanOptions o; o.verify = verify; return sc.scanRoot ("src", o); }
    std::string state (const std::string& rel) { std::vector<store::Row> r; idx.db().query ("SELECT state FROM files WHERE rel_path = ?", { rel }, r); return r.empty() ? "none" : std::get<std::string> (r[0][0]); }
    std::int64_t count (const std::string& sql) { return idx.db().scalarInt (sql).value_or (-1); }
};
} // namespace

TEST (TMUT, M1_WritesDuringTheReadNeverYieldMismatchedVerifiedContent)
{
    World W ("tmut1");
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (W.src / ("long" + std::to_string (i) + ".wav")), { tone (48000 * 60, 110 + i), tone (48000 * 60, 220 + i) }, 48000, 24);   // ~17 MB each
    std::atomic<bool> stop { false }; std::atomic<int> landed { 0 }, refused { 0 };
    std::thread writer ([&]
    {
        int k = 0;
        while (! stop)
        {
            const auto p = W.src / ("long" + std::to_string (k++ % 3) + ".wav");   // only files 0..2 are written; 3..5 must verify
#ifdef _WIN32
            HANDLE h = CreateFileW (p.wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) ++refused; else { DWORD n = 0; WriteFile (h, "XXXX", 4, &n, nullptr); CloseHandle (h); ++landed; }
#else
            { std::ofstream (p, std::ios::binary | std::ios::app) << "XXXX"; ++landed; }
#endif
            std::this_thread::sleep_for (std::chrono::milliseconds (3));
        }
    });
    const auto r = W.scan();
    stop = true; writer.join();
    sldt::note ("scan", "identified=" + std::to_string (r.identified) + " unstable=" + std::to_string (r.unstable) + " busy=" + std::to_string (r.busy) + " unsupported=" + std::to_string (r.unsupported));
    sldt::note ("writer", "landed=" + std::to_string (landed) + " refused_by_deny_write=" + std::to_string (refused));
    CHECK (r.completed);
    // invariant: a verified row's content belongs to the metadata recorded with it
    int mismatched = 0, verified = 0;
    for (int i = 0; i < 6; ++i)
    {
        const auto rel = "long" + std::to_string (i) + ".wav"; const auto p = W.src / rel;
        std::vector<store::Row> row; W.idx.db().query ("SELECT state, content_hash, size FROM files WHERE rel_path = ?", { rel }, row);
        if (row.empty() || std::get<std::string> (row[0][0]) != "present") continue;
        ++verified;
        if ((std::int64_t) fsys::file_size (p) == std::get<std::int64_t> (row[0][2]) && std::get<std::string> (row[0][1]) != sha (p)) ++mismatched;
    }
    sldt::note ("verified_rows", std::to_string (verified));
    CHECK (landed + refused > 0);                                                       // the writer really ran (N20 R1-11)
    CHECK (verified >= 3);                                                              // the invariant is checked over real rows
    CHECK_EQ (mismatched, 0);
    CHECK_EQ (W.count ("SELECT count(*) FROM files WHERE state IN ('unstable','busy') AND (content_hash IS NOT NULL OR pcm_id IS NOT NULL)"), (std::int64_t) 0);
    // quiet again: the next scan verifies everything
    const auto r2 = W.scan();
    CHECK_EQ (W.count ("SELECT count(*) FROM files WHERE state = 'present'"), (std::int64_t) 6);
    (void) r2;
}

TEST (TMUT, M2_ReplacementBetweenListingAndReadIsUnstableThenVerified)
{
    World W ("tmut2");
    sldj::writeAudio (jf (W.src / "a.wav"), { tone (48000, 220) }, 48000, 16);
    sldj::writeAudio (jf (W.base / "other.wav"), { tone (48000, 330) }, 48000, 16);
    bool done = false;
    W.hooked->before = [&] (const scan::IdentifyRequest& q)
    {
        if (q.rel == "a.wav" && ! done) { done = true; fsys::rename (W.base / "other.wav", W.src / "a.wav"); }   // a new file under the listed name
    };
    const auto r = W.scan();
    sldt::note ("first", W.state ("a.wav"));
    CHECK_EQ (W.state ("a.wav"), std::string ("unstable"));
    CHECK_EQ (W.count ("SELECT count(*) FROM files WHERE rel_path = 'a.wav' AND (content_hash IS NOT NULL OR pcm_id IS NOT NULL)"), (std::int64_t) 0);
    W.hooked->before = nullptr;
    W.scan();
    CHECK_EQ (W.state ("a.wav"), std::string ("present"));
    std::vector<store::Row> row; W.idx.db().query ("SELECT content_hash FROM files WHERE rel_path = 'a.wav'", {}, row);
    CHECK (! row.empty() && std::get<std::string> (row[0][0]) == sha (W.src / "a.wav"));
    (void) r;
}

TEST (TMUT, M3_SameSizeEditWithTimesPutBackIsCaughtByAVerifyScan)
{
    World W ("tmut3");
    sldj::writeAudio (jf (W.src / "pad.wav"), { tone (48000, 440) }, 48000, 16);
    W.scan();
    const auto p = W.src / "pad.wav";
    const auto oldHash = sha (p);
#ifdef _WIN32
    FILE_BASIC_INFO keep {};
    { HANDLE h = CreateFileW (p.wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); GetFileInformationByHandleEx (h, FileBasicInfo, &keep, sizeof keep); CloseHandle (h); }
#endif
    const auto mt = fsys::last_write_time (p);
    { std::fstream f (p, std::ios::binary | std::ios::in | std::ios::out); f.seekp (2000); f.write ("\x11\x22\x33\x44", 4); }   // same size
    fsys::last_write_time (p, mt);
#ifdef _WIN32
    { HANDLE h = CreateFileW (p.wstring().c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); SetFileInformationByHandle (h, FileBasicInfo, &keep, sizeof keep); CloseHandle (h); }
#endif
    CHECK (sha (p) != oldHash);
    const auto normal = W.scan();
    // Windows: every timestamp (ChangeTime included) was put back - metadata cannot see it (N01 §5.3 limitation).
    // POSIX: ctime cannot be put back, so the normal scan already sees the change.
    sldt::note ("normal_scan", "identified=" + std::to_string (normal.identified) + " unchanged=" + std::to_string (normal.unchanged));
    const auto verify = W.scan (true);
    sldt::note ("verify_scan", "identified=" + std::to_string (verify.identified));
    std::vector<store::Row> row; W.idx.db().query ("SELECT content_hash FROM files WHERE rel_path = 'pad.wav'", {}, row);
    CHECK (! row.empty() && std::get<std::string> (row[0][0]) == sha (p));
    CHECK_EQ (W.count ("SELECT count(*) FROM index_events WHERE kind = 'replaced' AND rel_path = 'pad.wav'"), (std::int64_t) 1);   // user data offered, never moved silently
}

TEST (TMUT, M4_HardLinksAreSeparateLocationsAndRemovingANameLosesNothing)
{
    World W ("tmut4");
    fsys::create_directories (W.src / "A"); fsys::create_directories (W.src / "B");
    sldj::writeAudio (jf (W.src / "A" / "kick.wav"), { tone (24000, 60) }, 48000, 16);
    std::error_code ec; fsys::create_hard_link (W.src / "A" / "kick.wav", W.src / "B" / "kick-link.wav", ec);
    if (ec) { sldt::skip ("hard links unavailable here: " + ec.message()); return; }
    W.scan();
    CHECK_EQ (W.state ("A/kick.wav"), std::string ("present")); CHECK_EQ (W.state ("B/kick-link.wav"), std::string ("present"));
    CHECK_EQ (W.count ("SELECT count(DISTINCT fs_volume || ':' || fs_id_hi || ':' || fs_id_lo) FROM files WHERE state = 'present'"), (std::int64_t) 1);
    fsys::remove (W.src / "A" / "kick.wav");                                         // one name goes
    W.scan();
    CHECK_EQ (W.state ("A/kick.wav"), std::string ("missing"));
    CHECK_EQ (W.state ("B/kick-link.wav"), std::string ("present"));
    CHECK_EQ (W.count ("SELECT count(*) FROM index_events WHERE kind = 'replaced'"), (std::int64_t) 0);
    sldt::note ("moved_events", std::to_string (W.count ("SELECT count(*) FROM index_events WHERE kind = 'moved'")));
    CHECK_EQ (W.count ("SELECT count(*) FROM index_events WHERE kind = 'moved' AND rel_path = 'B/kick-link.wav'"), (std::int64_t) 0);   // the surviving name was not "a move": it existed before
}

TEST (TMUT, M4b_ALongStandingNameNeverBecomesAMoveTarget)
{
    World W ("tmut4b");
    fsys::create_directories (W.src / "A"); fsys::create_directories (W.src / "B");
    sldj::writeAudio (jf (W.src / "B" / "snare.wav"), { tone (24000, 180) }, 48000, 16);
    W.scan(); W.scan();                                                                // the name is established
    std::error_code ec; fsys::create_hard_link (W.src / "B" / "snare.wav", W.src / "A" / "snare-link.wav", ec);
    if (ec) { sldt::skip ("hard links unavailable here: " + ec.message()); return; }
    W.scan();
    fsys::remove (W.src / "A" / "snare-link.wav");
    W.scan();
    CHECK_EQ (W.state ("A/snare-link.wav"), std::string ("missing"));
    CHECK_EQ (W.state ("B/snare.wav"), std::string ("present"));
    CHECK_EQ (W.count ("SELECT count(*) FROM index_events WHERE kind = 'moved'"), (std::int64_t) 0);
    // a real move is still a move
    fsys::rename (W.src / "B" / "snare.wav", W.src / "A" / "snare-moved.wav");
    W.scan();
    CHECK_EQ (W.count ("SELECT count(*) FROM index_events WHERE kind = 'moved' AND rel_path = 'A/snare-moved.wav'"), (std::int64_t) 1);
}

// N19 F: backup, read-only diagnosis and user-data writes while a scan runs (real workers); afterwards both stores are
// consistent, every backup taken during the scan verifies, and index events are applied exactly once.
#include "AppModel.h"
#include "Diagnose.h"
#include "Corpus.h"
TEST (TMUT, F_BackupDiagnoseAndUserDataWritesDuringAScan)
{
    const auto base = fsys::path (sldt::tempDir ("f-concurrent"));
    sldc::Spec sp; sp.files = 3000; sp.seed = 12; sldc::Manifest man; std::string e;
    fsys::create_directories (base / "Src");
    CHECK (sldc::synthetic (s8 (base / "Src"), sp, man, e));
    auto session = std::make_unique<app::AppModel>(); auto& m = *session; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    std::string src; for (auto& r : m.roots()) if (r.kind == "source") src = r.id;
    std::atomic<bool> done { false }; scan::ScanReport rep;
    std::thread t ([&] { rep = m.scanSource (src); done = true; });
    int backups = 0, diagnoses = 0, writes = 0;
    while (! done)
    {
        std::string be; if (! m.backup (be).empty()) ++backups;
        CHECK (m.userData().db().run ("INSERT INTO tags (name) VALUES (?)", { "t" + std::to_string (writes) }).ok); ++writes;
        if (diagnoses < 3) { const auto d = app::diagnose (s8 (base / "Data"), 1); diagnoses += d.healthy || d.inUse; }   // never "damaged" while open
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }
    t.join();
    sldt::note ("during_scan", "backups=" + std::to_string (backups) + " diagnoses_with_verified_backup=" + std::to_string (diagnoses) + " tag_writes=" + std::to_string (writes));
    CHECK (rep.completed); CHECK_EQ (rep.identified, 3000);
    CHECK (backups > 0); CHECK (diagnoses > 0);
    const auto f = m.applyIndexEvents(); (void) f;
    {   // while the session is open: healthy (Linux) or reported in use (Windows sharing) - never "damaged"
        const auto d = app::diagnose (s8 (base / "Data"), 3);
        if (! d.healthy && ! d.inUse)
        {   // N20: show WHY (store states and backup verdicts), not just the file list
            std::string why; size_t at = 0;
            for (const char* k : { "\"state\"", "\"restore_check\"", "\"advice\"" })
                for (at = d.json.find (k); at != std::string::npos; at = d.json.find (k, at + 1)) why += d.json.substr (at, 160) + " | ";
            sldt::note ("open_session_diagnosis", why.empty() ? d.json.substr (0, 400) : why.substr (0, 1500));
        }
        CHECK (d.healthy || d.inUse);
    }
    CHECK_EQ (m.userData().db().scalarInt ("SELECT count(*) FROM tags").value_or (-1), (std::int64_t) writes);
    // a move after all this is still followed exactly once
    fsys::create_directories (base / "Src" / "moved");
    const auto first = man.entries.front().rel;
    fsys::rename (base / "Src" / fsys::path (std::u8string (first.begin(), first.end())), base / "Src" / "moved" / "x.wav");
    m.scanSource (src);
    const auto f1 = m.applyIndexEvents(); const auto f2 = m.applyIndexEvents();
    CHECK_EQ (f1.moved, 1); CHECK_EQ (f2.moved, 0);
    session.reset();                                                                    // closed: the folder is healthy
    const auto d = app::diagnose (s8 (base / "Data"), 3);
    if (! d.healthy) sldt::note ("closed_diagnosis", d.json.substr (0, 400));
    CHECK (d.healthy);
    CHECK (d.json.find ("\"verified\"") != std::string::npos);                       // backups taken during the scan verify
}
