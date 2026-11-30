#include "sd/Kit.h"
#include "sd/Sha256.h"
#include "sd/Dsp.h"
#include "sd/Presets.h"
#include <cstring>

namespace sd
{
namespace
{
using juce::var;
using juce::String;

// Reads known keys from an object and collects the rest into "extra" so they survive a load/save round trip.
struct Reader
{
    const juce::DynamicObject* obj = nullptr;
    juce::StringArray known;
    explicit Reader (const var& v) : obj (v.getDynamicObject()) {}
    bool has (const char* k) const { return obj != nullptr && obj->hasProperty (k); }
    var get (const char* k) { known.add (k); return obj != nullptr ? obj->getProperty (k) : var(); }
    double num (const char* k, double def) { auto x = get (k); return (x.isDouble() || x.isInt() || x.isInt64()) ? (double) x : def; }
    int integer (const char* k, int def) { auto x = get (k); return (x.isDouble() || x.isInt() || x.isInt64()) ? (int) x : def; }
    juce::int64 int64 (const char* k, juce::int64 def) { auto x = get (k); return (x.isDouble() || x.isInt() || x.isInt64()) ? (juce::int64) x : def; }
    bool boolean (const char* k, bool def) { auto x = get (k); return x.isBool() || x.isInt() ? (bool) x : def; }
    String str (const char* k, const String& def = {}) { auto x = get (k); return x.isString() ? x.toString() : def; }
    var extra() const
    {
        if (obj == nullptr) return {};
        auto* e = new juce::DynamicObject();
        for (auto& p : obj->getProperties())
            if (! known.contains (p.name.toString())) e->setProperty (p.name, p.value);
        if (e->getProperties().isEmpty()) { delete e; return {}; }
        return var (e);
    }
};

void putExtra (juce::DynamicObject& o, const var& extra)
{
    if (auto* e = extra.getDynamicObject())
        for (auto& p : e->getProperties())
            if (! o.hasProperty (p.name)) o.setProperty (p.name, p.value);
}

template <typename E> String enumName (E e, std::initializer_list<const char*> names) { int i = (int) e; int k = 0; for (auto* n : names) { if (k++ == i) return n; } return *names.begin(); }
template <typename E> E enumFrom (const String& s, std::initializer_list<const char*> names, E def)
{
    int k = 0; for (auto* n : names) { if (s == n) return (E) k; ++k; }
    return def;
}
const std::initializer_list<const char*> kPlayModes { "oneShot", "gate" };
const std::initializer_list<const char*> kLayerModes { "velocity", "roundRobin", "random", "stack", "probability" };
const std::initializer_list<const char*> kFilterTypes { "off", "lp", "hp" };

var slotsToVar (const std::vector<Slot>& slots)
{
    juce::Array<var> a;
    for (auto& sl : slots)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("type", sl.type); o->setProperty ("enabled", sl.enabled);
        auto* pr = new juce::DynamicObject();
        for (auto& nv : sl.params) pr->setProperty (nv.name, nv.value);
        o->setProperty ("params", var (pr));
        putExtra (*o, sl.extra);
        a.add (var (o));
    }
    return a;
}
std::vector<Slot> slotsFromVar (const var& v, LoadReport& report, const String& where)
{
    std::vector<Slot> out;
    if (auto* arr = v.getArray())
        for (auto& sv : *arr)
        {
            if ((int) out.size() >= kMaxSlots) { report.padErrors.add (where + ": more than " + String (kMaxSlots) + " processing slots – extra ignored"); break; }
            Reader r (sv); Slot sl;
            sl.type = r.str ("type"); sl.enabled = r.boolean ("enabled", true);
            if (auto* po = r.get ("params").getDynamicObject())
                for (auto& nv : po->getProperties())
                    if (nv.value.isDouble() || nv.value.isInt() || nv.value.isInt64() || nv.value.isBool()) sl.params.set (nv.name, (double) nv.value);
            sl.extra = r.extra();
            if (sl.type.isEmpty()) { report.padErrors.add (where + ": processing slot without type ignored"); continue; }
            out.push_back (std::move (sl));
        }
    return out;
}
const std::initializer_list<const char*> kRandomModes { "reproducible", "reproducibleNoRepeat", "free" };

var sampleToVar (const SampleRef& s, const juce::File& kitDir)
{
    auto* o = new juce::DynamicObject();
    o->setProperty ("path", s.absPath);
    String rel = s.relPath;
    if (kitDir != juce::File() && s.absPath.isNotEmpty())
    {
        juce::File f (s.absPath);
        if (f.isAChildOf (kitDir) || f.getParentDirectory() == kitDir) rel = f.getRelativePathFrom (kitDir).replaceCharacter ('\\', '/');
    }
    if (rel.isNotEmpty()) o->setProperty ("rel", rel);
    o->setProperty ("fileHash", s.fileHash);
    o->setProperty ("pcm", s.pcmDigest);
    if (s.identityPending && s.pcmDigest.isEmpty()) o->setProperty ("identity", "pending");   // GPT-V011-02: no verified identity
    o->setProperty ("frames", s.frames);
    o->setProperty ("rate", s.rate);
    o->setProperty ("channels", s.channels);
    if (s.originArchive.isNotEmpty())
    {
        auto* og = new juce::DynamicObject(); og->setProperty ("archive", s.originArchive); og->setProperty ("entry", s.originEntry);
        o->setProperty ("origin", var (og));
    }
    return var (o);
}

SampleRef sampleFromVar (const var& v)
{
    Reader r (v); SampleRef s;
    s.absPath = r.str ("path"); s.relPath = r.str ("rel"); s.fileHash = r.str ("fileHash"); s.pcmDigest = r.str ("pcm");
    s.identityPending = s.pcmDigest.isEmpty() && r.str ("identity") == "pending";
    s.frames = r.int64 ("frames", 0); s.rate = r.num ("rate", 0); s.channels = r.integer ("channels", 0);
    const var og = v.getProperty ("origin", {});
    if (og.isObject()) { s.originArchive = og.getProperty ("archive", "").toString(); s.originEntry = og.getProperty ("entry", "").toString(); }
    return s;
}
} // namespace

