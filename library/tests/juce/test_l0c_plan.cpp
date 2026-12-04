// L0c C6 (design D2 4.7, RA1 RM-2.3 / RM-4): a grouping plan materialised into a draft with re-identified files; round
// robin verified through the engine (the pinned core render; on Windows also the pinned VST3); profiles: the built-in
// .dudumaps byte-identical to the core, notes-only swaps, conflicts and pitched keys reported. Synthetic files only.
#include "T.h"
#include "JuceUtil.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "kit/Plan.h"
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
    fsys::path base, app, src, data;
    fs::RootRegistry reg;
    std::unique_ptr<fs::SafeWriter> w;
    std::unique_ptr<worker::WorkerPool> pool;
    store::UserData ud;
    explicit World (const std::string& tag)
    {
        base = sldt::tempDir (tag); app = base / "App"; src = base / "Samples"; data = base / "AppData";
        for (auto& d : { app, src, data }) fsys::create_directories (d);
        const fsys::path exe (SLD_PRODUCT_EXE); fsys::copy_file (exe, app / exe.filename());
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok); CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        pool = std::make_unique<worker::WorkerPool> (s8 (app / exe.filename()), w.get(), "data");
        CHECK (ud.open (reg, "data").ok);
    }
    organise::GroupItem item (const std::string& rel, const std::string& role)
    {
        const auto d = sd::decodeSample (jf (src / rel), false);                 // the index's values (test only)
        organise::GroupItem g; g.rel = rel; g.pcmId = d.fp.digest; g.contentHash = d.fileHash; g.family = "percussion"; g.role = role;
        g.rate = d.rate; g.channels = d.fileChannels; g.frames = d.frames;
        return g;
    }
};
int zeroCrossings (const std::vector<float>& x, size_t from, size_t n)
{
    int z = 0; for (size_t i = from + 1; i < from + n && i < x.size(); ++i) z += (x[i - 1] < 0) != (x[i] < 0);
    return z;
}
std::string kitJson (const sd::Kit& k) { return sd::kitToJson (k, juce::File()).toStdString(); }
} // namespace

TEST (L0cPlan, AMaterialisedRoundRobinPlaysItsVariantsInOrderThroughTheEngine)
{
    World W ("l0c-plan1");
    const double r = 48000;
    const double freqs[] = { 300.0, 600.0, 1200.0 };
    for (int k = 0; k < 3; ++k) sldj::writeAudio (jf (W.src / "Perc" / ("Cowbell rr" + std::to_string (k + 1) + ".wav")), { sldj::sine (4800, freqs[k], r, 0.5f) }, r, 24);
    std::vector<organise::GroupItem> items;
    for (int k = 0; k < 3; ++k) items.push_back (W.item ("Perc/Cowbell rr" + std::to_string (k + 1) + ".wav", "Cowbell"));
    const auto plan = organise::planKit (items);
    CHECK (plan.pads.size() == 1);
    CHECK (plan.pads[0].mode == organise::PlanPad::RoundRobin && plan.pads[0].layers.size() == 3);
    std::int64_t id = 0; std::string err; CHECK (kit::Draft::create (W.ud, "RR", id, err));
    kit::Draft d; std::vector<kit::DraftIssue> iss; CHECK (d.load (W.ud, id, iss, err));
    const auto rep = kit::materialise (d, plan, items, "src", *W.pool, W.reg);
    CHECK (rep.issues.empty()); CHECK (rep.pads == 1 && rep.layers == 3);
    CHECK (d.library().size() == 3 && d.library().at ("0.2").location == "src:Perc/Cowbell rr3.wav");
    std::vector<kit::DraftIssue> bi; const auto kit = d.build (W.reg, bi); CHECK (bi.empty());
    CHECK (kit.pads[0].layerMode == sd::LayerMode::RoundRobin);
    // six hits, 250 ms apart: the variants must play 1,2,3,1,2,3
    sldj::RenderSpec spec; spec.rate = r; spec.block = 256; spec.frames = 6 * 12000 + 4800;
    const int note = kit.pads[0].notes.empty() ? 36 : kit.pads[0].notes[0].note;
    for (int h = 0; h < 6; ++h) spec.events.push_back ({ h * 12000, note, 100 });
    auto check = [&] (const sldj::Outputs& o, const char* who)
    {
        const auto dm = sldj::downmix (o);
        std::string seq;
        for (int h = 0; h < 6; ++h)
        {
            const int z = zeroCrossings (dm[0], (size_t) (h * 12000 + 200), 2400);   // 50 ms: 300 Hz -> 30, 600 -> 60, 1200 -> 120
            seq += z < 45 ? '1' : z < 90 ? '2' : '3';
        }
        sldt::note (std::string ("rr_sequence_") + who, seq);
        CHECK (seq == "123123");
    };
    sldj::Outputs core; CHECK (sldj::renderCore (kit, spec, core, err)); check (core, "core");
#if SLD_VST3_HOST
    if (sldj::pinnedTestBundle().exists()) { sldj::Outputs vst; CHECK (sldj::renderVst (kit, spec, vst, err)); check (vst, "vst3"); }
    else { CHECK (false); sldt::note ("bundle", "SLD_TEST_VST3 missing"); }
#endif
    // a file changed after planning is not placed
    { std::ofstream (W.src / "Perc" / "Cowbell rr2.wav", std::ios::binary | std::ios::app) << "x"; }
    kit::Draft d2; std::int64_t id2 = 0; CHECK (kit::Draft::create (W.ud, "RR2", id2, err)); CHECK (d2.load (W.ud, id2, iss, err));
    const auto rep2 = kit::materialise (d2, plan, items, "src", *W.pool, W.reg);
    bool changed = false; for (auto& i : rep2.issues) changed |= i.code == "changed";
    CHECK (changed); CHECK (rep2.layers == 2);
}

