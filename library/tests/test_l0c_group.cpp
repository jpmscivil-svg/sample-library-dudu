// L0c C6 RA1 RM-2 / RM-3 (design D1 3.7, D2 4.7): deterministic grouping into a kit plan, with evidence, abstention,
// velocity ranges over 1..127, pitched multisamples with a stretch report, and reduction plans. Genre-neutral, synthetic.
#include "T.h"
#include "organise/Group.h"
#include <algorithm>
#include <random>
#include <string>

using namespace sld::organise;
namespace
{
GroupItem item (const std::string& rel, const std::string& family = "unknown", const std::string& role = "", double rms = 0.1)
{
    static std::int64_t id = 0;
    GroupItem g; g.id = ++id; g.rel = rel; g.family = family; g.role = role; g.rms = rms; g.rate = 48000; g.channels = 2; g.frames = 48000;
    return g;
}
const PlanPad* pad (const KitPlan& p, const std::string& name) { for (auto& x : p.pads) if (x.name == name) return &x; return nullptr; }
bool has (const KitPlan& p, const std::string& code) { for (auto& r : p.report) if (r.code == code) return true; return false; }
std::string dump (const KitPlan& p)
{
    std::string s;
    for (auto& x : p.pads) { s += x.name + "|" + std::to_string (x.mode) + "|" + std::to_string (x.note) + ":"; for (auto& l : x.layers) s += std::to_string (l.item) + "," + std::to_string (l.velLo) + "-" + std::to_string (l.velHi) + "," + std::to_string (l.tuneSemis) + "," + std::to_string (l.rr) + ";"; s += "\n"; }
    for (auto& r : p.report) s += r.code + "|" + r.where + "|" + r.detail + "\n";
    return s;
}
bool coversWithoutGaps (const PlanPad& p)
{   // velocity levels (unique ranges) tile 1..127
    std::vector<std::pair<int, int>> r; for (auto& l : p.layers) r.push_back ({ l.velLo, l.velHi });
    std::sort (r.begin(), r.end()); r.erase (std::unique (r.begin(), r.end()), r.end());
    int next = 1; for (auto& [lo, hi] : r) { if (lo != next || hi < lo) return false; next = hi + 1; }
    return next == 128;
}
} // namespace

TEST (L0cGroup, NameTokensAreParsedConservatively)
{
    CHECK (noteFromName ("C4") == 60); CHECK (noteFromName ("F#2") == 42); CHECK (noteFromName ("Db3") == 49); CHECK (noteFromName ("A-1") == 9); CHECK (noteFromName ("H2") == -1);
    auto t = parseName ("Drums/Snare/Snare_Top_v3_rr2.wav");
    CHECK (t.velIndex == 3); CHECK (t.rr == 2); CHECK (t.stem == "snare top");
    t = parseName ("Strings/Violin pizz mf C4.wav"); CHECK (t.dynamicsRank == 4); CHECK (t.note == 60); CHECK (t.stem == "violin pizz");
    t = parseName ("Kicks/Kick 03.wav"); CHECK (t.plainNumber); CHECK (t.velIndex < 0 && t.rr < 0); CHECK (t.stem == "kick");
    t = parseName ("Vox/vox1.wav"); CHECK (t.velIndex < 0); CHECK (t.stem == "vox1");
}

