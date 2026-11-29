#include "sd/Kit.h"
#include "sd/Sha256.h"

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
const std::initializer_list<const char*> kLayerModes { "velocity", "roundRobin", "random" };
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
    return var (o);
}

SampleRef sampleFromVar (const var& v)
{
    Reader r (v); SampleRef s;
    s.absPath = r.str ("path"); s.relPath = r.str ("rel"); s.fileHash = r.str ("fileHash"); s.pcmDigest = r.str ("pcm");
    s.identityPending = s.pcmDigest.isEmpty() && r.str ("identity") == "pending";
    s.frames = r.int64 ("frames", 0); s.rate = r.num ("rate", 0); s.channels = r.integer ("channels", 0);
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
            putExtra (*lo, l.extra);
            layers.add (var (lo));
        }
        o->setProperty ("layers", layers);
        putExtra (*o, p.extra);
        pads.add (var (o));
    }
    root->setProperty ("pads", pads);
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
                    l.extra = lr.extra();
                    p.layers.push_back (l);
                }
            }
            p.extra = pr.extra();
        }
    }
    else if (! padsVar.isVoid())
        report.padErrors.add ("\"pads\" is not a list – no pads loaded");
    return kit;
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
    // DUDU-ROUTING-V1 manifest read by the REAPER companion script (spec 13 §9). Only outputs actually used by a pad.
    static const char* cols[] = { "#e4572e", "#29a3d1", "#9bc53d", "#f2b134", "#b07cc6", "#5bc0be", "#ff7aa2", "#c0c0c0" };
    std::array<bool, kNumOutputs> used {};
    std::array<String, kNumOutputs> firstName;
    for (auto& p : kit.pads)
        if (p.used && p.output > 0 && ! used[(size_t) p.output]) { used[(size_t) p.output] = true; firstName[(size_t) p.output] = p.name; }
    String m = "DUDU-ROUTING-V1{\"instance\":\"" + instanceId + "\",\"outs\":[";
    bool first = true;
    for (int o = 1; o < kNumOutputs; ++o)
        if (used[(size_t) o])
        {
            m << (first ? "" : ",") << "{\"ch\":" << (1 + 2 * o) << ",\"name\":\"" << ("Dudu " + String (o) + " " + firstName[(size_t) o]).replace ("\"", "'") << "\",\"color\":\"" << cols[(o - 1) % 8] << "\"}";
            first = false;
        }
    m << "]}DUDU-END";
    return m;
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
    juce::TemporaryFile tmp (file);
    if (! tmp.getFile().replaceWithText (json, false, false, "\n")) { error = "could not write temporary file"; return false; }
    if (file.existsAsFile()) file.copyFileTo (file.withFileExtension (file.getFileExtension().substring (1) + ".bak"));
    if (! tmp.overwriteTargetFileWithTemporary()) { error = "could not replace " + file.getFullPathName(); return false; }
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
