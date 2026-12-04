// L0c C4 (design D2 4.4): the Kit Builder model - drafts in user data, per-pad rows, debounced persistence, inverse-patch
// undo with caps, the location as the authoritative reference, self-validating Kit.library entries, v1 limits by
// default, round trip idempotent after one normalisation, owner paths stripped from self-contained exports.
// Synthetic sources only.
#include "T.h"
#include "JuceUtil.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "AppModel.h"
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <filesystem>
#include <fstream>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }

struct World
{
    fsys::path base, app, src, data, exp1;
    fs::RootRegistry reg;
    std::unique_ptr<fs::SafeWriter> w;
    std::unique_ptr<worker::WorkerPool> pool;
    store::UserData ud;
    explicit World (const std::string& tag)
    {
        base = sldt::tempDir (tag);
        app = base / "App"; src = base / "Samples"; data = base / "AppData"; exp1 = base / "Exports";
        for (auto& d : { app, src, data, exp1 }) fsys::create_directories (d);
        const fsys::path exe (SLD_PRODUCT_EXE);
        fsys::copy_file (exe, app / exe.filename());
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        CHECK (reg.add ("exp1", s8 (exp1), fs::RootKind::Export).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        pool = std::make_unique<worker::WorkerPool> (s8 (app / exe.filename()), w.get(), "data");
        CHECK (ud.open (reg, "data").ok);
        const double r = 48000;
        for (int i = 0; i < 4; ++i)
            sldj::writeAudio (jf (src / "Drums" / ("hit" + std::to_string (i) + ".wav")), { sldj::noise (3000 + 500 * i, 10 + (unsigned) i, 0.6f, 0.05, r) }, r, 24);
    }
    // the C2 pad-assignment rule: the worker re-identifies the file (ContentHash + PcmId) at assignment
    kit::SampleChoice choose (const std::string& rel, const std::string& role = "Kick")
    {
        kit::SampleChoice c; c.rootId = "src"; c.rel = rel; c.absPath = kit::absPathIn (reg, "src", rel); c.role = role;
        const auto id = kit::identify (*pool, reg, c.absPath, true);
        CHECK (id.ok);
        c.contentHash = id.contentHash; c.pcmId = id.pcmId; c.rate = 48000; c.channels = 1; c.frames = 3000;
        return c;
    }
};
std::string kitText (const sd::Kit& k) { return sd::kitToJson (k, juce::File()).toStdString(); }
} // namespace

