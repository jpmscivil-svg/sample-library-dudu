// Review B2 (fresh-context adversarial review of L0c, on fa5059a): counterexamples that FAIL on the reviewed code.
// Each test names the finding (B2-NN) and the guarantee it attacks. Synthetic files only.
#include "T.h"
#include "JuceUtil.h"
#include "AppModel.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "kit/Plan.h"
#include "kit/Preview.h"
#include "worker/Dispatcher.h"
#include "util/MiniJson.h"
#include "util/Base64.h"
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string readAll (const fsys::path& p) { std::ifstream i (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (i)), std::istreambuf_iterator<char>()); }
void le (std::string& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }

struct World
{
    fsys::path base, app, src, data;
    fs::RootRegistry reg;
    std::unique_ptr<fs::SafeWriter> w;
    std::unique_ptr<worker::WorkerPool> pool;
    explicit World (const std::string& tag, bool withWorker = true)
    {
        base = sldt::tempDir (tag); app = base / "App"; src = base / "Samples"; data = base / "AppData";
        for (auto& d : { app, src, data }) fsys::create_directories (d);
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        if (withWorker)
        {
            const fsys::path exe (SLD_PRODUCT_EXE);
            fsys::copy_file (exe, app / exe.filename());
            pool = std::make_unique<worker::WorkerPool> (s8 (app / exe.filename()), w.get(), "data");
        }
    }
    std::string abs (const std::string& rel) { return kit::absPathIn (reg, "src", rel); }
};

#ifndef _WIN32
// in-place rewrite (same inode, same size) and the LastWrite time restored exactly - only ChangeTime moves
// (what `rsync --inplace -t` or any mtime-preserving editor does)
bool rewriteInPlaceKeepingMtime (const fsys::path& target, const std::string& bytes)
{
    struct stat st {};
    if (::stat (target.c_str(), &st) != 0) return false;
    const int fd = ::open (target.c_str(), O_WRONLY);
    if (fd < 0) return false;
    bool ok = ::pwrite (fd, bytes.data(), bytes.size(), 0) == (ssize_t) bytes.size();
    ::close (fd);
    struct timespec ts[2] = { st.st_atim, st.st_mtim };
    ok = ok && ::utimensat (AT_FDCWD, target.c_str(), ts, 0) == 0;
    struct stat after {};
    return ok && ::stat (target.c_str(), &after) == 0 && after.st_ino == st.st_ino && after.st_size == st.st_size
           && after.st_mtim.tv_sec == st.st_mtim.tv_sec && after.st_mtim.tv_nsec == st.st_mtim.tv_nsec;
}
#endif

kit::SampleChoice fakeChoice (int i, const std::string& rel)
{
    kit::SampleChoice c; c.rootId = "src"; c.rel = rel; c.absPath = "/x/" + rel;
    char h[65]; std::snprintf (h, sizeof h, "%064x", i); c.contentHash = h;
    std::snprintf (h, sizeof h, "%064x", i + 1000000); c.pcmId = h;
    c.rate = 48000; c.channels = 1; c.frames = 1000;
    return c;
}
} // namespace

// ------------------------------------------------------------------------------------------------ B2-01 (G4)
// The preview is loaded while the audition cache keeps its full share (256 MB - pinned): loadPreview's budget is the
// preview's share only, and the cache is shrunk only at publish(). During the load the two together exceed 256 MB by
// every newly decoded byte (the shell does exactly this: loader thread, then publish on the message thread).
TEST (ReviewB2, B2_01_PreviewLoadPlusAuditionCacheExceeds256MB)
{
    World W ("b2-01");
    audition::Cache cache;                                                   // 256 MB budget, as the owner's model
    for (int i = 0; cache.bytes() + (2u << 20) < cache.budget(); ++i)
    {
        auto c = std::make_shared<audition::Chunk>(); c->pcm.assign ((size_t) 262144, 0.0f);   // 1 MiB
        cache.put ("h" + std::to_string (i), 0, c);
    }
    sldt::note ("cache_bytes", std::to_string (cache.bytes()));
    kit::KitPreview kp (cache);
    sldj::writeAudio (jf (W.src / "big.wav"), { sldj::noise (4000000, 3, 0.5f, 5.0) }, 48000, 16);   // 16 MB decoded
    const auto id = kit::identify (*W.pool, W.reg, W.abs ("big.wav"), true);
    CHECK (id.ok);
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    k.pads[0].used = true; k.pads[0].layers.resize (1);
    auto& s = k.pads[0].layers[0].sample;
    s.absPath = juce::String (W.abs ("big.wav")); s.fileHash = juce::String (id.contentHash); s.pcmDigest = juce::String (id.pcmId);
    // [integration note] the shell's path is KitPreview::load (beginLoad shrinks the cache, then loadPreview) - the
    // reviewer's call of the free function alone is replaced by it; the assertion is unchanged
    const auto L = kp.load (*W.pool, W.reg, k);
    CHECK (L.loaded == 1);
    const auto total = cache.bytes() + L.bytes;
    sldt::note ("cache_plus_preview_during_load", std::to_string (total));
    CHECK (total <= kit::kAuditionTotalBytes);                               // FAILS: ~272 MB held at once
}