Kit Kit::makeDefault()
{
    Kit k;
    for (int i = 0; i < 32; ++i)
    {
        auto& p = k.pads[(size_t) i];
        p.used = true;
        p.name = "Pad " + String (i + 1);
        p.notes.push_back ({ 36 + i, 0 });
    }
    return k;
}

var kitToVar (const Kit& kit, const juce::File& kitDir)
{
    auto* root = new juce::DynamicObject();
    root->setProperty ("format", "dudu.kit");
    root->setProperty ("schemaVersion", kSchemaVersion);
    root->setProperty ("name", kit.name);
    root->setProperty ("layout", kit.layout);
    root->setProperty ("masterDb", kit.masterDb);
    root->setProperty ("maxVoices", kit.maxVoices);
    root->setProperty ("quality", kit.quality == Quality::High ? "high" : "draft");
    root->setProperty ("rrResetNote", kit.rrResetNote);
    juce::Array<var> pads;
    for (int i = 0; i < kMaxPads; ++i)
    {
        const auto& p = kit.pads[(size_t) i];
        if (! p.used) continue;
        auto* o = new juce::DynamicObject();
        o->setProperty ("index", i);
        o->setProperty ("name", p.name);
        o->setProperty ("colour", String::toHexString ((juce::int64) p.colour));
        o->setProperty ("playMode", enumName (p.playMode, kPlayModes));
        o->setProperty ("layerMode", enumName (p.layerMode, kLayerModes));
        o->setProperty ("randomMode", enumName (p.randomMode, kRandomModes));
        o->setProperty ("levelDb", p.levelDb); o->setProperty ("pan", p.pan);
        o->setProperty ("tuneSemis", p.tuneSemis); o->setProperty ("tuneCents", p.tuneCents); o->setProperty ("velSens", p.velSens);
        auto* env = new juce::DynamicObject();
        env->setProperty ("attackMs", p.env.attackMs); env->setProperty ("holdMs", p.env.holdMs); env->setProperty ("decayMs", p.env.decayMs);
        env->setProperty ("sustain", p.env.sustain); env->setProperty ("releaseMs", p.env.releaseMs);
        o->setProperty ("env", var (env));
        o->setProperty ("chokeGroup", p.chokeGroup); o->setProperty ("polyLimit", p.polyLimit); o->setProperty ("output", p.output);
        o->setProperty ("bus", p.bus);
        if (p.filter.type != FilterType::Off || p.filter.cutoffHz != 20000.0 || p.filter.resonance != 0.0)
        {
            auto* fo = new juce::DynamicObject();
            fo->setProperty ("type", enumName (p.filter.type, kFilterTypes)); fo->setProperty ("cutoffHz", p.filter.cutoffHz); fo->setProperty ("resonance", p.filter.resonance);
            o->setProperty ("filter", var (fo));
        }
        if (p.pitchEnv.amountSemis != 0.0)
        {
            auto* po = new juce::DynamicObject();
            po->setProperty ("amountSemis", p.pitchEnv.amountSemis); po->setProperty ("attackMs", p.pitchEnv.attackMs); po->setProperty ("decayMs", p.pitchEnv.decayMs);
            o->setProperty ("pitchEnv", var (po));
        }
        if (! p.fx.empty()) o->setProperty ("fx", slotsToVar (p.fx));
        o->setProperty ("mute", p.mute); o->setProperty ("solo", p.solo);
        juce::Array<var> notes;
        for (auto& n : p.notes) { auto* no = new juce::DynamicObject(); no->setProperty ("note", n.note); no->setProperty ("channel", n.channel); notes.add (var (no)); }
        o->setProperty ("notes", notes);
        juce::Array<var> layers;
        for (auto& l : p.layers)
        {
            auto* lo = new juce::DynamicObject();
            lo->setProperty ("sample", sampleToVar (l.sample, kitDir));
            lo->setProperty ("start", l.start); lo->setProperty ("end", l.end);
            lo->setProperty ("fadeInMs", l.fadeInMs); lo->setProperty ("fadeOutMs", l.fadeOutMs); lo->setProperty ("reverse", l.reverse);
            lo->setProperty ("gainDb", l.gainDb); lo->setProperty ("tuneSemis", l.tuneSemis);
            lo->setProperty ("velLo", l.velLo); lo->setProperty ("velHi", l.velHi);
            if (l.velFadeLo != 0 || l.velFadeHi != 0) { lo->setProperty ("velFadeLo", l.velFadeLo); lo->setProperty ("velFadeHi", l.velFadeHi); }
            if (l.probability != 1.0) lo->setProperty ("probability", l.probability);
            putExtra (*lo, l.extra);
            layers.add (var (lo));
        }
        o->setProperty ("layers", layers);
        putExtra (*o, p.extra);
        pads.add (var (o));
    }
    root->setProperty ("pads", pads);
    juce::Array<var> buses;
    for (int b = 0; b < kMaxBuses; ++b)
    {
        const auto& bu = kit.buses[(size_t) b];
        if (! bu.used) continue;
        auto* o = new juce::DynamicObject();
        o->setProperty ("index", b); o->setProperty ("name", bu.name); o->setProperty ("colour", String::toHexString ((juce::int64) bu.colour));
        o->setProperty ("output", bu.output); o->setProperty ("levelDb", bu.levelDb); o->setProperty ("pan", bu.pan);
        o->setProperty ("mute", bu.mute); o->setProperty ("solo", bu.solo);
        if (! bu.fx.empty()) o->setProperty ("fx", slotsToVar (bu.fx));
        putExtra (*o, bu.extra);
        buses.add (var (o));
    }
    if (! buses.isEmpty()) root->setProperty ("buses", buses);
    if (! kit.masterFx.empty()) root->setProperty ("masterFx", slotsToVar (kit.masterFx));
    juce::Array<var> macros;
    for (int m = 0; m < kNumMacros; ++m)
    {
        const auto& mc = kit.macros[(size_t) m];
        if (mc.name.isEmpty() && mc.targets.empty() && mc.value == 0.0) continue;
        auto* o = new juce::DynamicObject();
        o->setProperty ("index", m); o->setProperty ("name", mc.name);
        if (mc.value != 0.0) o->setProperty ("value", mc.value);
        juce::Array<var> ts;
        for (auto& t : mc.targets) { auto* to = new juce::DynamicObject(); to->setProperty ("path", t.path); to->setProperty ("min", t.min); to->setProperty ("max", t.max); ts.add (var (to)); }
        o->setProperty ("targets", ts);
        macros.add (var (o));
    }
    if (! macros.isEmpty()) root->setProperty ("macros", macros);
    if (kit.highQualityRender) root->setProperty ("highQualityRender", true);
    if (! kit.library.isVoid()) root->setProperty ("library", kit.library);
    putExtra (*root, kit.unknown);
    return var (root);
}

