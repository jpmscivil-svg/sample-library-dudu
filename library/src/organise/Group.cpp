// L0c C6 RA1 RM-2 / RM-3 - see Group.h.
#include "organise/Group.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>

namespace sld::organise
{
namespace
{
constexpr double kValidatedMaxRatio = 4.0;    // the pinned engine's validated read ratio (sd::kValidatedMaxRatio)
std::string lower (std::string s) { for (auto& c : s) c = (char) std::tolower ((unsigned char) c); return s; }
bool allDigits (const std::string& s) { return ! s.empty() && s.size() <= 4 && std::all_of (s.begin(), s.end(), [] (char c) { return std::isdigit ((unsigned char) c); }); }
int prefixedNumber (const std::string& t, std::initializer_list<const char*> prefixes)
{
    for (const char* p : prefixes)
    {
        const std::string ps (p);
        if (t.size() > ps.size() && t.compare (0, ps.size(), ps) == 0 && allDigits (t.substr (ps.size())) && t.size() - ps.size() <= 2) return std::stoi (t.substr (ps.size()));
    }
    return -1;
}
int dynamicsRank (const std::string& t)
{
    static const std::vector<std::pair<const char*, int>> d { { "ppp", 0 }, { "pp", 1 }, { "p", 2 }, { "mp", 3 }, { "mf", 4 }, { "f", 5 }, { "ff", 6 }, { "fff", 7 },
                                                              { "soft", 1 }, { "medium", 4 }, { "med", 4 }, { "hard", 6 }, { "loud", 6 } };
    for (auto& [w, r] : d) if (t == w) return r;
    return -1;
}
std::string dirOf (const std::string& rel) { const auto s = rel.find_last_of ('/'); return s == std::string::npos ? std::string() : rel.substr (0, s); }
std::string fileOf (const std::string& rel) { const auto s = rel.find_last_of ('/'); return s == std::string::npos ? rel : rel.substr (s + 1); }
std::string noteName (int n) { static const char* k[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" }; return std::string (k[n % 12]) + std::to_string (n / 12 - 1); }
std::string title (const std::string& s) { std::string o = s; bool up = true; for (auto& c : o) { if (up && std::isalpha ((unsigned char) c)) c = (char) std::toupper ((unsigned char) c); up = c == ' '; } return o; }
bool velocityFolder (const std::string& dir)
{
    const auto d = lower (fileOf (dir));
    return d.find ("velocity") != std::string::npos || d.find ("dynamic") != std::string::npos || d == "vel" || d.find ("vel layer") != std::string::npos || d.find ("vel_layer") != std::string::npos;
}
// evenly over 1..127, no gaps or overlaps
std::pair<int, int> evenRange (int i, int n) { const int lo = 1 + (127 * i) / n, hi = (127 * (i + 1)) / n; return { lo, std::max (lo, hi) }; }
} // namespace

int noteFromName (const std::string& token)
{
    const auto t = lower (token);
    if (t.size() < 2 || t.size() > 4 || t[0] < 'a' || t[0] > 'g') return -1;
    static const int pcs[] = { 9, 11, 0, 2, 4, 5, 7 };   // a b c d e f g
    int pc = pcs[t[0] - 'a']; std::size_t i = 1;
    if (t[i] == '#' || t[i] == 's') { ++pc; ++i; } else if (t[i] == 'b' && i + 1 < t.size() && (std::isdigit ((unsigned char) t[i + 1]) || t[i + 1] == '-')) { --pc; ++i; }
    const auto oct = t.substr (i);
    if (oct.empty() || ! (allDigits (oct) || (oct[0] == '-' && oct.size() == 2 && std::isdigit ((unsigned char) oct[1])))) return -1;
    const int o = std::stoi (oct);
    if (o < -1 || o > 9) return -1;
    const int n = 12 * (o + 1) + pc;
    return n >= 0 && n <= 127 ? n : -1;
}

NameTokens parseName (const std::string& rel)
{
    NameTokens r;
    auto name = fileOf (rel);
    if (const auto dot = name.find_last_of ('.'); dot != std::string::npos && dot > 0) name.resize (dot);
    std::vector<std::string> raw; std::string cur;
    for (char c : name) { if (std::isalnum ((unsigned char) c) || c == '#') cur += c; else { if (! cur.empty()) raw.push_back (cur); cur.clear(); } }
    if (! cur.empty()) raw.push_back (cur);
    std::vector<std::string> stem;
    for (std::size_t k = 0; k < raw.size(); ++k)
    {
        const auto t = lower (raw[k]);
        const bool nextNum = k + 1 < raw.size() && allDigits (raw[k + 1]);
        if (int d = dynamicsRank (t); d >= 0 && r.dynamicsRank < 0) { r.dynamicsRank = d; r.evidence.push_back ("dynamics '" + raw[k] + "'"); continue; }
        if (int v = prefixedNumber (t, { "velocity", "vel", "vl", "v" }); v >= 0) { r.velIndex = v; r.evidence.push_back ("velocity token '" + raw[k] + "'"); continue; }
        if ((t == "vel" || t == "velocity" || t == "vl") && nextNum) { r.velIndex = std::stoi (raw[k + 1]); r.evidence.push_back ("velocity token '" + raw[k] + " " + raw[k + 1] + "'"); ++k; continue; }
        if (int v = prefixedNumber (t, { "rr", "alt", "var", "rnd" }); v >= 0) { r.rr = v; r.evidence.push_back ("round-robin token '" + raw[k] + "'"); continue; }
        if ((t == "rr" || t == "alt" || t == "var") && nextNum) { r.rr = std::stoi (raw[k + 1]); r.evidence.push_back ("round-robin token '" + raw[k] + " " + raw[k + 1] + "'"); ++k; continue; }
        if (int n = noteFromName (raw[k]); n >= 0) { r.note = n; r.evidence.push_back ("note '" + raw[k] + "'"); continue; }
        if (allDigits (t)) { r.plainNumber = true; continue; }
        stem.push_back (t);
    }
    for (auto& s : stem) r.stem += (r.stem.empty() ? "" : " ") + s;
    return r;
}

KitPlan planKit (const std::vector<GroupItem>& itemsIn, const PlanOptions& opt)
{
    KitPlan plan;
    // deterministic: by path
    std::vector<int> order (itemsIn.size()); for (std::size_t i = 0; i < order.size(); ++i) order[i] = (int) i;
    std::sort (order.begin(), order.end(), [&] (int a, int b) { return itemsIn[(size_t) a].rel < itemsIn[(size_t) b].rel; });
    struct It { int idx; NameTokens t; };
    std::map<std::string, std::vector<It>> groups;                 // ordered keys
    for (int i : order)
    {
        const auto& x = itemsIn[(size_t) i];
        auto t = parseName (x.rel);
        const auto key = dirOf (x.rel) + "|" + t.stem + "|" + x.family + "|" + x.role + "|" + x.articulation;
        groups[key].push_back ({ i, t });
        if (x.loops > 0) plan.report.push_back ({ "not_representable", x.rel, std::to_string (x.loops) + " sampler loop(s): a Sampler Dudu layer plays start..end without looping" });
        if (x.channels > 2) plan.report.push_back ({ "not_representable", x.rel, std::to_string (x.channels) + " channels: Sampler Dudu plays mono or stereo" });
    }
    auto itemName = [&] (const It& it) { return fileOf (itemsIn[(size_t) it.idx].rel); };
    for (auto& [key, g] : groups)
    {
        const auto& first = itemsIn[(size_t) g[0].idx];
        const auto stemTitle = title (g[0].t.stem.empty() ? fileOf (dirOf (first.rel)) : g[0].t.stem);
        const auto baseName = first.role.empty() ? stemTitle : first.role;
        std::set<int> notes;
        bool anyRR = false, anyDyn = false, anyVelIdx = false, anyPlain = false;
        for (auto& it : g)
        {
            const auto& x = itemsIn[(size_t) it.idx];
            const int n = it.t.note >= 0 ? it.t.note : x.rootNote;
            if (n >= 0) notes.insert (n);
            anyRR |= it.t.rr >= 0; anyDyn |= it.t.dynamicsRank >= 0; anyVelIdx |= it.t.velIndex >= 0; anyPlain |= it.t.plainNumber;
        }
        const bool pitched = notes.size() >= 2;
        const bool declaredVel = anyDyn || anyVelIdx;
        const bool inferVel = ! declaredVel && ! anyRR && ! pitched && g.size() > 1 && velocityFolder (dirOf (first.rel));
        // B2-10 / B2-11: a velocity order is only built from ONE consistent declaration - an item without a token next to
        // declared ones, or dynamics words mixed with numbered layers, would have to be guessed
        std::string why;
        if (declaredVel && ! pitched)
        {
            bool undeclared = false; for (auto& it : g) undeclared |= it.t.dynamicsRank < 0 && it.t.velIndex < 0;
            if (undeclared) why = "some files declare a dynamic level and some do not";
            else if (anyDyn && anyVelIdx) why = "dynamics words and numbered velocity layers are mixed";
        }
        // ---- ambiguous: several items told apart only by plain numbers (or nothing at all), or an inconsistent declaration
        if (g.size() > 1 && ! pitched && ((! declaredVel && ! anyRR && ! inferVel) || ! why.empty()))
        {
            if (why.empty()) why = anyPlain ? "numbered variants - round robin, velocity or alternatives cannot be told apart" : "same name - round robin, velocity or alternatives cannot be told apart";
            for (auto& it : g)
            {
                auto nm = itemName (it); if (const auto d = nm.find_last_of ('.'); d != std::string::npos && d > 0) nm.resize (d);
                PlanPad p; p.name = nm; p.family = first.family; p.role = first.role; p.articulation = first.articulation;
                PlanLayer l; l.item = it.idx; p.layers.push_back (l);
                p.flags.push_back ("ambiguous: " + why + "; not stacked");
                p.evidence.push_back ("file '" + itemName (it) + "'");
                plan.pads.push_back (std::move (p));
            }
            plan.report.push_back ({ "ambiguous", dirOf (first.rel), std::to_string (g.size()) + " items of '" + stemTitle + "' left as separate pads (" + why + "; choose how to stack them)" });
            continue;
        }
        // ---- the layers of one zone (all items of a non-pitched group, or the items of one root)
        auto layersOf = [&] (const std::vector<const It*>& zone, PlanPad& pad)
        {
            // velocity level of each item
            std::vector<std::pair<double, const It*>> lv;
            for (auto* it : zone)
            {
                const auto& x = itemsIn[(size_t) it->idx];
                double level = 0;
                if (it->t.dynamicsRank >= 0) level = it->t.dynamicsRank;
                else if (it->t.velIndex >= 0) level = it->t.velIndex;
                else if (inferVel) level = x.rms;
                lv.push_back ({ level, it });
            }
            std::set<double> levels; for (auto& [l, it] : lv) levels.insert (l);
            const std::vector<double> lvl (levels.begin(), levels.end());
            std::set<std::pair<int, int>> used;                  // (level, rr)
            for (std::size_t li = 0; li < lvl.size(); ++li)
            {
                const auto [lo, hi] = evenRange ((int) li, (int) lvl.size());
                std::vector<const It*> at; for (auto& [l, it] : lv) if (l == lvl[li]) at.push_back (it);
                std::sort (at.begin(), at.end(), [] (const It* a, const It* b) { return a->t.rr < b->t.rr; });
                for (auto* it : at)
                {
                    const auto& x = itemsIn[(size_t) it->idx];
                    const int rr = std::max (0, it->t.rr);
                    if (! used.insert ({ (int) li, rr }).second)
                    {
                        plan.report.push_back ({ "duplicate_slot", x.rel, "same velocity level and round-robin slot as another file: not used (choose one)" });
                        continue;
                    }
                    PlanLayer l; l.item = it->idx; l.rr = rr;
                    if (x.velLo >= 1 && x.velHi >= x.velLo && x.velHi <= 127) { l.velLo = x.velLo; l.velHi = x.velHi; l.velDeclared = true; }
                    else if (lvl.size() > 1) { l.velLo = lo; l.velHi = hi; l.velInferred = inferVel; }
                    pad.layers.push_back (l);
                    for (auto& e : it->t.evidence) pad.evidence.push_back (fileOf (x.rel) + ": " + e);
                    if (inferVel && lvl.size() > 1) pad.evidence.push_back (fileOf (x.rel) + ": velocity order inferred from RMS " + std::to_string (x.rms));
                }
            }
            // B2-12: when only some layers declare a range, the others are placed in the velocities nobody declared
            {
                std::vector<PlanLayer*> und; std::vector<bool> free (128, true); bool anyDecl = false;
                for (auto& l : pad.layers) { if (l.velDeclared) { anyDecl = true; for (int v = l.velLo; v <= l.velHi; ++v) free[(size_t) v] = false; } else und.push_back (&l); }
                if (anyDecl && ! und.empty())
                {
                    std::vector<int> freeVel; for (int v = 1; v <= 127; ++v) if (free[(size_t) v]) freeVel.push_back (v);
                    std::vector<int> levelsU;                            // distinct undeclared levels, in order (layers of one level share it)
                    std::map<int, int> levelOf; int prevLo = -1, idx = -1;
                    for (auto* l : und) { if (l->velLo != prevLo) { ++idx; prevLo = l->velLo; } levelOf[(int) (l - pad.layers.data())] = idx; }
                    const int n = idx + 1;
                    if ((int) freeVel.size() >= n)
                    {
                        for (auto* l : und)
                        {
                            const int k = levelOf[(int) (l - pad.layers.data())];
                            const auto a = (size_t) ((freeVel.size() * (size_t) k) / (size_t) n), b = (size_t) ((freeVel.size() * (size_t) (k + 1)) / (size_t) n) - 1;
                            // a range is contiguous: the longest run of free velocities in this level's share
                            std::size_t bestA = a, bestB = a, runA = a;
                            for (std::size_t x = a; x <= b; ++x)
                            {
                                if (x > a && freeVel[x] != freeVel[x - 1] + 1) runA = x;
                                if (freeVel[x] - freeVel[runA] > freeVel[bestB] - freeVel[bestA]) { bestA = runA; bestB = x; }
                            }
                            l->velLo = freeVel[bestA]; l->velHi = freeVel[bestB]; l->velInferred = false;
                        }
                        int covered = 0; std::vector<bool> on (128, false);
                        for (auto& l : pad.layers) for (int v = l.velLo; v <= l.velHi; ++v) on[(size_t) v] = true;
                        for (int v = 1; v <= 127; ++v) covered += on[(size_t) v];
                        pad.flags.push_back ("velocity ranges partly declared: the other layers fill the velocities nobody declared"
                                             + std::string (covered < 127 ? " (" + std::to_string (127 - covered) + " velocities play no layer)" : ""));
                    }
                    else
                    {
                        pad.flags.push_back ("ambiguous: declared velocity ranges leave no room for the other layers (they overlap)");
                        plan.report.push_back ({ "velocity_overlap", pad.name, "declared ranges cover every velocity; undeclared layers overlap them" });
                    }
                }
            }
            pad.mode = anyRR ? PlanPad::RoundRobin : PlanPad::Velocity;
            if (inferVel) pad.flags.push_back ("velocity order inferred from measured RMS (folder '" + fileOf (dirOf (first.rel)) + "')");
        };
        if (! pitched)
        {
            PlanPad p; p.name = baseName; p.family = first.family; p.role = first.role; p.articulation = first.articulation;
            if (! p.articulation.empty() && p.name.find (p.articulation) == std::string::npos) p.name += " " + p.articulation;
            std::vector<const It*> zone; for (auto& it : g) zone.push_back (&it);
            layersOf (zone, p);
            plan.pads.push_back (std::move (p));
            continue;
        }
        // ---- pitched multisample: one pad per key, nearest root, fixed tune, stretch report
        std::map<int, std::vector<const It*>> zones;
        for (auto& it : g) { const auto& x = itemsIn[(size_t) it.idx]; const int n = it.t.note >= 0 ? it.t.note : x.rootNote; if (n >= 0) zones[n].push_back (&it); else plan.report.push_back ({ "unplaced", x.rel, "no root note in a pitched group" }); }
        int lo = opt.keyLo, hi = opt.keyHi;
        if (lo < 0 || hi < 0)
        {
            int dlo = 128, dhi = -1;
            for (auto& it : g) { const auto& x = itemsIn[(size_t) it.idx]; if (x.keyLo >= 0 && x.keyHi >= x.keyLo) { dlo = std::min (dlo, x.keyLo); dhi = std::max (dhi, x.keyHi); } }
            if (dhi >= 0) { lo = dlo; hi = dhi; } else { lo = zones.begin()->first; hi = zones.rbegin()->first; }
        }
        lo = std::clamp (lo, 0, 127); hi = std::clamp (hi, lo, 127);
        int made = 0;
        for (int k = lo; k <= hi; ++k)
        {
            int best = -1;
            for (auto& [r, z] : zones) if (best < 0 || std::abs (r - k) < std::abs (best - k) || (std::abs (r - k) == std::abs (best - k) && r > best)) best = r;   // tie: pitch down
            if (std::abs (best - k) > opt.maxStretchSemis) { plan.report.push_back ({ "beyond_stretch", stemTitle + " " + noteName (k), "no root within " + std::to_string (opt.maxStretchSemis) + " semitones" }); continue; }
            if (made >= 128) { plan.report.push_back ({ "pitched_truncated", stemTitle, "more than 128 keys: keys from " + noteName (k) + " up have no pad" }); break; }
            PlanPad p; p.name = stemTitle + " " + noteName (k); p.family = first.family; p.role = first.role; p.articulation = first.articulation;
            p.pitched = true; p.note = k;
            layersOf (zones[best], p);
            for (auto& l : p.layers)
            {
                l.tuneSemis = k - best;
                const auto& x = itemsIn[(size_t) l.item];
                const double ratio = (x.rate > 0 ? x.rate / opt.deviceRate : 1.0) * std::pow (2.0, std::max (0.0, l.tuneSemis) / 12.0);
                p.worstReadRatio = std::max (p.worstReadRatio, ratio);
            }
            p.evidence.push_back ("key " + noteName (k) + ": nearest root " + noteName (best) + ", tune " + std::to_string (k - best) + " semitones");
            if (p.worstReadRatio > kValidatedMaxRatio)
                plan.report.push_back ({ "stretch_above_validated", p.name, "read ratio " + std::to_string (p.worstReadRatio) + " > 4.0: anti-aliasing incomplete above it" });
            plan.pads.push_back (std::move (p)); ++made;
        }
        plan.report.push_back ({ "stretch", stemTitle, std::to_string (made) + " pads " + noteName (lo) + ".." + noteName (hi) + " from " + std::to_string (zones.size()) + " roots" });
    }
    // ---- limits: reduction plan, never a silent drop
    for (auto& p : plan.pads)
    {
        if ((int) p.layers.size() > 32)
            plan.report.push_back ({ "reduction_needed", p.name, std::to_string (p.layers.size()) + " layers > 32 (engine limit): drop round-robin variants or merge velocity levels (owner's choice)" });
        else if ((int) p.layers.size() > opt.targetLayers)
            plan.report.push_back ({ "beyond_v1", p.name, std::to_string (p.layers.size()) + " layers > " + std::to_string (opt.targetLayers) + ": not visible in Sampler Dudu v1 unless reduced" });
    }
    if ((int) plan.pads.size() > opt.targetPads)
        plan.report.push_back ({ "beyond_v1", "kit", std::to_string (plan.pads.size()) + " pads > " + std::to_string (opt.targetPads) + ": split the kit or choose 'beyond v1' (pads above 64 are not visible in Sampler Dudu v1)" });
    return plan;
}
} // namespace sld::organise