// ------------------------------------------------------------------------------------------------ B2-02 (G5)
// Chunks are bound to the file by {volume, id, size, mtime} only (metaJson carries no ChangeTime). An in-place rewrite
// that keeps size and LastWrite between the fingerprint call and a kit_decode call passes every host check (sameFile,
// stable, channels, total_frames) and delivers audio that is NOT the fingerprinted audio.
TEST (ReviewB2, B2_02_KitDecodeChunkBindingMissesAnInPlaceRewriteWithRestoredMtime)
{
#ifdef _WIN32
    sldt::note ("skipped", "POSIX timestamps");
#else
    World W ("b2-02");
    sldj::writeAudio (jf (W.src / "a.wav"), { sldj::noise (50000, 1) }, 48000, 16);
    sldj::writeAudio (jf (W.base / "b.wav"), { sldj::noise (50000, 2) }, 48000, 16);
    const auto original = sd::decodeSample (jf (W.src / "a.wav"));            // the fingerprinted audio (test only)
    CHECK (original.data != nullptr);
    mj::Value src = mj::Value::object(); std::string err;
    CHECK (worker::sourceRef (W.reg, W.abs ("a.wav"), src, err));
    auto lease = W.pool->lease ("scan", err, 30000);
    CHECK ((bool) lease);
    auto call = [&] (mj::Value req) { for (auto& kv : src.o) req.set (kv.first, kv.second); return lease.get()->call (req, 60000); };
    mj::Value fq = mj::Value::object(); fq.set ("op", mj::Value::string ("fingerprint"));
    const auto fp = call (fq);
    CHECK (fp.kind == worker::CallResult::Ok && fp.result.get ("status").s == "ok" && fp.result.get ("stable").b);
    CHECK (rewriteInPlaceKeepingMtime (W.src / "a.wav", readAll (W.base / "b.wav")));
    mj::Value kq = mj::Value::object(); kq.set ("op", mj::Value::string ("kit_decode"));
    kq.set ("start", mj::Value::integer (0)); kq.set ("frames", mj::Value::integer (50000));
    const auto kd = call (kq);
    CHECK (kd.kind == worker::CallResult::Ok);
    // exactly the host's checks in decodeInWorker
    // [integration note] the host's file binding is now the exported kit::sameChunkFile (it adds ChangeTime); the
    // reviewer's inline copy of the old field list is replaced by a call to it; the assertion is unchanged
    bool hostAccepts = kd.result.get ("stable").b && kd.result.get ("channels").i == 1 && kd.result.get ("total_frames").i == 50000
                       && kit::sameChunkFile (kd.result.get ("fs"), fp.result.get ("fs"));
    std::string pcm; CHECK (b64::decode (kd.result.get ("pcm").s, pcm));
    bool sameAudio = pcm.size() == 50000u * 4;
    for (int i = 0; sameAudio && i < 50000; ++i)
    {
        float v; std::memcpy (&v, pcm.data() + (size_t) i * 4, 4);
        sameAudio = v == original.data->chan[0][(size_t) i + sd::SampleData::kPad];
    }
    sldt::note ("host_accepts", hostAccepts ? "yes" : "no"); sldt::note ("same_audio", sameAudio ? "yes" : "no");
    CHECK (! hostAccepts || sameAudio);                                      // FAILS: accepted, different audio
#endif
}