juce::var migrateToCurrent (const juce::var& v, LoadReport& report)
{
    auto* o = v.getDynamicObject();
    if (o == nullptr) { report.ok = false; report.fatal = "not a JSON object"; return {}; }
    int ver = o->hasProperty ("schemaVersion") ? (int) o->getProperty ("schemaVersion") : 0;
    var cur = v;
    // Migration chain. Each step is a pure function v(n) -> v(n+1) with a stored fixture (tests/data/fixtures).
    // v0 = M0 prototype layout {"pads":[{"index","file","note"}]} – kept so the mechanism is exercised from day one.
    if (ver == 0)
    {
        auto* n = new juce::DynamicObject();
        n->setProperty ("format", "dudu.kit"); n->setProperty ("schemaVersion", 1);
        n->setProperty ("name", o->getProperty ("name").toString().isNotEmpty() ? o->getProperty ("name") : var ("Migrated kit"));
        juce::Array<var> pads;
        if (auto* arr = o->getProperty ("pads").getArray())
            for (auto& pv : *arr)
            {
                auto* po = new juce::DynamicObject();
                po->setProperty ("index", pv.getProperty ("index", 0));
                po->setProperty ("name", pv.getProperty ("name", ""));
                juce::Array<var> notes; auto* no = new juce::DynamicObject(); no->setProperty ("note", pv.getProperty ("note", 36)); no->setProperty ("channel", 0); notes.add (var (no));
                po->setProperty ("notes", notes);
                juce::Array<var> layers;
                if (pv.getProperty ("file", "").toString().isNotEmpty())
                {
                    auto* lo = new juce::DynamicObject(); auto* so = new juce::DynamicObject();
                    so->setProperty ("path", pv.getProperty ("file", "")); lo->setProperty ("sample", var (so)); layers.add (var (lo));
                }
                po->setProperty ("layers", layers);
                pads.add (var (po));
            }
        n->setProperty ("pads", pads);
        cur = var (n); ver = 1;
    }
    if (ver == 1)
    {   // v1 -> v2: every v2 field is optional with a "no effect" default; only the version changes (fixture:
        // tests/data/fixtures/kit_v1.json -> kit_v1_migrated.json)
        if (cur.getDynamicObject() != nullptr)
        {
            auto* n = cur.getDynamicObject()->clone().release();
            n->setProperty ("schemaVersion", 2);
            cur = var (n);
        }
        ver = 2;
    }
    if (ver > kSchemaVersion)
    {
        report.readOnlyNewerSchema = true;   // loaded best-effort; the UI must not overwrite the file
        report.padErrors.add ("kit was written by a newer version (schema " + String (ver) + "); opened read-only");
    }
    return cur;
}