TEST (L0cGroup, DeclaredDynamicsAndRoundRobinsStackIntoOnePadCovering1To127)
{
    std::vector<GroupItem> in;
    for (const char* d : { "pp", "mf", "ff" }) in.push_back (item (std::string ("Kit/Snare/Snare ") + d + ".wav", "drums", "Snare"));
    for (int v = 1; v <= 2; ++v) for (int rr = 1; rr <= 3; ++rr) in.push_back (item ("Kit/Tom/Tom_v" + std::to_string (v) + "_rr" + std::to_string (rr) + ".wav", "drums", "Rack Tom 1"));
    const auto plan = planKit (in);
    sldt::note ("plan", dump (plan));
    const auto* sn = pad (plan, "Snare"); CHECK (sn != nullptr);
    if (sn) { CHECK (sn->layers.size() == 3); CHECK (sn->mode == PlanPad::Velocity); CHECK (coversWithoutGaps (*sn));
              CHECK (in[(size_t) sn->layers[0].item].rel.find ("pp") != std::string::npos); CHECK (in[(size_t) sn->layers[2].item].rel.find ("ff") != std::string::npos);
              CHECK (! sn->evidence.empty()); }
    const auto* tom = pad (plan, "Rack Tom 1"); CHECK (tom != nullptr);
    if (tom) { CHECK (tom->layers.size() == 6); CHECK (tom->mode == PlanPad::RoundRobin); CHECK (coversWithoutGaps (*tom));
               CHECK (tom->layers[0].rr == 1 && tom->layers[2].rr == 3 && tom->layers[3].velLo > tom->layers[2].velHi); }
    CHECK (plan.pads.size() == 2);
}

TEST (L0cGroup, DeclaredRangesWinAndUndeclaredOrderIsInferredOnlyWhenTheFolderSaysVelocity)
{
    std::vector<GroupItem> in;
    auto a = item ("Kit/Clap/Clap v1.wav", "drums", ""); a.velLo = 1; a.velHi = 90; in.push_back (a);
    auto b = item ("Kit/Clap/Clap v2.wav", "drums", ""); b.velLo = 80; b.velHi = 127; in.push_back (b);   // declared overlap kept
    in.push_back (item ("Perc/Velocity Layers/Conga 1.wav", "percussion", "Conga", 0.40));
    in.push_back (item ("Perc/Velocity Layers/Conga 2.wav", "percussion", "Conga", 0.05));
    in.push_back (item ("Perc/Velocity Layers/Conga 3.wav", "percussion", "Conga", 0.20));
    const auto plan = planKit (in);
    sldt::note ("plan", dump (plan));
    const auto* clap = pad (plan, "Clap"); CHECK (clap != nullptr);
    if (clap) { CHECK (clap->layers.size() == 2); CHECK (clap->layers[0].velDeclared && clap->layers[0].velHi == 90 && clap->layers[1].velLo == 80); }
    const auto* conga = pad (plan, "Conga"); CHECK (conga != nullptr);
    if (conga)
    {
        CHECK (conga->layers.size() == 3); CHECK (coversWithoutGaps (*conga));
        CHECK (in[(size_t) conga->layers[0].item].rel.find ("Conga 2") != std::string::npos);   // quietest first
        CHECK (in[(size_t) conga->layers[2].item].rel.find ("Conga 1") != std::string::npos);
        CHECK (conga->layers[0].velInferred); CHECK (! conga->flags.empty());
    }
}

TEST (L0cGroup, NumberedVariantsAreFlaggedNotGuessedAndArticulationsStayApart)
{
    std::vector<GroupItem> in;
    for (int i = 1; i <= 3; ++i) in.push_back (item ("Kicks/Kick 0" + std::to_string (i) + ".wav", "drums", "Kick"));
    auto pz = item ("Strings/Violin pizz.wav", "strings", "Violin"); pz.articulation = "pizzicato"; in.push_back (pz);
    auto lg = item ("Strings/Violin legato.wav", "strings", "Violin"); lg.articulation = "legato"; in.push_back (lg);
    const auto plan = planKit (in);
    sldt::note ("plan", dump (plan));
    int kicks = 0; for (auto& p : plan.pads) if (p.role == "Kick") { ++kicks; CHECK (p.layers.size() == 1); CHECK (! p.flags.empty()); }
    CHECK (kicks == 3); CHECK (has (plan, "ambiguous"));
    int violins = 0; for (auto& p : plan.pads) if (p.role == "Violin") ++violins;
    CHECK (violins == 2);
}