// ------------------------------------------------------------------------------------------------ B2-03 (G10)
// upgradeFactsImpl binds the worker's facts to the index row by {volume, id, size, mtime}: ChangeTime is returned by the
// worker (ctime_ns) but not compared. An in-place rewrite keeping size + LastWrite gets NEW content's facts stored under
// the OLD content hash (shared by every file with that content).
namespace
{
std::string smplChunk (int root)
{
    std::string c; le (c, 0, 4); le (c, 0, 4); le (c, 20833, 4); le (c, (std::uint64_t) root, 4); le (c, 0, 4); le (c, 0, 4); le (c, 0, 4); le (c, 0, 4); le (c, 0, 4);
    return c;
}
std::string withSmpl (const fsys::path& wav, int root)
{
    auto s = readAll (wav); const auto body = smplChunk (root);
    s += "smpl"; le (s, body.size(), 4); s += body;
    std::string sz; le (sz, s.size() - 8, 4); s.replace (4, 4, sz);
    return s;
}
} // namespace

TEST (ReviewB2, B2_03_FactsUpgradeAcceptsAnInPlaceRewriteWithRestoredMtime)
{
#ifdef _WIN32
    sldt::note ("skipped", "POSIX timestamps");
#else
    const fsys::path base = sldt::tempDir ("b2-03");
    fsys::create_directories (base / "Src" / "Keys");
    sldj::writeAudio (jf (base / "Src" / "Keys" / "k.wav"), { sldj::noise (4000, 9) }, 48000, 24);
    const auto v60 = withSmpl (base / "Src" / "Keys" / "k.wav", 60), v61 = withSmpl (base / "Src" / "Keys" / "k.wav", 61);
    { std::ofstream (base / "Src" / "Keys" / "k.wav", std::ios::binary) << v60; }
    app::AppModel m; std::string err; std::string rootId;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    for (auto& r : m.roots()) if (r.kind == "source") rootId = r.id;
    CHECK (m.scanSource (rootId).completed);
    auto& db = m.index().db();
    CHECK (db.run ("UPDATE container_facts SET facts_version = 1, json = json_remove (json, '$.sampler', '$.rms', '$.facts_version')", {}).ok);
    CHECK (rewriteInPlaceKeepingMtime (base / "Src" / "Keys" / "k.wav", v61));
    const auto u = m.upgradeFacts (100);
    sldt::note ("upgrade", std::to_string (u.upgraded) + " upgraded, " + std::to_string (u.skippedChanged) + " changed");
    std::vector<store::Row> rows;
    CHECK (db.query ("SELECT c.json FROM files f JOIN container_facts c ON c.content_hash = f.content_hash WHERE f.rel_path = 'Keys/k.wav'", {}, rows).ok && rows.size() == 1);
    mj::Value v; std::string e; mj::parse (std::get<std::string> (rows[0][0]), v, e);
    sldt::note ("stored_root_note", std::to_string (v.get ("sampler").get ("root_note").i));
    CHECK (u.skippedChanged == 1);                                           // FAILS: 0 (upgraded)
    CHECK (v.get ("sampler").get ("root_note").i != 61);                    // FAILS: the rewritten file's metadata under the old hash
    CHECK (m.close());
#endif
}

// ------------------------------------------------------------------------------------------------ B2-04 (G7)
// setPadNumber accepts levelDb up to +24 and polyLimit up to 64, but the core's kitFromVar clamps them to +12 / 16.
// The inverse patch goes through kitFromVar, so undo does NOT restore the pad exactly (and a reload changes it too).
namespace
{
struct DraftWorld
{
    World W; store::UserData ud; kit::Draft d; std::int64_t id = 0;
    explicit DraftWorld (const char* tag) : W (tag, false)
    {
        std::string err; std::vector<kit::DraftIssue> iss;
        CHECK (ud.open (W.reg, "data").ok);
        CHECK (kit::Draft::create (ud, "K", id, err));
        CHECK (d.load (ud, id, iss, err));
    }
};
} // namespace