Kit kitFromVar (const juce::var& in, LoadReport& report)
{
    Kit kit;
    auto v = migrateToCurrent (in, report);
    if (! report.ok) return kit;
    Reader r (v);
    r.get ("format"); r.get ("schemaVersion");
    kit.name = r.str ("name", "Untitled kit");
    kit.layout = juce::jlimit (16, 64, r.integer ("layout", 32));
    if (kit.layout != 16 && kit.layout != 32 && kit.layout != 64) kit.layout = 32;
    kit.masterDb = juce::jlimit (-60.0, 12.0, r.num ("masterDb", 0));
    kit.maxVoices = juce::jlimit (8, 128, r.integer ("maxVoices", 64));
    kit.quality = r.str ("quality", "high") == "draft" ? Quality::Draft : Quality::High;
    kit.rrResetNote = juce::jlimit (-1, 127, r.integer ("rrResetNote", -1));
    kit.library = r.get ("library");
    kit.highQualityRender = r.boolean ("highQualityRender", false);
    if (auto* ba = r.get ("buses").getArray())
        for (auto& bv : *ba)
        {
            Reader br (bv);
            const int b = br.integer ("index", -1);
            if (b < 0 || b >= kMaxBuses) { report.padErrors.add ("bus entry with invalid index " + String (b) + " skipped"); continue; }
            auto& bu = kit.buses[(size_t) b];
            if (bu.used) { report.padErrors.add ("bus " + String (b + 1) + ": duplicate entry ignored"); continue; }
            bu.used = true; bu.name = br.str ("name", "Bus " + String (b + 1));
            bu.colour = (juce::uint32) br.str ("colour", "ff5d8fd6").getHexValue64();
            bu.output = juce::jlimit (0, kNumAux, br.integer ("output", 0));
            bu.levelDb = juce::jlimit (-96.0, 12.0, br.num ("levelDb", 0)); bu.pan = juce::jlimit (-1.0, 1.0, br.num ("pan", 0));
            bu.mute = br.boolean ("mute", false); bu.solo = br.boolean ("solo", false);
            bu.fx = slotsFromVar (br.get ("fx"), report, "bus " + String (b + 1));
            bu.extra = br.extra();
        }
    kit.masterFx = slotsFromVar (r.get ("masterFx"), report, "master");
    if (auto* ma = r.get ("macros").getArray())
        for (auto& mv : *ma)
        {
            Reader mr (mv);
            const int m = mr.integer ("index", -1);
            if (m < 0 || m >= kNumMacros) { report.padErrors.add ("macro entry with invalid index " + String (m) + " skipped"); continue; }
            auto& mc = kit.macros[(size_t) m];
            mc.name = mr.str ("name");
            mc.value = juce::jlimit (0.0, 1.0, (double) mv.getProperty ("value", 0.0));
            if (auto* ta = mr.get ("targets").getArray())
                for (auto& tv : *ta) mc.targets.push_back ({ tv.getProperty ("path", "").toString(), (double) tv.getProperty ("min", 0.0), (double) tv.getProperty ("max", 1.0) });
        }
    auto padsVar = r.get ("pads");
    kit.unknown = r.extra();
    if (auto* arr = padsVar.getArray())
    {
        for (auto& pv : *arr)
        {
            Reader pr (pv);
            const int idx = pr.integer ("index", -1);
            if (idx < 0 || idx >= kMaxPads) { report.padErrors.add ("pad entry with invalid index " + String (idx) + " skipped"); continue; }
            auto& p = kit.pads[(size_t) idx];
            if (p.used) { report.padErrors.add ("pad " + String (idx + 1) + ": duplicate entry ignored"); continue; }
            p.used = true;
            p.name = pr.str ("name", "Pad " + String (idx + 1));
            p.colour = (juce::uint32) pr.str ("colour", "ff6e7f8d").getHexValue64();
            p.playMode = enumFrom (pr.str ("playMode"), kPlayModes, PlayMode::OneShot);
            p.layerMode = enumFrom (pr.str ("layerMode"), kLayerModes, LayerMode::Velocity);
            p.randomMode = enumFrom (pr.str ("randomMode"), kRandomModes, RandomMode::Reproducible);
            p.levelDb = juce::jlimit (-96.0, 12.0, pr.num ("levelDb", 0)); p.pan = juce::jlimit (-1.0, 1.0, pr.num ("pan", 0));
            p.tuneSemis = juce::jlimit (-48.0, 48.0, pr.num ("tuneSemis", 0)); p.tuneCents = juce::jlimit (-100.0, 100.0, pr.num ("tuneCents", 0));
            p.velSens = juce::jlimit (0.0, 1.0, pr.num ("velSens", 1.0));
            Reader er (pr.get ("env"));
            p.env.attackMs = juce::jlimit (0.0, 10000.0, er.num ("attackMs", 0)); p.env.holdMs = juce::jlimit (0.0, 10000.0, er.num ("holdMs", 0));
            p.env.decayMs = juce::jlimit (0.0, 30000.0, er.num ("decayMs", 0)); p.env.sustain = juce::jlimit (0.0, 1.0, er.num ("sustain", 1.0));
            p.env.releaseMs = juce::jlimit (0.0, 30000.0, er.num ("releaseMs", 30));
            p.chokeGroup = juce::jlimit (0, 16, pr.integer ("chokeGroup", 0));
            p.polyLimit = juce::jlimit (1, 16, pr.integer ("polyLimit", 4));
            p.output = juce::jlimit (0, kNumAux, pr.integer ("output", 0));
            p.bus = juce::jlimit (-1, kMaxBuses - 1, pr.integer ("bus", -1));
            { Reader fr (pr.get ("filter")); p.filter.type = enumFrom (fr.str ("type", "off"), kFilterTypes, FilterType::Off);
              p.filter.cutoffHz = juce::jlimit (20.0, 20000.0, fr.num ("cutoffHz", 20000.0)); p.filter.resonance = juce::jlimit (0.0, 1.0, fr.num ("resonance", 0.0)); }
            { Reader er2 (pr.get ("pitchEnv")); p.pitchEnv.amountSemis = juce::jlimit (-48.0, 48.0, er2.num ("amountSemis", 0.0));
              p.pitchEnv.attackMs = juce::jlimit (0.0, 10000.0, er2.num ("attackMs", 0.0)); p.pitchEnv.decayMs = juce::jlimit (0.0, 30000.0, er2.num ("decayMs", 0.0)); }
            p.fx = slotsFromVar (pr.get ("fx"), report, "pad " + String (idx + 1));
            p.mute = pr.boolean ("mute", false); p.solo = pr.boolean ("solo", false);
            if (auto* na = pr.get ("notes").getArray())
                for (auto& nv : *na)
                {
                    const int note = (int) nv.getProperty ("note", -1), ch = (int) nv.getProperty ("channel", 0);
                    if (note < 0 || note > 127 || ch < 0 || ch > 16) { report.padErrors.add ("pad " + String (idx + 1) + ": invalid note map entry ignored"); continue; }
                    p.notes.push_back ({ note, ch });
                }
            if (auto* la = pr.get ("layers").getArray())
            {
                int li = 0;
                for (auto& lv : *la)
                {
                    ++li;
                    if ((int) p.layers.size() >= kMaxLayers) { report.padErrors.add ("pad " + String (idx + 1) + ": more than " + String (kMaxLayers) + " layers – extra ignored"); break; }
                    Reader lr (lv); Layer l;
                    l.sample = sampleFromVar (lr.get ("sample"));
                    if (l.sample.absPath.isEmpty() && l.sample.relPath.isEmpty()) { report.padErrors.add ("pad " + String (idx + 1) + " layer " + String (li) + ": no sample path – skipped"); continue; }
                    l.start = juce::jmax<juce::int64> (0, lr.int64 ("start", 0)); l.end = lr.int64 ("end", -1);
                    if (l.end >= 0 && l.end <= l.start) { report.padErrors.add ("pad " + String (idx + 1) + " layer " + String (li) + ": end <= start – reset to full sample"); l.start = 0; l.end = -1; }
                    l.fadeInMs = juce::jlimit (0.0, 10000.0, lr.num ("fadeInMs", 0)); l.fadeOutMs = juce::jlimit (0.0, 10000.0, lr.num ("fadeOutMs", 0));
                    l.reverse = lr.boolean ("reverse", false);
                    l.gainDb = juce::jlimit (-96.0, 24.0, lr.num ("gainDb", 0)); l.tuneSemis = juce::jlimit (-48.0, 48.0, lr.num ("tuneSemis", 0));
                    l.velLo = juce::jlimit (1, 127, lr.integer ("velLo", 1)); l.velHi = juce::jlimit (l.velLo, 127, lr.integer ("velHi", 127));
                    l.velFadeLo = juce::jlimit (0, 126, lr.integer ("velFadeLo", 0)); l.velFadeHi = juce::jlimit (0, 126, lr.integer ("velFadeHi", 0));
                    l.probability = juce::jlimit (0.0, 1.0, lr.num ("probability", 1.0));
                    l.extra = lr.extra();
                    p.layers.push_back (l);
                }
            }
            p.extra = pr.extra();
        }
    }
    else if (! padsVar.isVoid())
        report.padErrors.add ("\"pads\" is not a list – no pads loaded");
    sanitizeMacros (kit, &report);   // GPT-BETA-11 (after the pads: slot ranges depend on their processing)
    return kit;
}