TEST (L0cPlan, BuiltinProfilesProduceTheCoresDudumapsByteForByte)
{
    const auto def = sd::Kit::makeDefault();
    std::map<int, std::string> roles;
    const auto r = sd::midiMapRoles();
    for (int i = 0; i < r.size(); ++i) roles[i] = r[i].toStdString();
    const auto ids = kit::builtinProfileIds();
    CHECK (ids.size() == 12);
    for (auto& id : ids)
    {
        kit::Profile p; CHECK (kit::builtinProfile (id, p));
        sd::MidiMap ref; juce::StringArray un; CHECK (sd::builtinMidiMap (juce::String (id), def, sd::MapAssign::ByPadOrder, ref, un));
        kit::ProfileReport rep; std::string ours;
        (void) kit::applyProfile (def, p, roles, {}, rep, ours);
        const bool same = ours == sd::midiMapToJson (ref).toStdString();
        if (! same) sldt::note ("differs", id);
        CHECK (same);
    }
}

TEST (L0cPlan, AProfileSwapChangesNotesOnlyAndReportsConflictsPitchedKeysAndFallbacks)
{
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    auto mk = [&] (int i, const char* name, int note) { auto& P = k.pads[(size_t) i]; P.used = true; P.name = name; P.notes = { { note, 0 } }; P.levelDb = -i; P.layers.resize (1); P.layers[0].sample.absPath = "/x/" + juce::String (i) + ".wav"; };
    mk (0, "Kick", 30); mk (1, "Snare", 31); mk (2, "Snare B", 32); mk (3, "Floor Tom 1 top", 33); mk (4, "Piano C4", 60); mk (5, "Shaker", 34);
    std::map<int, std::string> roles { { 0, "Kick" }, { 1, "Snare" }, { 2, "Snare" }, { 5, "Shaker" } };     // pad 3: no role (name fallback)
    kit::Profile gm; CHECK (kit::builtinProfile ("general-midi", gm));
    kit::ProfileReport rep; std::string map;
    const auto after = kit::applyProfile (k, gm, roles, { 4 }, rep, map);
    CHECK (after.pads[0].notes.size() == 1 && after.pads[0].notes[0].note == 36);
    CHECK (after.pads[1].notes[0].note == 38);
    CHECK (after.pads[2].notes[0].note == 32);                                // conflict: unchanged
    CHECK (rep.conflicts.size() == 1);
    CHECK (after.pads[3].notes[0].note == 43); CHECK (rep.byNameFallback.size() == 1);   // GM Floor Tom 1 (core table)
    CHECK (after.pads[4].notes[0].note == 60); CHECK (rep.pitchedKept.size() == 1);
    CHECK (after.pads[5].notes[0].note == 34); CHECK (rep.unassigned.size() == 1);       // not a kit-piece role
    // notes only: putting the old notes back gives the original document exactly
    auto back = after; for (int i = 0; i < sd::kMaxPads; ++i) back.pads[(size_t) i].notes = k.pads[(size_t) i].notes;
    CHECK (kitJson (back) == kitJson (k));
    CHECK (map.find ("\"notes\"") != std::string::npos);
}

TEST (L0cPlan, ProfilesPersistInUserDataAndAreRevalidatedOnLoad)
{
    World W ("l0c-plan4");
    kit::Profile p; CHECK (kit::builtinProfile ("superior-drummer3", p)); p.name = "My SD3"; p.source = "user";
    std::string err;
    CHECK (kit::saveProfile (W.ud, p, "{}", err));
    kit::Profile q; CHECK (kit::loadProfile (W.ud, "My SD3", q, err));
    bool same = q.byRole.size() == p.byRole.size();
    for (auto& [r, n] : p.byRole) { const auto it = q.byRole.find (r); same &= it != q.byRole.end() && it->second.size() == n.size();
                                    if (same) for (size_t i = 0; i < n.size(); ++i) same &= it->second[i].note == n[i].note && it->second[i].channel == n[i].channel; }
    CHECK (same);
    // a restored backup is untrusted: an invalid note is refused on load
    CHECK (W.ud.db().run ("UPDATE profiles SET role_bindings_json = '{\"Kick\":[{\"note\":300,\"channel\":0}]}' WHERE name = 'My SD3'", {}).ok);
    kit::Profile bad; CHECK (! kit::loadProfile (W.ud, "My SD3", bad, err)); sldt::note ("refused", err);
}