TEST (ReviewB2, B2_04_UndoDoesNotRestoreAPadWhoseValuesTheCoreClamps)
{
    DraftWorld D ("b2-04");
    CHECK (D.d.assign (0, -1, fakeChoice (1, "Drums/kick.wav")).empty());
    // [integration note] the fix refuses values outside the core's ranges (levelDb -96..12, polyLimit 1..16), so the
    // reviewer's precondition (20 dB / 40 voices accepted) is now checked as a refusal; the guarantee assertions (undo of
    // an unrelated edit leaves the pad exactly as it was) are kept, at the largest values the core accepts
    CHECK (! D.d.setPadNumber (0, "levelDb", 20).empty());
    CHECK (! D.d.setPadNumber (0, "polyLimit", 40).empty());
    CHECK (D.d.setPadNumber (0, "levelDb", 12).empty());
    CHECK (D.d.setPadNumber (0, "polyLimit", 16).empty());
    CHECK (D.d.setPadNumber (0, "pan", 0.123456789).empty());               // any value the core stores round-trips exactly
    const auto before = kit::Draft::padJson (D.d.kit().pads[0], 0);
    CHECK (D.d.setPadName (0, "Kick").empty());
    CHECK (D.d.undo());                                                      // undoes the NAME only
    sldt::note ("after_undo", "levelDb " + std::to_string (D.d.kit().pads[0].levelDb) + ", polyLimit " + std::to_string (D.d.kit().pads[0].polyLimit));
    CHECK (D.d.kit().pads[0].levelDb == 12);
    CHECK (D.d.kit().pads[0].polyLimit == 16);
    CHECK (kit::Draft::padJson (D.d.kit().pads[0], 0) == before);
}

// ------------------------------------------------------------------------------------------------ B2-05 (G7)
// The kit-level row (kit_json, <= 256 KiB) carries the library entry of EVERY layer (pcm + fileHash + location + role),
// but no edit checks it. A kit inside the v1 defaults (64 pads x 16 layers) with ordinary relative paths is accepted
// edit by edit and then can never be saved: every flush fails "kit_too_large" (the shell's close-time save ignores it).
TEST (ReviewB2, B2_05_AKitWithinTheV1LimitsCannotBeSaved)
{
    DraftWorld D ("b2-05");
    int refused = 0;
    for (int p = 0; p < sd::kV1Pads; ++p)
        for (int l = 0; l < sd::kV1Layers; ++l)
        {
            const auto rel = "Libraries/Vendor Drum Collection/Acoustic Kit 03/Pad " + std::to_string (p) + "/Layer_" + std::to_string (l) + ".wav";   // ~70 bytes
            auto c = fakeChoice (p * 100 + l, rel); c.role = "Snare";                // the label role, as the shell passes it
            if (! D.d.assign (p, -1, c).empty()) ++refused;
        }
    sldt::note ("refused_edits", std::to_string (refused));
    sldt::note ("kit_json_bytes", std::to_string (D.d.kitJson().size()));
    std::string err;
    const bool saved = D.d.flush (D.ud, 1000, true, err);
    sldt::note ("flush", saved ? "ok" : err);
    CHECK (refused > 0 || saved);                                            // FAILS: every edit accepted, nothing can be saved
}

// ------------------------------------------------------------------------------------------------ B2-06 (G7)
// Undo bypasses the v1 limits: with 'beyond v1' switched off again, undo brings back a pad above 64.
TEST (ReviewB2, B2_06_UndoRestoresABeyondV1PadAfterTheOwnerSwitchedBeyondV1Off)
{
    DraftWorld D ("b2-06");
    CHECK (D.d.setBeyondV1 (true).empty());
    CHECK (D.d.assign (70, -1, fakeChoice (7, "x/y.wav")).empty());
    CHECK (D.d.clearPad (70).empty());
    CHECK (D.d.setBeyondV1 (false).empty());                                 // allowed: no pad beyond v1 now
    // [integration note] the fix refuses this undo (with a reason) while 'beyond v1' is off, so the reviewer's
    // precondition CHECK (undo succeeded) is replaced by noting the outcome; the guarantee assertion is unchanged
    std::string why; const bool undone = D.d.undo (&why);
    sldt::note ("undo", undone ? "done" : why);
    sldt::note ("pad71_used", D.d.kit().pads[70].used ? "yes" : "no");
    CHECK (! (D.d.kit().pads[70].used && ! D.d.beyondV1()));                 // FAILS: pad 71 used, beyond v1 off
}