bool macroTargetRange (const Kit& kit, const juce::String& path, double& lo, double& hi)
{
    juce::StringArray tk; tk.addTokens (path, ".", "");
    auto slotRange = [&] (const std::vector<Slot>& fx, int slot, const juce::String& name)
    {
        if (slot < 0 || slot >= (int) fx.size()) return false;
        const auto t = dsp::blockTypeFromName (fx[(size_t) slot].type.toRawUTF8());
        const int pi = dsp::paramIndex (t, name.toRawUTF8()); if (pi < 0) return false;
        lo = dsp::paramInfo (t)[pi].min; hi = dsp::paramInfo (t)[pi].max; return true;
    };
    auto isInt = [] (const juce::String& x) { return x.isNotEmpty() && x.containsOnly ("0123456789"); };
    if (tk.size() >= 3 && tk[0] == "pad" && isInt (tk[1]))
    {
        const int p = tk[1].getIntValue(); if (p < 0 || p >= kMaxPads) return false;
        if (tk.size() == 3)
        {
            if (tk[2] == "level") { lo = -96; hi = 12; return true; }
            if (tk[2] == "pan") { lo = -1; hi = 1; return true; }
            if (tk[2] == "tune") { lo = -48; hi = 48; return true; }
            if (tk[2] == "cutoff") { lo = 20; hi = 20000; return true; }
            if (tk[2] == "res") { lo = 0; hi = 1; return true; }
            return false;
        }
        return tk.size() == 5 && tk[2] == "fx" && isInt (tk[3]) && slotRange (kit.pads[(size_t) p].fx, tk[3].getIntValue(), tk[4]);
    }
    if (tk.size() >= 3 && tk[0] == "bus" && isInt (tk[1]))
    {
        const int b = tk[1].getIntValue(); if (b < 0 || b >= kMaxBuses) return false;
        if (tk.size() == 3)
        {
            if (tk[2] == "level") { lo = -96; hi = 12; return true; }
            if (tk[2] == "pan") { lo = -1; hi = 1; return true; }
            return false;
        }
        return tk.size() == 5 && tk[2] == "fx" && isInt (tk[3]) && slotRange (kit.buses[(size_t) b].fx, tk[3].getIntValue(), tk[4]);
    }
    if (tk.size() == 4 && tk[0] == "master" && tk[1] == "fx" && isInt (tk[2])) return slotRange (kit.masterFx, tk[2].getIntValue(), tk[3]);
    return false;
}