TEST (L0cKit, ADraftPersistsPerPadReloadsEquallyAndRoundTripsAfterOneNormalisation)
{
    World W ("l0c-kit1");
    std::int64_t id = 0; std::string err;
    CHECK (kit::Draft::create (W.ud, "My kit", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss;
    CHECK (d.load (W.ud, id, iss, err)); CHECK (iss.empty());
    CHECK (d.assign (0, -1, W.choose ("Drums/hit0.wav")).empty());
    CHECK (d.assign (0, -1, W.choose ("Drums/hit1.wav")).empty());
    CHECK (d.assign (5, -1, W.choose ("Drums/hit2.wav", "Snare")).empty());
    CHECK (d.setPadNumber (5, "levelDb", -6).empty());
    CHECK (d.setPadName (0, "Kick stack").empty());
    CHECK (d.setName ("Renamed kit").empty());
    CHECK (d.flush (W.ud, 1000, true, err));
    CHECK (W.ud.db().scalarInt ("SELECT count(*) FROM kit_draft_pads WHERE draft_id = ?", { id }).value_or (0) == 2);   // one row per pad
    sldt::note ("commit_us", std::to_string (d.lastCommitMicros()));

    kit::Draft e; iss.clear();
    CHECK (e.load (W.ud, id, iss, err)); CHECK (iss.empty());
    CHECK (e.kitJson() == d.kitJson());
    for (int p : { 0, 5 }) CHECK (kit::Draft::padJson (e.kit().pads[(size_t) p], p) == kit::Draft::padJson (d.kit().pads[(size_t) p], p));
    CHECK (e.library().size() == 3);
    CHECK (e.library().at ("0.1").location == "src:Drums/hit1.wav");

    // draft -> Kit -> JSON -> Kit -> JSON: idempotent after one normalisation, and no load errors
    std::vector<kit::DraftIssue> bi;
    const auto k1 = e.build (W.reg, bi); CHECK (bi.empty());
    const auto j1 = kitText (k1);
    sd::LoadReport lr; const auto k2 = sd::kitFromJson (juce::String (j1), lr);
    CHECK (lr.ok && lr.padErrors.isEmpty());
    const auto j2 = kitText (k2);
    sd::LoadReport lr2; const auto k3 = sd::kitFromJson (juce::String (j2), lr2);
    CHECK (j2 == kitText (k3));
    CHECK (j1 == j2);
    sldt::note ("kit_bytes", std::to_string (j1.size()));
}

TEST (L0cKit, V1LimitsApplyUntilTheOwnerChoosesBeyondV1)
{
    World W ("l0c-kit2");
    std::int64_t id = 0; std::string err;
    CHECK (kit::Draft::create (W.ud, "Big", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss; CHECK (d.load (W.ud, id, iss, err));
    const auto c = W.choose ("Drums/hit0.wav");
    const auto w64 = d.assign (64, -1, c);
    sldt::note ("pad65", w64);
    CHECK (w64.rfind ("beyond_v1", 0) == 0);
    for (int l = 0; l < 16; ++l) CHECK (d.assign (1, -1, c).empty());
    CHECK (d.assign (1, -1, c).rfind ("beyond_v1", 0) == 0);                 // the 17th layer
    CHECK (d.setBeyondV1 (true).empty());
    CHECK (d.assign (1, -1, c).empty());
    CHECK (d.assign (64, -1, c).empty());
    for (int l = 17; l < 32; ++l) CHECK (d.assign (1, -1, c).empty());
    CHECK (! d.assign (1, -1, c).empty());                                     // 33: the architectural limit stays
    const auto fid = d.fidelity (W.reg);
    int beyond = 0; for (auto& f : fid) if (f.code == "beyond_v1") ++beyond;
    CHECK (beyond == 2);
    CHECK (! d.setBeyondV1 (false).empty());                                   // refused while beyond-v1 content exists
    CHECK (d.flush (W.ud, 1, true, err));
    kit::Draft e; CHECK (e.load (W.ud, id, iss, err)); CHECK (e.beyondV1());
}

TEST (L0cKit, UndoRestoresThePadExactlyPersistsAndIsBounded)
{
    World W ("l0c-kit3");
    std::int64_t id = 0; std::string err;
    CHECK (kit::Draft::create (W.ud, "Undo", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss; CHECK (d.load (W.ud, id, iss, err));
    const auto a = W.choose ("Drums/hit0.wav"), b = W.choose ("Drums/hit3.wav");
    CHECK (d.assign (2, -1, a).empty());
    const auto before = kit::Draft::padJson (d.kit().pads[2], 2);
    const auto libBefore = d.library().size();
    CHECK (d.assign (2, -1, b).empty());
    CHECK (d.removeLayer (2, 0).empty());                                      // library keys follow the layers
    CHECK (d.library().count ("2.0") == 1 && d.library().at ("2.0").location == "src:Drums/hit3.wav");
    CHECK (d.undo()); CHECK (d.undo());
    CHECK (kit::Draft::padJson (d.kit().pads[2], 2) == before);
    CHECK (d.library().size() == libBefore);
    // undo survives a restart (kit_ops: not owner authority, not in the backup)
    CHECK (d.setPadNumber (2, "pan", 0.5).empty());
    CHECK (d.flush (W.ud, 1, true, err));
    kit::Draft e; CHECK (e.load (W.ud, id, iss, err));
    CHECK (e.undoDepth() == d.undoDepth());
    CHECK (e.undo()); CHECK (e.kit().pads[2].pan == 0.0);
    CHECK (e.undo()); CHECK (! e.kit().pads[2].used);                        // back to the empty pad
    std::string why; CHECK (! e.undo (&why)); sldt::note ("empty", why);
    // bounded: <= 4 MiB of inverse patches per draft, pruned oldest first
    for (int l = 0; l < 16; ++l) CHECK (e.assign (3, -1, a).empty());
    for (int i = 0; i < 700; ++i) CHECK (e.setPadNumber (3, "levelDb", -(i % 40)).empty());
    CHECK (e.flush (W.ud, 2, true, err));
    const auto opBytes = W.ud.db().scalarInt ("SELECT sum(length(op_json)) FROM kit_ops WHERE draft_id = ?", { id }).value_or (-1);
    sldt::note ("undo_depth", std::to_string (e.undoDepth()) + " ops, " + std::to_string (opBytes) + " bytes");
    CHECK (opBytes > 0 && opBytes <= (std::int64_t) kit::kMaxOpsPerDraft);
    CHECK (e.undoDepth() < 716);
    CHECK (W.ud.db().scalarInt ("SELECT max(length(op_json)) FROM kit_ops WHERE draft_id = ?", { id }).value_or (0) <= (std::int64_t) kit::kMaxOpBytes);
}

TEST (L0cKit, PersistenceIsDebouncedToOneCommitPer500ms)
{
    World W ("l0c-kit4");
    std::int64_t id = 0; std::string err;
    CHECK (kit::Draft::create (W.ud, "Debounce", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss; CHECK (d.load (W.ud, id, iss, err));
    const auto c = W.choose ("Drums/hit0.wav");
    CHECK (d.assign (0, -1, c).empty());
    CHECK (d.flush (W.ud, 10000, false, err)); CHECK (d.commits() == 0);      // no gesture end yet: nothing persisted
    d.gestureEnd();
    CHECK (d.flush (W.ud, 10000, false, err)); CHECK (d.commits() == 1);
    for (int i = 0; i < 20; ++i) { CHECK (d.setPadNumber (0, "levelDb", -i).empty()); d.gestureEnd(); CHECK (d.flush (W.ud, 10000 + 20 * i, false, err)); }
    CHECK (d.commits() == 1);                                                  // within 500 ms of the last commit
    CHECK (d.flush (W.ud, 10500, false, err)); CHECK (d.commits() == 2);
    CHECK (! d.dirty());
    CHECK (d.setPadNumber (0, "levelDb", -3).empty());
    CHECK (d.flush (W.ud, 10501, true, err)); CHECK (d.commits() == 3);       // save / close: forced
    sldt::note ("max_commit_us", std::to_string (d.maxCommitMicros()));
}

TEST (L0cKit, TheLocationIsAuthoritativeAndStaleLibraryEntriesAreIgnored)
{
    World W ("l0c-kit5");
    std::int64_t id = 0; std::string err;
    CHECK (kit::Draft::create (W.ud, "Moves", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss; CHECK (d.load (W.ud, id, iss, err));
    CHECK (d.assign (0, -1, W.choose ("Drums/hit0.wav")).empty());
    CHECK (d.assign (1, -1, W.choose ("Drums/hit1.wav")).empty());
    CHECK (d.flush (W.ud, 1, true, err));
    // the source folder is now reached at another path (relabelled drive): same root id, new path
    const auto moved = W.base / "Relabelled";
    fsys::rename (W.src, moved);
    fs::RootRegistry reg2;
    CHECK (reg2.add ("src", s8 (moved), fs::RootKind::Source).ok);
    std::vector<kit::DraftIssue> bi;
    const auto k = d.build (reg2, bi);
    CHECK (bi.empty());
    CHECK (k.pads[0].layers[0].sample.absPath.toStdString() == kit::absPathIn (reg2, "src", "Drums/hit0.wav"));
    // an unknown root is reported offline (the stored path is kept, nothing is guessed)
    fs::RootRegistry reg3; std::vector<kit::DraftIssue> oi;
    (void) d.build (reg3, oi);
    CHECK (oi.size() == 2 && oi[0].code == "offline");
    // a library entry whose layer digests no longer match is stale: reported and ignored
    std::vector<store::Row> rr;
    CHECK (W.ud.db().query ("SELECT json FROM kit_draft_pads WHERE draft_id = ? AND pad = 1", { id }, rr).ok && rr.size() == 1);
    auto js = std::get<std::string> (rr[0][0]);
    const auto k0 = js.find ("\"fileHash\""); CHECK (k0 != std::string::npos);
    const auto at = js.find ('"', js.find (':', k0) + 1) + 1;                  // first hex digit of the value
    js[at] = js[at] == 'a' ? 'b' : 'a';
    CHECK (W.ud.db().run ("UPDATE kit_draft_pads SET json = ? WHERE draft_id = ? AND pad = 1", { js, id }).ok);
    kit::Draft e; iss.clear(); CHECK (e.load (W.ud, id, iss, err));
    CHECK (iss.size() == 1 && iss[0].code == "library_stale");
    CHECK (e.library().size() == 1 && e.library().count ("0.0") == 1);
}

TEST (L0cKit, SelfContainedExportsCarryNoOwnerLocations)
{
    World W ("l0c-kit6");
    std::int64_t id = 0; std::string err;
    CHECK (kit::Draft::create (W.ud, "Export", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss; CHECK (d.load (W.ud, id, iss, err));
    CHECK (d.assign (0, -1, W.choose ("Drums/hit0.wav")).empty());
    CHECK (d.assign (1, -1, W.choose ("Drums/hit2.wav", "Snare")).empty());
    std::vector<kit::DraftIssue> bi; const auto k = d.build (W.reg, bi);
    CHECK (kitText (k).find ("src:Drums/hit0.wav") != std::string::npos);     // the draft's own build keeps them
    kit::Exporter ex (W.reg, *W.w, *W.pool, "data");
    const auto r = ex.collected (k, "exp1", "Collected");
    CHECK (r.ok);
    std::ifstream in (r.mainAbs); std::string text ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char>());
    CHECK (! text.empty());
    CHECK (text.find ("\"location\"") == std::string::npos);
    CHECK (text.find ("\"pcm\"") != std::string::npos);                       // the identity entries stay
    const auto ref = ex.referencedKit (k, "exp1", "ref.dudukit");
    CHECK (ref.ok);
    std::ifstream in2 (ref.mainAbs); std::string t2 ((std::istreambuf_iterator<char> (in2)), std::istreambuf_iterator<char>());
    CHECK (t2.find ("\"location\"") == std::string::npos);                    // kept only by the owner's choice
    const auto ref2 = ex.referencedKit (k, "exp1", "ref-keep.dudukit", true);
    std::ifstream in3 (ref2.mainAbs); std::string t3 ((std::istreambuf_iterator<char> (in3)), std::istreambuf_iterator<char>());
    CHECK (t3.find ("\"location\"") != std::string::npos);
}

// Diagnostic (B5_04 on Windows CI): where a large source removal spends its time before close() can stop it
TEST (L0cRemovalTiming, PhasesOfALargeRemovalAndAClose)
{
    const auto base = std::filesystem::path (sldt::tempDir ("rm-phases"));
    sldj::writeAudio (juce::File (juce::String ((base / "Src" / "a.wav").u8string().c_str())), { sldj::noise (2000, 3) }, 48000, 16);
    app::AppModel m; std::string err;
    CHECK (m.open ((base / "Data").string(), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource ((base / "Src").string()).ok);
    std::string root; for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
    CHECK (m.scanSource (root).completed);
    auto t0 = std::chrono::steady_clock::now();
    auto ms = [&] { return std::to_string ((long long) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count()); };
    CHECK (m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 600000)"
                               " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c", { root }).ok);
    sldt::note ("insert_ms", ms());
    std::mutex mu; std::string log;
    app::AppModel::testRemovalPhase = [&] (const char* p) { std::lock_guard<std::mutex> g (mu); log += std::string (p) + "@" + ms() + " "; };
    t0 = std::chrono::steady_clock::now();
    std::atomic<bool> done { false };
    CHECK (m.startRemoveSource (root, [&] (const fs::Status&) { done.store (true); }));
    std::this_thread::sleep_for (std::chrono::milliseconds (300));
    const auto tc = ms();
    const bool closed = m.close (5000);
    { std::lock_guard<std::mutex> g (mu); log += "close_called@" + tc + " close_returned@" + ms() + (closed ? " (true)" : " (false)"); }
    app::AppModel::testRemovalPhase = nullptr;
    sldt::note ("phases", log);
    CHECK (closed);
}