// ------------------------------------------------------------------------------------------------ B2-07 (G12)
// applyProfile reports a conflict only when two pads have the same ROLE. A re-noted pad that lands on the note of a pad
// the profile left unchanged (unassigned / pitched / conflict) is not reported: two pads silently share one note.
TEST (ReviewB2, B2_07_AProfileNoteCollisionWithAnUnchangedPadIsNotReported)
{
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    k.pads[0].used = true; k.pads[0].name = "Kick"; k.pads[0].notes = { { 36, 0 } };
    k.pads[1].used = true; k.pads[1].name = "Zap";  k.pads[1].notes = { { 38, 0 } };   // no role: left unchanged
    k.pads[2].used = true; k.pads[2].name = "Piano C3"; k.pads[2].notes = { { 48, 0 } };
    kit::Profile p; p.name = "P"; p.byRole["kick"] = { { 38, 0 } }; p.byRole["snare"] = { { 48, 0 } };
    k.pads[3].used = true; k.pads[3].name = "Snare"; k.pads[3].notes = { { 40, 0 } };
    kit::ProfileReport rep; std::string map;
    const auto out = kit::applyProfile (k, p, { { 0, "kick" }, { 3, "snare" } }, { 2 }, rep, map);
    sldt::note ("pad1", std::to_string (out.pads[0].notes[0].note) + " pad2 " + std::to_string (out.pads[1].notes[0].note)
                + " pad3 " + std::to_string (out.pads[2].notes[0].note) + " pad4 " + std::to_string (out.pads[3].notes[0].note));
    CHECK (out.pads[0].notes[0].note == out.pads[1].notes[0].note);          // the collision exists (pad 1 and 2 on 38)
    CHECK (out.pads[3].notes[0].note == out.pads[2].notes[0].note);          // and the pitched pad 3 vs snare pad 4 on 48
    CHECK (rep.conflicts.size() >= 2);                                       // FAILS: 0 conflicts reported
}

// ------------------------------------------------------------------------------------------------ B2-08 (G12)
// A role bound to NO note (a user profile restored from a backup may hold "kick": []) is reported "unassigned" - but
// the pad's notes are replaced by the empty list: the pad becomes unplayable while the report says it was not bound.
TEST (ReviewB2, B2_08_ARoleWithoutNotesSilencesThePadItReportsUnassigned)
{
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    k.pads[0].used = true; k.pads[0].name = "Kick"; k.pads[0].notes = { { 36, 0 } };
    kit::Profile p; p.name = "P"; p.byRole["kick"] = {};
    kit::ProfileReport rep; std::string map;
    const auto out = kit::applyProfile (k, p, { { 0, "kick" } }, {}, rep, map);
    CHECK (rep.unassigned.size() == 1);
    sldt::note ("notes_after", std::to_string (out.pads[0].notes.size()));
    CHECK (! out.pads[0].notes.empty());                                     // FAILS: the pad has no note any more
}

// ------------------------------------------------------------------------------------------------ B2-09 (G8 / G4)
// loadPreview observes cancel only BETWEEN layers: a cancel during one long layer waits for every remaining chunk and
// returns cancelled=false (the shell's ~KitView joins this loader without any deadline, before AppModel::close).
TEST (ReviewB2, B2_09_PreviewCancelIsNotObservedWithinALayer)
{
    World W ("b2-09");
    sldj::writeAudio (jf (W.src / "long.wav"), { sldj::noise (12000000, 4, 0.5f, 5.0) }, 48000, 16);   // 12 chunks
    const auto id = kit::identify (*W.pool, W.reg, W.abs ("long.wav"), true);
    CHECK (id.ok);
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    k.pads[0].used = true; k.pads[0].layers.resize (1);
    auto& s = k.pads[0].layers[0].sample;
    s.absPath = juce::String (W.abs ("long.wav")); s.fileHash = juce::String (id.contentHash); s.pcmDigest = juce::String (id.pcmId);
    std::atomic<bool> cancel { false };
    std::chrono::steady_clock::time_point cancelledAt;
    std::thread t ([&] { std::this_thread::sleep_for (std::chrono::milliseconds (150)); cancelledAt = std::chrono::steady_clock::now(); cancel.store (true); });
    const auto L = kit::loadPreview (*W.pool, W.reg, k, {}, 200u << 20, &cancel);
    const auto end = std::chrono::steady_clock::now();
    t.join();
    const auto lateMs = std::chrono::duration_cast<std::chrono::milliseconds> (end - cancelledAt).count();
    sldt::note ("returned_ms_after_cancel", std::to_string (lateMs)); sldt::note ("cancelled", L.cancelled ? "yes" : "no");
    CHECK (L.cancelled);                                                     // FAILS: the layer was decoded to the end
}