void sanitizeMacros (Kit& kit, LoadReport* report)
{
    int total = 0, dropped = 0, capped = 0, clamped = 0;
    for (auto& m : kit.macros)
    {
        std::vector<MacroTarget> keep;
        for (auto& t : m.targets)
        {
            if (! std::isfinite (t.min) || ! std::isfinite (t.max)) { ++dropped; continue; }
            if ((int) keep.size() >= kMaxMacroTargetsPerMacro || total >= kMaxMacroTargetsTotal) { ++capped; continue; }
            double lo, hi;
            if (macroTargetRange (kit, t.path, lo, hi))
            {
                const double a = juce::jlimit (lo, hi, t.min), b = juce::jlimit (lo, hi, t.max);
                if (a != t.min || b != t.max) ++clamped;
                t.min = a; t.max = b;
            }
            keep.push_back (t); ++total;
        }
        m.targets = std::move (keep);
    }
    if (report != nullptr)
    {
        if (dropped > 0) report->padErrors.add ("macro targets with non-finite ranges dropped: " + juce::String (dropped));
        if (capped > 0) report->padErrors.add ("macro targets over the limit (" + juce::String (kMaxMacroTargetsPerMacro) + " per macro, "
                                               + juce::String (kMaxMacroTargetsTotal) + " in total) dropped: " + juce::String (capped));
        if (clamped > 0) report->padErrors.add ("macro target ranges clamped to the target's range: " + juce::String (clamped));
    }
}

