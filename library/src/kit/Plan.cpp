// L0c C6 - see Plan.h.
#include "kit/Plan.h"
#include "kit/Export.h"
#include <set>

namespace sld::kit
{
namespace
{
juce::String j (const std::string& s) { return juce::String::fromUTF8 (s.c_str(), (int) s.size()); }
std::string u (const juce::String& s) { return s.toStdString(); }
std::string normRole (std::string s)
{
    auto x = juce::String (s).toLowerCase().replace ("hihat", "hi-hat").replace ("hi hat", "hi-hat").replace ("bass drum", "kick");
    return x.toStdString();
}
} // namespace

// ================================================================================================= materialise
MaterialiseReport materialise (Draft& d, const organise::KitPlan& plan, const std::vector<organise::GroupItem>& items, const std::string& rootId,
                               worker::WorkerPool& pool, const fs::RootRegistry& reg, int firstPad)
{
    MaterialiseReport rep;
    int padIndex = firstPad;
    for (const auto& pp : plan.pads)
    {
        if (padIndex >= sd::kMaxPads) { rep.issues.push_back ({ pp.name, "not_placed", "no free pad" }); continue; }
        sd::Pad pad; pad.used = true; pad.name = j (pp.name);
        pad.layerMode = pp.mode == organise::PlanPad::RoundRobin ? sd::LayerMode::RoundRobin : sd::LayerMode::Velocity;
        if (pp.note >= 0) pad.notes = { { pp.note, 0 } };
        else if (36 + padIndex <= 127) pad.notes = { { 36 + padIndex, 0 } };
        std::map<int, LibEntry> lib;
        for (const auto& pl : pp.layers)
        {
            const auto& it = items[(size_t) pl.item];
            const auto abs = absPathIn (reg, rootId, it.rel);
            const auto id = identify (pool, reg, abs, true);                  // C2: the worker re-identifies at assignment
            if (! id.ok) { rep.issues.push_back ({ it.rel, "not_placed", id.error }); continue; }
            if (id.pcmId != it.pcmId || id.contentHash != it.contentHash) { rep.issues.push_back ({ it.rel, "changed", "not the audio the plan was made from - re-scan" }); continue; }
            sd::Layer l;
            l.sample.absPath = j (abs); l.sample.fileHash = j (id.contentHash); l.sample.pcmDigest = j (id.pcmId);
            l.sample.frames = it.frames; l.sample.rate = it.rate; l.sample.channels = it.channels;
            l.velLo = pl.velLo; l.velHi = pl.velHi; l.tuneSemis = pl.tuneSemis;
            lib[(int) pad.layers.size()] = { id.pcmId, id.contentHash, rootId + ":" + it.rel, pp.role };
            pad.layers.push_back (l);
        }
        if (pad.layers.empty()) { rep.issues.push_back ({ pp.name, "not_placed", "no layer could be placed" }); continue; }
        if (auto w = d.setPad (padIndex, pad, lib); ! w.empty()) { rep.issues.push_back ({ pp.name, "not_placed", w }); continue; }
        ++rep.pads; rep.layers += (int) pad.layers.size(); ++padIndex;
    }
    return rep;
}

// ================================================================================================= profiles
std::vector<std::string> builtinProfileIds() { std::vector<std::string> v; for (auto& s : sd::builtinMidiMapIds()) v.push_back (u (s)); return v; }

bool builtinProfile (const std::string& id, Profile& out)
{
    // pad i of the default layout plays role i (ByPadOrder): the core's notes per role
    const auto def = sd::Kit::makeDefault();
    sd::MidiMap m; juce::StringArray un;
    if (! sd::builtinMidiMap (j (id), def, sd::MapAssign::ByPadOrder, m, un)) return false;
    const auto roles = sd::midiMapRoles();
    out = {}; out.name = u (m.name); out.source = "builtin:" + id;
    for (int r = 0; r < roles.size() && r < sd::kMaxPads; ++r)
        if (m.has[(size_t) r]) out.byRole[u (roles[r])] = m.notes[(size_t) r];
    return true;
}

std::map<int, std::string> padRoles (const Draft& d)
{
    std::map<int, std::string> out;
    for (auto& [key, e] : d.library())
    {
        const auto dot = key.find ('.'); if (dot == std::string::npos) continue;
        const int pad = std::atoi (key.substr (0, dot).c_str()), layer = std::atoi (key.substr (dot + 1).c_str());
        if (layer == 0 && ! e.role.empty()) out[pad] = e.role;
    }
    return out;
}

sd::Kit applyProfile (const sd::Kit& kit, const Profile& p, const std::map<int, std::string>& roles, const std::set<int>& pitchedPads,
                      ProfileReport& report, std::string& dudumapJson)
{
    sd::Kit k = kit;
    sd::MidiMap m; m.name = j (p.name);
    std::map<std::string, int> taken;
    for (int pad = 0; pad < sd::kMaxPads; ++pad)
    {
        auto& P = k.pads[(size_t) pad];
        if (! P.used) continue;
        const auto where = "pad " + std::to_string (pad + 1) + " (" + u (P.name) + ")";
        if (pitchedPads.count (pad)) { report.pitchedKept.push_back ({ where, "pitched", "a pitched key keeps its note" }); continue; }
        std::string role;
        if (auto it = roles.find (pad); it != roles.end()) role = it->second;
        if (role.empty())
        {   // labelled fallback: the pad's name names a role (longest match)
            const auto n = normRole (u (P.name));
            for (auto& [r, notes] : p.byRole) if (n.find (normRole (r)) != std::string::npos && r.size() > role.size()) role = r;
            if (! role.empty()) report.byNameFallback.push_back ({ where, "by_name", "no role: matched by its name to '" + role + "'" });
        }
        const auto b = role.empty() ? p.byRole.end() : p.byRole.find (role);
        if (b == p.byRole.end()) { report.unassigned.push_back ({ where, "unassigned", role.empty() ? "no role" : "'" + role + "' is not in " + p.name }); continue; }
        if (auto t = taken.find (role); t != taken.end())
        { report.conflicts.push_back ({ where, "conflict", "'" + role + "' is already bound to pad " + std::to_string (t->second + 1) + ": unchanged (choose one)" }); continue; }
        taken[role] = pad;
        m.has[(size_t) pad] = true; m.notes[(size_t) pad] = b->second;
        if (b->second.empty()) report.unassigned.push_back ({ where, "unassigned", "'" + role + "' has no note in " + p.name });
    }
    sd::applyMidiMap (k, m);                                             // the core's own application: notes only
    dudumapJson = u (sd::midiMapToJson (m));
    return k;
}

bool saveProfile (store::UserData& ud, const Profile& p, const std::string& dudumapJson, std::string& error)
{
    if (p.name.empty() || p.name.size() > 256) { error = "name must be 1..256 bytes"; return false; }
    auto* o = new juce::DynamicObject();
    for (auto& [r, notes] : p.byRole)
    {
        juce::Array<juce::var> a;
        for (auto& n : notes) { auto* x = new juce::DynamicObject(); x->setProperty ("note", n.note); x->setProperty ("channel", n.channel); a.add (juce::var (x)); }
        o->setProperty (j (r), a);
    }
    const auto bindings = u (juce::JSON::toString (juce::var (o), true));
    if (bindings.size() > kMaxPadJson || dudumapJson.size() > kMaxPadJson) { error = "profile too large"; return false; }
    if (auto r = ud.db().run ("INSERT INTO profiles (name, dudumap_json, role_bindings_json, updated_at) VALUES (?, ?, ?, ?) ON CONFLICT (name) DO UPDATE SET"
                              " dudumap_json = excluded.dudumap_json, role_bindings_json = excluded.role_bindings_json, updated_at = excluded.updated_at",
                              { p.name, dudumapJson, bindings, (std::int64_t) juce::Time::currentTimeMillis() }); ! r.ok) { error = r.message; return false; }
    return true;
}

bool loadProfile (store::UserData& ud, const std::string& name, Profile& out, std::string& error)
{
    std::vector<store::Row> rows;
    if (! ud.db().query ("SELECT role_bindings_json FROM profiles WHERE name = ?", { name }, rows).ok || rows.empty()) { error = "no such profile"; return false; }
    juce::var v;
    if (juce::JSON::parse (j (std::get<std::string> (rows[0][0])), v).failed() || ! v.isObject()) { error = "profile unreadable"; return false; }
    out = {}; out.name = name; out.source = "user";
    for (auto& kv : v.getDynamicObject()->getProperties())
    {
        std::vector<sd::NoteMap> notes;
        if (auto* a = kv.value.getArray())
            for (auto& n : *a)
            {
                const int note = (int) n.getProperty ("note", -1), ch = (int) n.getProperty ("channel", 0);
                if (note < 0 || note > 127 || ch < 0 || ch > 16) { error = "profile: invalid note"; return false; }   // untrusted (backups)
                notes.push_back ({ note, ch });
            }
        out.byRole[u (kv.name.toString())] = notes;
    }
    return true;
}
} // namespace sld::kit