TEST (L0cGroup, PitchedMultisamplesGetOnePadPerKeyWithAStretchReport)
{
    std::vector<GroupItem> in;
    for (const char* n : { "C3", "C4", "C5" }) { auto x = item (std::string ("Keys/Piano/Piano ") + n + ".wav", "keys", "Piano"); x.rate = 96000; in.push_back (x); }
    auto plan = planKit (in);
    int keys = 0; for (auto& p : plan.pads) if (p.pitched) ++keys;
    CHECK (keys == 25);                                                       // C3..C5
    const auto* fs3 = pad (plan, "Piano F#3"); CHECK (fs3 != nullptr);
    if (fs3) { CHECK (fs3->note == 54); CHECK (fs3->layers.size() == 1 && fs3->layers[0].tuneSemis == -6.0); }   // tie: pitch down from C4
    const auto* b4 = pad (plan, "Piano B4"); CHECK (b4 != nullptr);
    if (b4) { CHECK (b4->layers[0].tuneSemis == -1.0); }
    CHECK (has (plan, "stretch")); CHECK (! has (plan, "stretch_above_validated"));   // 96k/48k x 2^(5/12) = 2.67
    // a high source rate with an upward stretch above the validated 4.0 is flagged
    for (auto& x : in) x.rate = 192000;
    plan = planKit (in);
    CHECK (has (plan, "stretch_above_validated"));
    // the owner's key range with a stretch limit: keys beyond it get no pad, reported
    PlanOptions o; o.keyLo = 30; o.keyHi = 90; o.maxStretchSemis = 7;
    plan = planKit (in, o);
    CHECK (has (plan, "beyond_stretch"));
    for (auto& p : plan.pads) for (auto& l : p.layers) CHECK (std::abs (l.tuneSemis) <= 7);
}

TEST (L0cGroup, LimitsProduceAReductionPlanAndNotRepresentableFeaturesAreListed)
{
    std::vector<GroupItem> in;
    for (int rr = 1; rr <= 40; ++rr) in.push_back (item ("Big/Shaker rr" + std::to_string (rr) + ".wav", "percussion", "Shaker"));
    for (int i = 0; i < 70; ++i) in.push_back (item ("Many/Hit" + std::string (1, (char) ('a' + i % 26)) + std::string (1, (char) ('a' + i / 26)) + ".wav"));
    auto looped = item ("Pads/Warm pad.wav", "synth", "Pad"); looped.loops = 1; in.push_back (looped);
    auto surround = item ("Fx/Wide.wav", "fx", "Riser"); surround.channels = 6; in.push_back (surround);
    const auto plan = planKit (in);
    CHECK (has (plan, "reduction_needed")); CHECK (has (plan, "beyond_v1")); CHECK (has (plan, "not_representable"));
    const auto* sh = pad (plan, "Shaker"); CHECK (sh != nullptr); if (sh) CHECK (sh->layers.size() == 40);   // nothing dropped
}

TEST (L0cGroup, ThePlanIsDeterministic)
{
    std::vector<GroupItem> in;
    for (const char* d : { "pp", "mf", "ff" }) in.push_back (item (std::string ("Kit/Snare ") + d + ".wav", "drums", "Snare"));
    for (const char* n : { "C2", "G2", "C3" }) in.push_back (item (std::string ("Keys/Bass ") + n + ".wav", "bass", "Bass"));
    for (int i = 1; i <= 3; ++i) in.push_back (item ("Kit/Ride 0" + std::to_string (i) + ".wav", "drums", "Ride"));
    const auto ref = dump (planKit (in));
    std::mt19937 rng (7);
    for (int k = 0; k < 20; ++k)
    {
        auto sh = in; std::shuffle (sh.begin(), sh.end(), rng);
        // item indices differ after a shuffle: compare by path
        auto p = planKit (sh);
        std::string s; for (auto& x : p.pads) { s += x.name + ":"; for (auto& l : x.layers) s += sh[(size_t) l.item].rel + ";"; s += "\n"; }
        std::string r; auto q = planKit (in); for (auto& x : q.pads) { r += x.name + ":"; for (auto& l : x.layers) r += in[(size_t) l.item].rel + ";"; r += "\n"; }
        CHECK (s == r);
    }
    CHECK (dump (planKit (in)) == ref);
}