juce::String kitToJson (const Kit& kit, const juce::File& kitDir) { return juce::JSON::toString (kitToVar (kit, kitDir), true); }   // compact

Kit kitFromJson (const juce::String& json, LoadReport& report)
{
    var v;
    auto res = juce::JSON::parse (json, v);
    if (res.failed()) { report.ok = false; report.fatal = "JSON error: " + res.getErrorMessage(); return Kit(); }
    return kitFromVar (v, report);
}

juce::String routingManifest (const Kit& kit, const juce::String& instanceId)
{
    // DUDU-ROUTING-V1 manifest read by the REAPER companion script (spec 13 §9): one entry per aux output that something
    // feeds. Proper JSON (names may hold quotes, backslashes, non-ASCII); colour = the bus's or the first pad's colour.
    // Optional fields (beta): "sources" = pad/bus names feeding the output, for the script's preview.
    std::array<bool, kNumOutputs> used {};
    std::array<String, kNumOutputs> firstName;
    std::array<juce::uint32, kNumOutputs> colour {};
    std::array<juce::StringArray, kNumOutputs> sources;
    auto feed = [&] (int o, const String& name, juce::uint32 col)
    {
        if (o <= 0 || o >= kNumOutputs) return;
        if (! used[(size_t) o]) { used[(size_t) o] = true; firstName[(size_t) o] = name; colour[(size_t) o] = col; }
        sources[(size_t) o].addIfNotAlreadyThere (name);
    };
    for (int b = 0; b < kMaxBuses; ++b)
    {
        const auto& bu = kit.buses[(size_t) b];
        bool fed = false; for (auto& p : kit.pads) fed |= p.used && p.bus == b;
        if (bu.used && fed) feed (bu.output, bu.name.isNotEmpty() ? bu.name : "Bus " + String (b + 1), bu.colour);
    }
    for (auto& p : kit.pads)
        if (p.used && ! (p.bus >= 0 && p.bus < kMaxBuses && kit.buses[(size_t) p.bus].used))
            feed (p.output, p.name, p.colour);
    juce::Array<var> outs;
    for (int o = 1; o < kNumOutputs; ++o)
        if (used[(size_t) o])
        {
            auto* e = new juce::DynamicObject();
            e->setProperty ("ch", 1 + 2 * o);
            e->setProperty ("name", "Dudu " + String (o + 1) + " " + firstName[(size_t) o]);
            e->setProperty ("color", "#" + String::toHexString ((int) (colour[(size_t) o] & 0xffffffu)).paddedLeft ('0', 6).toLowerCase());
            juce::Array<var> src; for (auto& n : sources[(size_t) o]) src.add (n);
            e->setProperty ("sources", src);
            outs.add (var (e));
        }
    auto* root = new juce::DynamicObject();
    root->setProperty ("instance", instanceId);
    root->setProperty ("outs", outs);
    return "DUDU-ROUTING-V1" + juce::JSON::toString (var (root), true) + "DUDU-END";
}

juce::MemoryBlock encodeState (const Kit& kit, const juce::String& instanceId, const juce::var& extraState)
{
    juce::MemoryBlock out;
    juce::MemoryOutputStream os (out, false);
    os.writeString ("SAMPLERDUDU-STATE-1");
    os.writeString (routingManifest (kit, instanceId));
    os.writeString (instanceId);
    auto* wrapper = new juce::DynamicObject();
    wrapper->setProperty ("kit", kitToVar (kit, {}));
    wrapper->setProperty ("plugin", extraState);
    const auto json = juce::JSON::toString (var (wrapper), true);
    juce::MemoryBlock z;
    {
        juce::MemoryOutputStream zs (z, false);
        juce::GZIPCompressorOutputStream gz (zs, 6);
        gz.write (json.toRawUTF8(), json.getNumBytesAsUTF8());
    }
    os.writeInt64 ((juce::int64) z.getSize());
    os.write (z.getData(), z.getSize());
    Sha256 h; h.update (z.getData(), z.getSize()); const auto d = h.finish();
    os.write (d.data(), d.size());          // integrity: damaged state is rejected, never half-applied
    return out;
}

bool decodeState (const void* data, size_t size, Kit& kit, juce::String& instanceId, juce::var& extraState, LoadReport& report)
{
    juce::MemoryInputStream is (data, size, false);
    if (is.readString() != "SAMPLERDUDU-STATE-1") { report.ok = false; report.fatal = "unknown state format"; return false; }
    is.readString();                    // manifest (for the script only)
    instanceId = is.readString();
    const auto n = is.readInt64();
    if (n <= 0 || n > (juce::int64) is.getNumBytesRemaining()) { report.ok = false; report.fatal = "state truncated"; return false; }
    juce::MemoryBlock z ((size_t) n);
    is.read (z.getData(), (int) n);
    std::array<uint8_t, 32> stored {};
    if (is.read (stored.data(), 32) != 32) { report.ok = false; report.fatal = "state truncated"; return false; }
    { Sha256 h; h.update (z.getData(), z.getSize()); if (h.finish() != stored) { report.ok = false; report.fatal = "state checksum mismatch"; return false; } }
    juce::MemoryInputStream zs (z, false);
    juce::GZIPDecompressorInputStream gz (zs);
    const auto json = gz.readEntireStreamAsString();
    var v;
    if (juce::JSON::parse (json, v).failed()) { report.ok = false; report.fatal = "state JSON damaged"; return false; }
    kit = kitFromVar (v.getProperty ("kit", {}), report);
    extraState = v.getProperty ("plugin", {});
    return report.ok;
}

bool saveKitFile (const Kit& kit, const juce::File& file, juce::String& error)
{
    const auto json = juce::JSON::toString (kitToVar (kit, file.getParentDirectory()), false);
    return writeTextFileVerified (file, json, error, file.withFileExtension (file.getFileExtension().substring (1) + ".bak"));
}

bool writeTextFileVerified (const juce::File& target, const juce::String& text, juce::String& error, const juce::File& backup)
{
    std::string bytes; { const std::string raw = text.toStdString(); bytes.reserve (raw.size());   // CRLF -> LF in one pass (String::replace is quadratic)
      for (size_t i = 0; i < raw.size(); ++i) if (! (raw[i] == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n')) bytes.push_back (raw[i]); }
    juce::TemporaryFile tmp (target);
    {
        juce::FileOutputStream os (tmp.getFile());
        if (os.failedToOpen()) { error = "could not write temporary file: " + os.getStatus().getErrorMessage(); return false; }
        os.setPosition (0); os.truncate();
        const bool wrote = bytes.empty() || os.write (bytes.data(), bytes.size());
        os.flush();
        if (! wrote || os.getStatus().failed()) { error = "could not write " + target.getFileName() + ": " + os.getStatus().getErrorMessage() + " (disk full?)"; return false; }
    }
    juce::MemoryBlock back;
    if (! tmp.getFile().loadFileAsData (back) || back.getSize() != bytes.size() || (bytes.size() > 0 && std::memcmp (back.getData(), bytes.data(), bytes.size()) != 0))
    { error = "the written copy of " + target.getFileName() + " is incomplete (disk full?) - the existing file was kept"; return false; }
    if (backup != juce::File() && target.existsAsFile())
    {   // GPT-V021-07: no new version without a good copy of the previous one
        juce::String be;
        if (! copyFileVerified (target, backup, be)) { error = "the previous version could not be backed up (" + be + ") - nothing was changed"; return false; }
    }
    if (! tmp.overwriteTargetFileWithTemporary()) { error = "could not replace " + target.getFullPathName(); return false; }
    return true;
}

namespace
{
bool copyToVerifiedTemp (const juce::File& src, juce::TemporaryFile& tmp, juce::String& error)
{
    if (! src.existsAsFile()) { error = src.getFileName() + " does not exist"; return false; }
    const auto want = fileSha256 (src);
    if (want.isEmpty()) { error = "cannot read " + src.getFileName(); return false; }
    if (! src.copyFileTo (tmp.getFile()) || tmp.getFile().getSize() != src.getSize() || fileSha256 (tmp.getFile()) != want)
    { error = "the copy of " + src.getFileName() + " is incomplete (disk full?)"; return false; }
    return true;
}
} // namespace

bool copyFileVerified (const juce::File& src, const juce::File& dst, juce::String& error)
{
    juce::TemporaryFile tmp (dst);
    if (! copyToVerifiedTemp (src, tmp, error)) return false;
    if (! tmp.overwriteTargetFileWithTemporary()) { error = "could not replace " + dst.getFullPathName(); return false; }
    return true;
}

bool copyFileVerifiedNoReplace (const juce::File& src, const juce::File& dst, juce::String& error)
{
    juce::TemporaryFile tmp (dst);
    if (! copyToVerifiedTemp (src, tmp, error)) return false;
    if (! moveFileNoReplace (tmp.getFile(), dst)) { error = dst.exists() ? dst.getFileName() + " exists" : "could not create " + dst.getFullPathName(); return false; }
    return true;
}

bool loadKitFile (const juce::File& file, Kit& kit, LoadReport& report)
{
    if (! file.existsAsFile()) { report.ok = false; report.fatal = "file not found"; return false; }
    kit = kitFromJson (file.loadFileAsString(), report);
    // resolve relative paths against the kit folder (absolute path is tried first by the resolver)
    return report.ok;
}
} // namespace sd
