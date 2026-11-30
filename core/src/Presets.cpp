#include "sd/Presets.h"
#if JUCE_WINDOWS
extern "C" __declspec (dllimport) int __stdcall MoveFileExW (const wchar_t*, const wchar_t*, unsigned long);
#else
 #include <unistd.h>
 #include <cstdio>
#endif
#include "sd/Sha256.h"
#include <set>
#include <map>
#include <algorithm>
#include <cstring>

namespace sd
{
using juce::var;
using juce::String;

namespace
{
// GPT-V021-05/06: another instance may create the same folder at the same moment - that is success, not an error
bool ensureDirectory (const juce::File& d) { return d.createDirectory().wasOk() || d.isDirectory(); }
#include "MidiMapsBuiltin.inc"

constexpr int kRoleCount = (int) (sizeof (kMapRoles) / sizeof (kMapRoles[0]));

var obj() { return var (new juce::DynamicObject()); }

// A one-pad kit is the carrier for every pad-level format: same serialiser, same migrations, same validation.
var padVarVia (const Pad& pad, const juce::File& relDir)
{
    Kit k; k.pads[0] = pad; k.pads[0].used = true;
    const var kv = kitToVar (k, relDir);
    if (auto* a = kv.getProperty ("pads", {}).getArray()) if (! a->isEmpty()) return (*a)[0];
    return {};
}

bool padFromVarVia (const var& padObj, int schemaVersion, Pad& out, LoadReport& report)
{
    if (! padObj.isObject()) { report.ok = false; report.fatal = "no pad object"; return false; }
    auto* p = new juce::DynamicObject (*padObj.getDynamicObject());
    p->setProperty ("index", 0);
    auto* root = new juce::DynamicObject();
    root->setProperty ("format", "dudu.kit");
    root->setProperty ("schemaVersion", schemaVersion);
    juce::Array<var> pads; pads.add (var (p));
    root->setProperty ("pads", pads);
    Kit k = kitFromVar (var (root), report);
    if (! report.ok) return false;
    if (! k.pads[0].used) { report.ok = false; report.fatal = "pad could not be read"; return false; }
    out = k.pads[0];
    return true;
}

// relative paths in a preset are relative to the preset file: make them absolute so the pad works in any kit
void absolutise (Pad& p, const juce::File& dir)
{
    if (dir == juce::File()) return;
    for (auto& l : p.layers)
        if (l.sample.relPath.isNotEmpty())
        {
            const auto f = dir.getChildFile (l.sample.relPath);
            if (l.sample.absPath.isEmpty() || (! juce::File (l.sample.absPath).existsAsFile() && f.existsAsFile())) l.sample.absPath = f.getFullPathName();
            l.sample.relPath = {};
        }
}

bool parseDoc (const String& json, const char* format, var& doc, LoadReport& report)
{
    doc = juce::JSON::parse (json);
    if (! doc.isObject()) { report.ok = false; report.fatal = "not a JSON document"; return false; }
    if (doc.getProperty ("format", "").toString() != format) { report.ok = false; report.fatal = String ("not a ") + format + " document"; return false; }
    const int v = (int) doc.getProperty ("schemaVersion", 1);
    if (v > kSchemaVersion) report.readOnlyNewerSchema = true;
    return true;
}

bool atomicWrite (const juce::File& f, const String& text, String& error)
{
    if (! ensureDirectory (f.getParentDirectory())) { error = "cannot create " + f.getParentDirectory().getFullPathName(); return false; }
    return writeTextFileVerified (f, text, error);   // CLAUDE-V021-02
}

String safeFileName (String s)
{
    s = juce::File::createLegalFileName (s.trim());
    if (s.isEmpty() || s == "." || s == "..") s = "sample";
    return s;
}

// ---- CRC-32 (ZIP)
juce::uint32 crcTable[256];
bool crcInit = [] { for (juce::uint32 i = 0; i < 256; ++i) { juce::uint32 c = i; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; crcTable[i] = c; } return true; }();
juce::uint32 crcUpdate (juce::uint32 c, const void* data, size_t n)
{
    auto* p = static_cast<const juce::uint8*> (data); c = ~c;
    for (size_t i = 0; i < n; ++i) c = crcTable[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return ~c;
}
void le16 (juce::OutputStream& o, int v) { o.writeByte ((char) (v & 0xff)); o.writeByte ((char) ((v >> 8) & 0xff)); }
void le32 (juce::OutputStream& o, juce::uint32 v) { for (int i = 0; i < 4; ++i) o.writeByte ((char) ((v >> (8 * i)) & 0xff)); }
juce::uint32 rd32 (const juce::uint8* p) { return (juce::uint32) p[0] | ((juce::uint32) p[1] << 8) | ((juce::uint32) p[2] << 16) | ((juce::uint32) p[3] << 24); }
int rd16 (const juce::uint8* p) { return (int) p[0] | ((int) p[1] << 8); }

bool reservedWindowsName (const String& component)
{
    auto base = component.upToFirstOccurrenceOf (".", false, false).trimEnd().toUpperCase();
    static const char* fixed[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    for (auto* f : fixed) if (base == f) return true;
    if (base.length() == 4 && (base.startsWith ("COM") || base.startsWith ("LPT")) && (juce::CharacterFunctions::isDigit (base[3]) || base[3] == 0xb9 || base[3] == 0xb2 || base[3] == 0xb3)) return true;
    return false;
}

String nameProblem (const String& n)
{
    if (n.isEmpty()) return "empty name";
    if (n.containsChar ('\\')) return "backslash in name";
    if (n.startsWithChar ('/')) return "absolute path";
    if (n.length() >= 2 && n[1] == ':') return "drive-letter path";
    for (auto c : n) if (c < 32 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return "illegal character in name";
    juce::StringArray parts; parts.addTokens (n.trimCharactersAtEnd ("/"), "/", "");
    for (auto& c : parts)
    {
        if (c.isEmpty()) return "empty path component";
        if (c == "." || c == "..") return "path traversal (..)";
        if (c.endsWithChar ('.') || c.endsWithChar (' ')) return "component ending in dot or space";
        if (reservedWindowsName (c)) return "reserved Windows name";
    }
    return {};
}
} // namespace

String fileSha256 (const juce::File& f)
{
    juce::FileInputStream in (f);
    if (! in.openedOk()) return {};
    Sha256 h; juce::HeapBlock<char> buf (1 << 16);
    for (;;) { const int n = in.read (buf, 1 << 16); if (n <= 0) break; h.update (buf, (size_t) n); }
    return h.finishHex();
}

// ================================================================================================= pad presets
String padPresetToJson (const Pad& pad, const juce::File& presetDir, bool includeRouting)
{
    var pv = padVarVia (pad, presetDir);
    if (auto* o = pv.getDynamicObject())
    {
        o->removeProperty ("index"); o->removeProperty ("notes"); o->removeProperty ("mute"); o->removeProperty ("solo");
        o->removeProperty ("output"); o->removeProperty ("bus"); o->removeProperty ("chokeGroup");
    }
    var doc = obj();
    doc.getDynamicObject()->setProperty ("format", "dudu.pad");
    doc.getDynamicObject()->setProperty ("schemaVersion", kSchemaVersion);
    doc.getDynamicObject()->setProperty ("pad", pv);
    if (includeRouting)
    {
        var r = obj();
        r.getDynamicObject()->setProperty ("output", pad.output); r.getDynamicObject()->setProperty ("bus", pad.bus);
        r.getDynamicObject()->setProperty ("chokeGroup", pad.chokeGroup);
        doc.getDynamicObject()->setProperty ("routing", r);
    }
    return juce::JSON::toString (doc, false);
}

bool padPresetFromJson (const String& json, const juce::File& presetDir, PadPreset& out, LoadReport& report)
{
    var doc;
    if (! parseDoc (json, "dudu.pad", doc, report)) return false;
    var pv = doc.getProperty ("pad", {});
    const var r = doc.getProperty ("routing", {});
    out.hasRouting = r.isObject();
    if (out.hasRouting && pv.isObject())
    {
        auto* o = new juce::DynamicObject (*pv.getDynamicObject());
        o->setProperty ("output", r.getProperty ("output", 0)); o->setProperty ("bus", r.getProperty ("bus", -1));
        o->setProperty ("chokeGroup", r.getProperty ("chokeGroup", 0));
        pv = var (o);
    }
    if (! padFromVarVia (pv, (int) doc.getProperty ("schemaVersion", 1), out.pad, report)) return false;
    absolutise (out.pad, presetDir);
    out.pad.notes.clear(); out.pad.mute = out.pad.solo = false;
    return true;
}

bool savePadPreset (const Pad& pad, const juce::File& file, bool includeRouting, String& error)
{
    return atomicWrite (file, padPresetToJson (pad, file.getParentDirectory(), includeRouting), error);
}

bool loadPadPreset (const juce::File& file, PadPreset& out, LoadReport& report)
{
    if (! file.existsAsFile()) { report.ok = false; report.fatal = "file not found"; return false; }
    return padPresetFromJson (file.loadFileAsString(), file.getParentDirectory(), out, report);
}

void applyPadPreset (Kit& kit, int padIndex, const PadPreset& preset, bool applyRouting)
{
    if (padIndex < 0 || padIndex >= kMaxPads) return;
    auto& t = kit.pads[(size_t) padIndex];
    const auto notes = t.notes; const bool mute = t.mute, solo = t.solo;
    const int output = t.output, bus = t.bus, choke = t.chokeGroup;
    const bool wasUsed = t.used;
    t = preset.pad;
    t.used = true;
    t.notes = notes; t.mute = mute; t.solo = solo;
    if (! wasUsed && t.notes.empty()) t.notes.push_back ({ juce::jlimit (0, 127, 36 + padIndex), 0 });
    if (! (applyRouting && preset.hasRouting)) { t.output = output; t.bus = bus; t.chokeGroup = choke; }
}

String padToClipboardText (const Pad& pad)
{
    // absolute paths only (no kit folder), routing included: a paste can choose whether to take it
    return padPresetToJson (pad, juce::File(), true);
}

bool padFromClipboardText (const String& text, PadPreset& out, LoadReport& report)
{
    if (! text.trimStart().startsWithChar ('{') || ! text.contains ("dudu.pad")) { report.ok = false; report.fatal = "the clipboard does not hold a Sampler Dudu pad"; return false; }
    return padPresetFromJson (text, juce::File(), out, report);
}

// ================================================================================================= processing presets
FxPreset fxPresetFromPad (const Pad& pad)
{
    FxPreset p; p.fx = pad.fx;
    p.hasFilter = true; p.filter = pad.filter;
    return p;
}

String fxPresetToJson (const FxPreset& p)
{
    Pad carrier; carrier.fx = p.fx; if (p.hasFilter) carrier.filter = p.filter;
    const var pv = padVarVia (carrier, juce::File());
    var doc = obj();
    doc.getDynamicObject()->setProperty ("format", "dudu.fx");
    doc.getDynamicObject()->setProperty ("schemaVersion", kSchemaVersion);
    doc.getDynamicObject()->setProperty ("fx", pv.getProperty ("fx", juce::Array<var>()));
    if (p.hasFilter)
    {
        var f = pv.getProperty ("filter", {});
        if (! f.isObject()) { f = obj(); f.getDynamicObject()->setProperty ("type", "off"); f.getDynamicObject()->setProperty ("cutoffHz", 20000.0); f.getDynamicObject()->setProperty ("resonance", 0.0); }
        doc.getDynamicObject()->setProperty ("filter", f);
    }
    return juce::JSON::toString (doc, false);
}

bool fxPresetFromJson (const String& json, FxPreset& out, LoadReport& report)
{
    var doc;
    if (! parseDoc (json, "dudu.fx", doc, report)) return false;
    var pv = obj();
    pv.getDynamicObject()->setProperty ("fx", doc.getProperty ("fx", juce::Array<var>()));
    out.hasFilter = doc.getProperty ("filter", {}).isObject();
    if (out.hasFilter) pv.getDynamicObject()->setProperty ("filter", doc.getProperty ("filter", {}));
    juce::Array<var> layers; pv.getDynamicObject()->setProperty ("layers", layers);
    Pad p;
    if (! padFromVarVia (pv, (int) doc.getProperty ("schemaVersion", 1), p, report)) return false;
    out.fx = p.fx; out.filter = p.filter;
    return true;
}

void applyFxPreset (Pad& pad, const FxPreset& p) { pad.fx = p.fx; if (p.hasFilter) pad.filter = p.filter; }
void applyFxPresetToChain (std::vector<Slot>& chain, const FxPreset& p) { chain = p.fx; }

// ================================================================================================= MIDI maps
MidiMap midiMapFromKit (const Kit& kit, const String& name)
{
    MidiMap m; m.name = name;
    for (int i = 0; i < kMaxPads; ++i) if (kit.pads[(size_t) i].used) { m.has[(size_t) i] = true; m.notes[(size_t) i] = kit.pads[(size_t) i].notes; }
    return m;
}

void applyMidiMap (Kit& kit, const MidiMap& map)
{
    for (int i = 0; i < kMaxPads; ++i)
        if (map.has[(size_t) i] && kit.pads[(size_t) i].used) kit.pads[(size_t) i].notes = map.notes[(size_t) i];
}

String midiMapToJson (const MidiMap& m)
{
    var doc = obj();
    doc.getDynamicObject()->setProperty ("format", "dudu.map");
    doc.getDynamicObject()->setProperty ("schemaVersion", kSchemaVersion);
    doc.getDynamicObject()->setProperty ("name", m.name);
    juce::Array<var> pads;
    for (int i = 0; i < kMaxPads; ++i)
    {
        if (! m.has[(size_t) i]) continue;
        var p = obj(); p.getDynamicObject()->setProperty ("index", i);
        juce::Array<var> ns;
        for (auto& n : m.notes[(size_t) i]) { var no = obj(); no.getDynamicObject()->setProperty ("note", n.note); no.getDynamicObject()->setProperty ("channel", n.channel); ns.add (no); }
        p.getDynamicObject()->setProperty ("notes", ns);
        pads.add (p);
    }
    doc.getDynamicObject()->setProperty ("pads", pads);
    return juce::JSON::toString (doc, false);
}

bool midiMapFromJson (const String& json, MidiMap& out, LoadReport& report)
{
    var doc;
    if (! parseDoc (json, "dudu.map", doc, report)) return false;
    out = {}; out.name = doc.getProperty ("name", "").toString();
    if (auto* a = doc.getProperty ("pads", {}).getArray())
        for (auto& pv : *a)
        {
            const int i = (int) pv.getProperty ("index", -1);
            if (i < 0 || i >= kMaxPads) { report.padErrors.add ("map entry with invalid pad index " + String (i) + " skipped"); continue; }
            out.has[(size_t) i] = true; out.notes[(size_t) i].clear();
            if (auto* na = pv.getProperty ("notes", {}).getArray())
                for (auto& nv : *na)
                {
                    const int note = (int) nv.getProperty ("note", -1), ch = (int) nv.getProperty ("channel", 0);
                    if (note < 0 || note > 127 || ch < 0 || ch > 16) { report.padErrors.add ("pad " + String (i + 1) + ": invalid note entry ignored"); continue; }
                    out.notes[(size_t) i].push_back ({ note, ch });
                }
        }
    return true;
}

juce::StringArray builtinMidiMapIds() { juce::StringArray s; for (auto& m : kBuiltinMaps) s.add (m.id); return s; }
String builtinMidiMapName (const String& id) { for (auto& m : kBuiltinMaps) if (id == m.id) return m.name; return {}; }
juce::StringArray midiMapRoles() { juce::StringArray s; for (auto* r : kMapRoles) s.add (r); return s; }

bool builtinMidiMap (const String& id, const Kit& kit, MapAssign assign, MidiMap& out, juce::StringArray& unassigned)
{
    const BuiltinMap* bm = nullptr;
    for (auto& m : kBuiltinMaps) if (id == m.id) bm = &m;
    if (bm == nullptr) return false;
    out = {}; out.name = bm->name;
    auto give = [&] (int pad, int role)
    {
        out.has[(size_t) pad] = true; out.notes[(size_t) pad].clear();
        if (bm->notes[role] >= 0) out.notes[(size_t) pad].push_back ({ (int) bm->notes[role], 0 });
        else unassigned.add (String ("pad ") + String (pad + 1) + " (" + kMapRoles[role] + "): not in " + bm->name);
    };
    if (assign == MapAssign::ByPadOrder)
    {
        for (int r = 0; r < kRoleCount && r < kMaxPads; ++r) if (kit.pads[(size_t) r].used) give (r, r);
        return true;
    }
    // ByPadName: longest role name contained in the pad name wins ("Floor Tom 1" before "Floor Tom"); a role is given
    // to every pad that names it (pads sharing a sound on purpose)
    auto norm = [] (String s) { return s.toLowerCase().replace ("hihat", "hi-hat").replace ("hi hat", "hi-hat").replace ("bass drum", "kick"); };
    std::vector<bool> used ((size_t) kRoleCount, false);
    for (int p = 0; p < kMaxPads; ++p)
    {
        if (! kit.pads[(size_t) p].used) continue;
        const auto n = norm (kit.pads[(size_t) p].name);
        int best = -1;
        for (int r = 0; r < kRoleCount; ++r)
            if (n.contains (norm (kMapRoles[r])) && (best < 0 || String (kMapRoles[r]).length() > String (kMapRoles[best]).length())) best = r;
        if (best >= 0) { give (p, best); used[(size_t) best] = true; }
    }
    for (int r = 0; r < kRoleCount; ++r) if (! used[(size_t) r] && bm->notes[r] >= 0) unassigned.add (String ("role ") + kMapRoles[r] + ": no pad named for it");
    return true;
}

// ================================================================================================= collected folder
bool collectKit (const Kit& kit, const juce::File& folder, CollectReport& rep, Kit* collectedKit)
{
    rep = {};
    const auto samples = folder.getChildFile ("Samples");
    if (! ensureDirectory (samples)) { rep.errors.add ("cannot create " + samples.getFullPathName()); return false; }
    Kit out = kit;
    std::map<String, juce::File> byHash;        // file SHA-256 -> copied file
    for (int pi = 0; pi < kMaxPads; ++pi)
    {
        auto& pad = out.pads[(size_t) pi];
        if (! pad.used) continue;
        for (size_t li = 0; li < pad.layers.size(); ++li)
        {
            auto& s = pad.layers[li].sample;
            const String where = "pad " + String (pi + 1) + " layer " + String ((int) li + 1);
            const juce::File src (s.absPath);
            if (s.absPath.isEmpty() || ! src.existsAsFile()) { rep.missing.add (where + ": " + (s.absPath.isEmpty() ? s.relPath : s.absPath)); continue; }
            const auto h = fileSha256 (src);
            if (h.isEmpty()) { rep.errors.add (where + ": cannot read " + src.getFullPathName()); continue; }
            if (s.fileHash.isNotEmpty() && s.fileHash != h) { rep.changed.add (where + ": " + src.getFullPathName() + " changed since it was verified – not collected"); continue; }
            if (s.fileHash.isEmpty()) rep.unverified.add (where + ": " + src.getFullPathName());
            auto it = byHash.find (h);
            juce::File dst;
            if (it != byHash.end()) { dst = it->second; ++rep.shared; }
            else
            {
                // GPT-V021-05: never check-then-replace. A name is either an identical file already there (shared) or is
                // published with an atomic no-replace move; if another collect published that name first, its file is
                // checked again (identical: shared; different: next name).
                const auto stem = safeFileName (src.getFileNameWithoutExtension()); const auto ext = src.getFileExtension();
                bool placed = false; String lastErr;
                for (int k = 1; k < 10000 && ! placed; )
                {
                    dst = samples.getChildFile (k == 1 ? stem + ext : stem + " (" + String (k) + ")" + ext);
                    if (dst.existsAsFile())
                    {
                        if (fileSha256 (dst) == h) { ++rep.shared; placed = true; }   // identical file already there (re-collect)
                        else ++k;
                        continue;
                    }
                    if (copyFileVerifiedNoReplace (src, dst, lastErr)) { ++rep.copied; placed = true; continue; }
                    if (! dst.existsAsFile()) break;            // a real copy failure (not a name taken meanwhile)
                }
                if (! placed) { rep.errors.add (where + ": copy to " + dst.getFullPathName() + " failed" + (lastErr.isNotEmpty() ? " (" + lastErr + ")" : String())); continue; }
                byHash[h] = dst;
            }
            s.absPath = dst.getFullPathName(); s.relPath = {};
            if (s.fileHash.isEmpty()) s.fileHash = h;
        }
    }
    rep.kitFile = folder.getChildFile (safeFileName (kit.name.isEmpty() ? String ("Kit") : kit.name) + ".dudukit");
    String err;
    if (! saveKitWithBackups (out, rep.kitFile, err)) { rep.errors.add ("kit file not saved: " + err); return false; }
    rep.saved = true;
    if (collectedKit != nullptr) *collectedKit = out;
    return rep.errors.isEmpty();
}

// ================================================================================================= monolith
bool writeMonolith (const Kit& kit, const juce::File& file, String& error, CollectReport* report, const MonolithLimits& lim)
{
    CollectReport localRep; CollectReport& rep = report != nullptr ? *report : localRep;
    rep = {};
    Kit out = kit;
    struct Src { juce::File f; String name; };
    std::vector<Src> srcs; std::map<String, String> byHash; std::set<String> lowerNames;
    for (int pi = 0; pi < kMaxPads; ++pi)
    {
        auto& pad = out.pads[(size_t) pi];
        if (! pad.used) continue;
        for (size_t li = 0; li < pad.layers.size(); ++li)
        {
            auto& s = pad.layers[li].sample;
            const String where = "pad " + String (pi + 1) + " layer " + String ((int) li + 1);
            const juce::File src (s.absPath);
            if (s.absPath.isEmpty() || ! src.existsAsFile()) { rep.missing.add (where); continue; }
            const auto h = fileSha256 (src);
            if (s.fileHash.isNotEmpty() && s.fileHash != h) { rep.changed.add (where + ": " + src.getFullPathName()); continue; }
            auto ext = src.getFileExtension().toLowerCase();
            if (ext != ".wav" && ext != ".wave" && ext != ".aif" && ext != ".aiff" && ext != ".flac") { rep.errors.add (where + ": file type " + ext + " cannot go into a monolith"); continue; }
            String name;
            if (byHash.count (h)) { name = byHash[h]; ++rep.shared; }
            else
            {
                const auto stem = safeFileName (src.getFileNameWithoutExtension());
                name = "samples/" + stem + ext;
                for (int k = 2; lowerNames.count (name.toLowerCase()) || ! nameProblem (name).isEmpty(); ++k) name = "samples/" + stem + "-" + String (k) + ext;
                if (! nameProblem (name).isEmpty()) name = "samples/sample-" + String ((int) srcs.size() + 1) + ext;
                lowerNames.insert (name.toLowerCase()); byHash[h] = name; srcs.push_back ({ src, name }); ++rep.copied;
            }
            s.absPath = {}; s.relPath = name;
            if (s.fileHash.isEmpty()) s.fileHash = h;
        }
    }
    if (! rep.errors.isEmpty()) { error = rep.errors.joinIntoString ("; "); return false; }
    if ((int) srcs.size() + 1 > lim.maxEntries) { error = "too many samples for one monolith"; return false; }
    const auto json = juce::JSON::toString (kitToVar (out, juce::File()), false).toStdString();

    juce::TemporaryFile tmp (file);
    {
        juce::FileOutputStream os (tmp.getFile());
        if (! os.openedOk()) { error = "cannot write " + tmp.getFile().getFullPathName(); return false; }
        struct Cd { String name; juce::uint32 crc = 0, size = 0, offset = 0; };
        std::vector<Cd> cd;
        juce::int64 total = 0;
        auto addEntry = [&] (const String& name, const std::function<bool (juce::OutputStream&, juce::uint32& crc, juce::int64& n)>& body) -> bool
        {
            const auto off = os.getPosition();
            if (off > 0xFFFFFFF0ll) { error = "monolith larger than 4 GB"; return false; }
            const auto nm = name.toUTF8(); const int nl = (int) std::strlen (nm);
            le32 (os, 0x04034b50); le16 (os, 20); le16 (os, 0x0800); le16 (os, 0); le16 (os, 0); le16 (os, 0x21);   // stored, UTF-8, 1980-01-01
            const auto crcPos = os.getPosition(); le32 (os, 0); le32 (os, 0); le32 (os, 0); le16 (os, nl); le16 (os, 0);
            os.write (nm, (size_t) nl);
            juce::uint32 crc = 0; juce::int64 n = 0;
            if (! body (os, crc, n)) return false;
            if (n > lim.maxEntryBytes) { error = name + " is larger than 1 GB"; return false; }
            total += n; if (total > lim.maxTotalBytes) { error = "monolith larger than the 4 GB limit"; return false; }
            const auto end = os.getPosition();
            os.setPosition (crcPos); le32 (os, crc); le32 (os, (juce::uint32) n); le32 (os, (juce::uint32) n); os.setPosition (end);
            cd.push_back ({ name, crc, (juce::uint32) n, (juce::uint32) off });
            return true;
        };
        if (! addEntry ("kit.json", [&] (juce::OutputStream& o, juce::uint32& crc, juce::int64& n)
                        { o.write (json.data(), json.size()); crc = crcUpdate (0, json.data(), json.size()); n = (juce::int64) json.size(); return true; })) return false;
        for (auto& s : srcs)
            if (! addEntry (s.name, [&] (juce::OutputStream& o, juce::uint32& crc, juce::int64& n)
                            {
                                juce::FileInputStream in (s.f);
                                if (! in.openedOk()) { error = "cannot read " + s.f.getFullPathName(); return false; }
                                juce::HeapBlock<char> buf (1 << 16);
                                for (;;) { const int r = in.read (buf, 1 << 16); if (r <= 0) break; o.write (buf, (size_t) r); crc = crcUpdate (crc, buf, (size_t) r); n += r; }
                                return true;
                            })) return false;
        const auto cdStart = os.getPosition();
        for (auto& e : cd)
        {
            const auto nm = e.name.toUTF8(); const int nl = (int) std::strlen (nm);
            le32 (os, 0x02014b50); le16 (os, 20); le16 (os, 20); le16 (os, 0x0800); le16 (os, 0); le16 (os, 0); le16 (os, 0x21);
            le32 (os, e.crc); le32 (os, e.size); le32 (os, e.size); le16 (os, nl); le16 (os, 0); le16 (os, 0); le16 (os, 0); le16 (os, 0); le32 (os, 0); le32 (os, e.offset);
            os.write (nm, (size_t) nl);
        }
        const auto cdEnd = os.getPosition();
        if (cdEnd > 0xFFFFFFF0ll) { error = "monolith larger than 4 GB"; return false; }
        le32 (os, 0x06054b50); le16 (os, 0); le16 (os, 0); le16 (os, (int) cd.size()); le16 (os, (int) cd.size());
        le32 (os, (juce::uint32) (cdEnd - cdStart)); le32 (os, (juce::uint32) cdStart); le16 (os, 0);
        os.flush();
        if (os.getStatus().failed()) { error = os.getStatus().getErrorMessage(); return false; }
    }
    // read back and validate before replacing anything
    std::vector<MonolithEntry> es; juce::StringArray probs;
    if (! validateMonolith (tmp.getFile(), es, probs, lim)) { error = "written monolith failed validation: " + probs.joinIntoString ("; "); return false; }
    if (! tmp.overwriteTargetFileWithTemporary()) { error = "could not replace " + file.getFullPathName(); return false; }
    return true;
}

bool validateMonolith (const juce::File& file, std::vector<MonolithEntry>& entries, juce::StringArray& problems, const MonolithLimits& lim)
{
    entries.clear(); problems.clear();
    juce::FileInputStream in (file);
    if (! in.openedOk()) { problems.add ("cannot open"); return false; }
    const juce::int64 fileSize = in.getTotalLength();
    if (fileSize < 22) { problems.add ("not a ZIP archive"); return false; }
    // end of central directory: last 22 + up to 65535 comment bytes
    const juce::int64 tailLen = std::min<juce::int64> (fileSize, 22 + 65535);
    juce::HeapBlock<juce::uint8> tail ((size_t) tailLen);
    in.setPosition (fileSize - tailLen);
    if (in.read (tail, (int) tailLen) != (int) tailLen) { problems.add ("read error"); return false; }
    juce::int64 eocd = -1;
    for (juce::int64 i = tailLen - 22; i >= 0; --i)
        if (rd32 (tail + i) == 0x06054b50 && i + 22 + rd16 (tail + i + 20) == tailLen) { eocd = i; break; }
    if (eocd < 0) { problems.add ("not a ZIP archive (no end record)"); return false; }
    const auto* e = tail + eocd;
    const int count = rd16 (e + 10);
    const juce::uint32 cdSize = rd32 (e + 12), cdOff = rd32 (e + 16);
    if (rd16 (e + 4) != 0 || rd16 (e + 6) != 0 || rd16 (e + 8) != count) { problems.add ("multi-disk archives are not supported"); return false; }
    if (cdOff == 0xFFFFFFFFu || cdSize == 0xFFFFFFFFu || count == 0xFFFF) { problems.add ("ZIP64 archives are not supported"); return false; }
    if (count > lim.maxEntries) { problems.add ("more than " + String (lim.maxEntries) + " entries"); return false; }
    if ((juce::int64) cdSize > lim.maxCentralDirBytes) { problems.add ("central directory larger than " + String (lim.maxCentralDirBytes >> 20) + " MB"); return false; }
    const juce::int64 cdStart = (juce::int64) cdOff;
    if (cdStart + (juce::int64) cdSize > fileSize - (tailLen - eocd)) { problems.add ("central directory outside the file"); return false; }
    juce::HeapBlock<juce::uint8> cd ((size_t) cdSize + 1);
    in.setPosition (cdStart);
    if (in.read (cd, (int) cdSize) != (int) cdSize) { problems.add ("read error"); return false; }
    std::set<String> lower; juce::int64 total = 0; int kitJson = 0;
    size_t pos = 0;
    for (int i = 0; i < count; ++i)
    {
        if (pos + 46 > cdSize || rd32 (cd + pos) != 0x02014b50) { problems.add ("damaged central directory"); return false; }
        const auto* c = cd + pos;
        MonolithEntry me;
        const int madeBy = rd16 (c + 4), flags = rd16 (c + 8);
        me.method = rd16 (c + 10); me.crc = rd32 (c + 16);
        me.compressedSize = rd32 (c + 20); me.size = rd32 (c + 24);
        const int nl = rd16 (c + 28), xl = rd16 (c + 30), kl = rd16 (c + 32);
        const juce::uint32 ext = rd32 (c + 38);
        me.localOffset = rd32 (c + 42);
        if (pos + 46 + (size_t) nl + (size_t) xl + (size_t) kl > cdSize) { problems.add ("damaged central directory"); return false; }
        me.name = String::fromUTF8 ((const char*) c + 46, nl);
        pos += 46 + (size_t) nl + (size_t) xl + (size_t) kl;
        const String label = "\"" + me.name + "\": ";
        me.directory = me.name.endsWithChar ('/');
        if (auto p = nameProblem (me.name); p.isNotEmpty()) problems.add (label + p);
        if ((flags & 0x1) || (flags & 0x40) || me.method == 99) problems.add (label + "encrypted entry");
        if ((madeBy >> 8) == 3 && ((ext >> 16) & 0xF000) == 0xA000) problems.add (label + "symbolic link");
        if (me.compressedSize == 0xFFFFFFFFu || me.size == 0xFFFFFFFFu || me.localOffset == 0xFFFFFFFFu) problems.add (label + "ZIP64 entry");
        if (me.method != 0 && me.method != 8) problems.add (label + "unsupported compression method " + String (me.method));
        if (me.method == 0 && me.compressedSize != me.size) problems.add (label + "stored entry with inconsistent sizes");
        if (me.method == 8 && (double) me.size > lim.maxRatio * (double) std::max<juce::uint64> (1, me.compressedSize)) problems.add (label + "compression ratio above " + String (lim.maxRatio, 0) + ":1");
        if (! me.directory)
        {
            const auto lx = me.name.fromLastOccurrenceOf (".", true, false).toLowerCase();
            if (! (lx == ".wav" || lx == ".wave" || lx == ".aif" || lx == ".aiff" || lx == ".flac" || lx == ".json")) problems.add (label + "file type not allowed");
            if ((juce::int64) me.size > lim.maxEntryBytes) problems.add (label + "larger than 1 GB");
            total += (juce::int64) me.size;
            if (me.name == "kit.json") { ++kitJson; if ((juce::int64) me.size > lim.maxKitJsonBytes) problems.add (label + "kit.json larger than " + String (lim.maxKitJsonBytes >> 20) + " MB"); }
        }
        if (! lower.insert (me.name.toLowerCase()).second) problems.add (label + "name collides with another entry (case-insensitive)");
        entries.push_back (me);
    }
    if (total > lim.maxTotalBytes) problems.add ("contents larger than 4 GB");
    if (kitJson != 1) problems.add (kitJson == 0 ? "no kit.json" : "more than one kit.json");
    // local headers: present, consistent, inside the data area, not overlapping (overlap = zip-bomb construction)
    std::vector<std::pair<juce::int64, juce::int64>> spans;
    for (auto& me : entries)
    {
        juce::uint8 lh[30];
        in.setPosition ((juce::int64) me.localOffset);
        if ((juce::int64) me.localOffset + 30 > cdStart || in.read (lh, 30) != 30 || rd32 (lh) != 0x04034b50) { problems.add ("\"" + me.name + "\": damaged local header"); continue; }
        const juce::int64 dataStart = (juce::int64) me.localOffset + 30 + rd16 (lh + 26) + rd16 (lh + 28);
        const juce::int64 dataEnd = dataStart + (juce::int64) me.compressedSize;
        if (rd16 (lh + 26) != (int) std::strlen (me.name.toUTF8()) || rd16 (lh + 8) != me.method) problems.add ("\"" + me.name + "\": local header does not match the directory");
        if (dataEnd > cdStart) problems.add ("\"" + me.name + "\": data runs past the archive contents");
        spans.push_back ({ (juce::int64) me.localOffset, dataEnd });
    }
    std::sort (spans.begin(), spans.end());
    for (size_t i = 1; i < spans.size(); ++i) if (spans[i].first < spans[i - 1].second) { problems.add ("overlapping entries"); break; }
    return problems.isEmpty();
}

bool openMonolith (const juce::File& file, const juce::File& cacheRoot, Kit& kit, LoadReport& report, const MonolithLimits& lim, juce::File* cacheDirOut)
{
    std::vector<MonolithEntry> entries; juce::StringArray problems;
    if (! validateMonolith (file, entries, problems, lim)) { report.ok = false; report.fatal = "rejected monolith: " + problems.joinIntoString ("; "); return false; }
    juce::FileInputStream in (file);
    if (! in.openedOk()) { report.ok = false; report.fatal = "cannot open"; return false; }
    // generated cache folder: hash of the directory records (names, CRCs, sizes) – a different archive never reuses it
    Sha256 key;
    for (auto& e : entries) { const auto n = e.name.toStdString(); key.update (n.data(), n.size()); const juce::uint64 v[3] = { e.crc, e.size, e.compressedSize }; key.update (v, sizeof (v)); }
    auto dir = cacheRoot.getChildFile (String (key.finishHex()).substring (0, 32));
    if (cacheDirOut != nullptr) *cacheDirOut = dir;
    // the stamp names the very archive file verified into the folder (path, size, mtime)
    const String stamp = file.getFullPathName() + "\n" + String (file.getSize()) + "\n" + String (file.getLastModificationTime().toMilliseconds());
    auto extract = [&] (const MonolithEntry& e, juce::OutputStream* to, juce::MemoryBlock* mem) -> String
    {
        juce::uint8 lh[30];
        in.setPosition ((juce::int64) e.localOffset);
        if (in.read (lh, 30) != 30) return "read error";
        const juce::int64 dataStart = (juce::int64) e.localOffset + 30 + rd16 (lh + 26) + rd16 (lh + 28);
        in.setPosition (dataStart);
        juce::SubregionStream region (&in, dataStart, (juce::int64) e.compressedSize, false);
        std::unique_ptr<juce::InputStream> src;
        if (e.method == 8) src = std::make_unique<juce::GZIPDecompressorInputStream> (&region, false, juce::GZIPDecompressorInputStream::deflateFormat, (juce::int64) e.size);
        juce::InputStream& s = src ? *src : static_cast<juce::InputStream&> (region);
        juce::HeapBlock<char> buf (1 << 16); juce::uint32 crc = 0; juce::uint64 n = 0;
        for (;;)
        {
            const int r = s.read (buf, 1 << 16);
            if (r <= 0) break;
            n += (juce::uint64) r;
            if (n > e.size) return "more data than the archive declares";   // never trust header sizes
            crc = crcUpdate (crc, buf, (size_t) r);
            if (to != nullptr && ! to->write (buf, (size_t) r)) return "write error";
            if (mem != nullptr) mem->append (buf, (size_t) r);
        }
        if (n != e.size) return "less data than the archive declares";
        if (crc != e.crc) return "CRC mismatch (damaged data)";
        return {};
    };

    const MonolithEntry* kj = nullptr;
    for (auto& e : entries) if (e.name == "kit.json") kj = &e;
    juce::MemoryBlock kjson;
    if (auto err = extract (*kj, nullptr, &kjson); err.isNotEmpty()) { report.ok = false; report.fatal = "kit.json: " + err; return false; }
    kit = kitFromJson (kjson.toString(), report);
    if (! report.ok) return false;

    // cache file names: <n>.<ext> in directory order (never a name from the archive)
    std::vector<std::pair<const MonolithEntry*, String>> files;
    { int n = 0; for (auto& e : entries) if (! (e.directory || e.name == "kit.json" || e.name.endsWithIgnoreCase (".json"))) files.push_back ({ &e, String (++n) + e.name.fromLastOccurrenceOf (".", true, false).toLowerCase() }); }
    // GPT-BETA-08: a cache folder is used only if it is complete and every file still has the declared size and CRC
    auto verifyDir = [&] (const juce::File& d) -> bool
    {
        if (! d.getChildFile ("complete").existsAsFile()) return false;
        juce::HeapBlock<char> buf (1 << 16);
        for (auto& [e, nm] : files)
        {
            const auto f = d.getChildFile (nm);
            if (! f.existsAsFile() || (juce::uint64) f.getSize() != e->size) return false;
            juce::FileInputStream fi (f); if (! fi.openedOk()) return false;
            juce::uint32 crc = 0;
            for (;;) { const int r = fi.read (buf, 1 << 16); if (r <= 0) break; crc = crcUpdate (crc, buf, (size_t) r); }
            if (crc != e->crc) return false;
        }
        return true;
    };
    auto stampOf = [&] (const juce::File& d) { return d.getChildFile ("complete").existsAsFile() && d.getChildFile ("complete").loadFileAsString() == stamp; };
    const bool stampOk = stampOf (dir);
    bool cached = stampOk && verifyDir (dir);
    if (stampOk && ! cached) report.padErrors.add ("the extracted copy of this monolith was damaged or changed - extracted again");
    std::set<const MonolithEntry*> damaged;
    if (cached)
        for (auto& [e, nm] : files)   // the archive itself is still checked (read only): damage is reported, never hidden by the cache
            if (auto err = extract (*e, nullptr, nullptr); err.isNotEmpty()) { damaged.insert (e); report.padErrors.add (e->name + ": " + err + " - not loaded"); }
    if (! cached)
    {
        // extract into a private folder, then publish it with a no-replace rename (another instance may do the same)
        const auto part = dir.getSiblingFile (dir.getFileName() + ".part-" + juce::Uuid().toString().substring (0, 12));
        if (! part.createDirectory()) { report.ok = false; report.fatal = "cannot create cache folder"; return false; }
        juce::StringArray errs;
        for (auto& [e, nm] : files)
        {
            String err;
            {
                juce::FileOutputStream os (part.getChildFile (nm));
                if (! os.openedOk()) err = "cannot write cache";
                else { err = extract (*e, &os, nullptr); os.flush(); if (err.isEmpty() && os.getStatus().failed()) err = "cannot write cache"; }
            }
            if (err.isNotEmpty()) { errs.add (e->name + ": " + err + " - not loaded"); part.getChildFile (nm).deleteFile(); damaged.insert (e); }
        }
        if (errs.isEmpty())
        {   // CLAUDE-V021-01: "\n" line endings, or it never matches; GPT-V021-07: a marker that cannot be written is
            // reported (the copy is then re-extracted next time, never trusted without its marker)
            String me;
            if (! writeTextFileVerified (part.getChildFile ("complete"), stamp, me)) report.padErrors.add ("the cache marker could not be written (" + me + ") - this archive will be extracted again next time");
        }
        // GPT-V022-03: an operation never destroys the last verified copy. A folder that verifies (complete marker, every
        // file the declared size and CRC) is kept and used, whoever published it - also when this archive is a damaged
        // copy (its damaged entries are reported and not loaded). An existing folder is replaced only by a COMPLETE
        // extraction; an incomplete one goes to its own folder beside it.
        for (int attempt = 0; attempt < 4 && ! cached; ++attempt)
        {
            if (! dir.exists() && moveFileNoReplace (part, dir)) { cached = true; break; }
            if (dir.exists() && verifyDir (dir)) { cached = true; break; }
            if (! errs.isEmpty())
            {
                const auto own = dir.getSiblingFile (dir.getFileName() + "-partial-" + juce::Uuid().toString().substring (0, 12));
                if (moveFileNoReplace (part, own)) { dir = own; cached = true; }
                break;
            }
            // a stale or damaged folder, and this extraction is complete: move it aside atomically, then publish
            const auto old = dir.getSiblingFile (dir.getFileName() + ".old-" + juce::Uuid().toString().substring (0, 12));
            if (dir.exists() && moveFileNoReplace (dir, old)) old.deleteRecursively();
        }
        if (part.exists()) part.deleteRecursively();
        report.padErrors.addArray (errs);
        if (! cached) { report.ok = false; report.fatal = "cannot publish the extracted samples (cache folder busy)"; return false; }
    }
    if (cacheDirOut != nullptr) *cacheDirOut = dir;
    std::map<String, juce::File> extracted;
    for (auto& [e, nm] : files) { const auto out = dir.getChildFile (nm); if (out.existsAsFile() && damaged.count (e) == 0) extracted[e->name] = out; }
    dir.getChildFile ("complete").setLastModificationTime (juce::Time::getCurrentTime());   // least-recently-used order for pruning
    for (int pi = 0; pi < kMaxPads; ++pi)
    {
        auto& pad = kit.pads[(size_t) pi];
        if (! pad.used) continue;
        for (size_t li = 0; li < pad.layers.size(); ++li)
        {
            auto& s = pad.layers[li].sample;
            auto it = extracted.find (s.relPath);
            if (it == extracted.end())
            {   // GPT-V022-05: say which it is - damaged inside the archive, or not in it at all
                bool inArchive = false; for (auto& [e, nm] : files) inArchive = inArchive || e->name == s.relPath;
                report.padErrors.add ("pad " + String (pi + 1) + " layer " + String ((int) li + 1) + ": \"" + s.relPath + "\" "
                                      + (inArchive ? "is damaged inside the portable kit - not loaded (silent)" : "is not in the portable kit - missing (silent)"));
                if (inArchive) { s.originArchive = file.getFullPathName(); s.originEntry = s.relPath; }   // still its provenance
                s.absPath = {}; continue;
            }
            s.originArchive = file.getFullPathName(); s.originEntry = s.relPath;   // GPT-V021-03: provenance
            s.absPath = it->second.getFullPathName(); s.relPath = {};
        }
    }
    return true;
}

// ================================================================================================= backups
namespace
{
juce::File backupDir (const juce::File& kitFile) { return kitFile.getParentDirectory().getChildFile (".dudu-backups").getChildFile (kitFile.getFileNameWithoutExtension()); }
}

juce::Array<juce::File> listBackups (const juce::File& kitFile)
{
    auto fs = backupDir (kitFile).findChildFiles (juce::File::findFiles, false, "*" + kitFile.getFileExtension());
    std::sort (fs.begin(), fs.end(), [] (const juce::File& a, const juce::File& b) { return a.getFileName() > b.getFileName(); });   // timestamped names
    return fs;
}

int removeOrphanTempFiles (const juce::File& kitFile, juce::RelativeTime minAge)
{
    // juce::TemporaryFile names: <stem>_temp<hex><ext> in the same folder
    int removed = 0;
    const auto now = juce::Time::getCurrentTime();
    for (auto& f : kitFile.getParentDirectory().findChildFiles (juce::File::findFiles, false, kitFile.getFileNameWithoutExtension() + "_temp*" + kitFile.getFileExtension()))
    {
        const auto mid = f.getFileNameWithoutExtension().fromFirstOccurrenceOf (kitFile.getFileNameWithoutExtension() + "_temp", false, false);
        if (mid.isEmpty() || ! mid.containsOnly ("0123456789abcdefABCDEF")) continue;
        if (now - f.getLastModificationTime() < minAge) continue;   // may belong to a save in progress (another instance)
        if (f.deleteFile()) ++removed;
    }
    return removed;
}

std::function<juce::Time()> backupClockForTests;

bool saveKitWithBackups (const Kit& kit, const juce::File& file, String& error, int keep, juce::StringArray* warnings)
{
    const auto now = backupClockForTests ? backupClockForTests() : juce::Time::getCurrentTime();
    removeOrphanTempFiles (file);
    if (file.existsAsFile() && keep > 0)
    {
        const auto dir = backupDir (file);
        if (ensureDirectory (dir))
        {
            const auto stamp = now.formatted ("%Y%m%d-%H%M%S") + "-" + String (now.getMilliseconds()).paddedLeft ('0', 3);
            // BETA-B-03: every name carries a fixed-width sequence so name order == save order, even for several saves in
            // the same millisecond (a "-2" suffix used to sort before the plain name)
            auto name = [&] (int k) { return dir.getChildFile (file.getFileNameWithoutExtension() + " " + stamp + "-" + String (k).paddedLeft ('0', 4) + file.getFileExtension()); };
            int seq = 0;
            for (auto& existing : dir.findChildFiles (juce::File::findFiles, false, file.getFileNameWithoutExtension() + " " + stamp + "-*" + file.getFileExtension()))
                seq = juce::jmax (seq, existing.getFileNameWithoutExtension().fromLastOccurrenceOf ("-", false, false).getIntValue() + 1);
            auto dst = name (seq);
            while (dst.exists()) dst = name (++seq);
            // GPT-V021-07: verified, published without replacing anything; a failure is reported (older backups are only
            // pruned after a new one was written)
            String be;
            if (copyFileVerifiedNoReplace (file, dst, be))
            {
                auto all = listBackups (file);
                for (int i = keep; i < all.size(); ++i) all[i].deleteFile();
            }
            else if (warnings != nullptr) warnings->add ("rolling backup not written: " + be);
        }
        else if (warnings != nullptr) warnings->add ("rolling backup folder could not be created: " + dir.getFullPathName());
    }
    return saveKitFile (kit, file, error);
}

bool loadKitWithRecovery (const juce::File& file, Kit& kit, LoadReport& report, juce::File& recoveredFrom)
{
    recoveredFrom = juce::File();
    LoadReport first;
    if (loadKitFile (file, kit, first)) { report = first; return true; }
    juce::Array<juce::File> cands;
    cands.add (file.withFileExtension (file.getFileExtension().substring (1) + ".bak"));
    cands.addArray (listBackups (file));
    for (auto& c : cands)
    {
        if (! c.existsAsFile()) continue;
        LoadReport r; Kit k;
        if (loadKitFile (c, k, r))
        {
            kit = std::move (k); report = r; recoveredFrom = c;
            report.padErrors.insert (0, file.getFileName() + " could not be read (" + first.fatal + "); loaded the backup " + c.getFileName() + " instead – the damaged file was not changed");
            return true;
        }
    }
    report = first;
    return false;
}

// ================================================================================================= preset index
juce::StringArray PresetIndex::presetExtensions() { return { ".dudukit", ".dudukitz", ".dudupad", ".dudufx", ".dudumap" }; }

bool PresetIndex::load()
{
    items.clear();
    if (! file.existsAsFile()) return true;
    const var doc = juce::JSON::parse (file.loadFileAsString());
    if (! doc.isObject() || doc.getProperty ("format", "").toString() != "dudu.presetIndex")
    {
        String ce;   // GPT-V021-07: the damaged index is kept; if it cannot be kept, it is never overwritten
        if (! copyFileVerified (file, file.withFileExtension (file.getFileExtension().substring (1) + ".corrupt"), ce))
        { saveBlocked = true; error = "the damaged favourites/recent index could not be preserved (" + ce + ") - it is left untouched"; }
        return false;
    }
    if (auto* a = doc.getProperty ("items", {}).getArray())
        for (auto& v : *a)
        {
            const String p = v.getProperty ("path", "").toString();
            if (p.isEmpty() || ! juce::File::isAbsolutePath (p)) continue;
            Item it; it.fav = (bool) v.getProperty ("fav", false); it.usedMs = (juce::int64) v.getProperty ("used", 0);
            if (auto* t = v.getProperty ("tags", {}).getArray()) for (auto& tv : *t) it.tags.addIfNotAlreadyThere (tv.toString().trim().toLowerCase());
            it.tags.removeEmptyStrings();
            items[p] = it;
        }
    return true;
}

bool PresetIndex::save() const
{
    var doc = obj();
    doc.getDynamicObject()->setProperty ("format", "dudu.presetIndex");
    doc.getDynamicObject()->setProperty ("version", 1);
    juce::Array<var> a;
    for (auto& [p, it] : items)
    {
        if (! it.fav && it.tags.isEmpty() && it.usedMs == 0) continue;
        var o = obj(); o.getDynamicObject()->setProperty ("path", p);
        if (it.fav) o.getDynamicObject()->setProperty ("fav", true);
        if (it.usedMs != 0) o.getDynamicObject()->setProperty ("used", it.usedMs);
        if (! it.tags.isEmpty()) { juce::Array<var> t; for (auto& s : it.tags) t.add (s); o.getDynamicObject()->setProperty ("tags", t); }
        a.add (o);
    }
    doc.getDynamicObject()->setProperty ("items", a);
    if (saveBlocked) return false;          // error says why (a damaged index that could not be preserved)
    String err;
    if (! atomicWrite (file, juce::JSON::toString (doc, false), err)) { error = "favourites/recent not saved: " + err; return false; }
    error = {};
    return true;
}

std::map<String, juce::File> restoreArchiveEntries (const String& archive, const juce::File& cacheRoot, String& error, juce::StringArray* damagedEntries)
{
    std::map<String, juce::File> out;
    const juce::File a (archive);
    if (archive.isEmpty()) { error = "no portable kit recorded for this sample"; return out; }
    if (! a.existsAsFile()) { error = "its portable kit " + a.getFullPathName() + " is not there any more"; return out; }
    Kit k; LoadReport r;
    if (! openMonolith (a, cacheRoot, k, r)) { error = "its portable kit could not be opened: " + r.fatal; return out; }
    for (auto& pad : k.pads)
        for (auto& l : pad.layers)
            if (l.sample.originEntry.isNotEmpty() && l.sample.absPath.isNotEmpty() && juce::File (l.sample.absPath).existsAsFile())
                out[l.sample.originEntry] = juce::File (l.sample.absPath);
            else if (damagedEntries != nullptr && l.sample.originEntry.isNotEmpty()) damagedEntries->addIfNotAlreadyThere (l.sample.originEntry);
    if (! r.padErrors.isEmpty()) error = r.padErrors.joinIntoString ("; ");
    return out;
}

juce::File restoreFromArchive (const String& archive, const String& entry, const juce::File& cacheRoot, String& error)
{
    String e;
    auto m = restoreArchiveEntries (archive, cacheRoot, e);
    if (auto it = m.find (entry); it != m.end()) return it->second;
    error = e.isNotEmpty() ? e : "\"" + entry + "\" is not in " + juce::File (archive).getFileName();
    return {};
}

void PresetIndex::setFavourite (const juce::File& p, bool on) { items[p.getFullPathName()].fav = on; }
bool PresetIndex::isFavourite (const juce::File& p) const { auto it = items.find (p.getFullPathName()); return it != items.end() && it->second.fav; }
void PresetIndex::setTags (const juce::File& p, const juce::StringArray& tags)
{
    juce::StringArray t; for (auto& s : tags) t.addIfNotAlreadyThere (s.trim().toLowerCase());
    t.removeEmptyStrings(); items[p.getFullPathName()].tags = t;
}
juce::StringArray PresetIndex::tags (const juce::File& p) const { auto it = items.find (p.getFullPathName()); return it != items.end() ? it->second.tags : juce::StringArray(); }

void PresetIndex::noteUsed (const juce::File& p)
{
    auto& it = items[p.getFullPathName()];
    it.usedMs = std::max (juce::Time::currentTimeMillis(), [&] { juce::int64 m = 0; for (auto& [k, v] : items) m = std::max (m, v.usedMs); return m + 1; }());
    // keep at most kMaxRecent recent entries
    std::vector<std::pair<juce::int64, String>> r;
    for (auto& [k, v] : items) if (v.usedMs != 0) r.push_back ({ v.usedMs, k });
    std::sort (r.rbegin(), r.rend());
    for (size_t i = kMaxRecent; i < r.size(); ++i) items[r[i].second].usedMs = 0;
}

juce::Array<juce::File> PresetIndex::recent() const
{
    std::vector<std::pair<juce::int64, String>> r;
    for (auto& [k, v] : items) if (v.usedMs != 0) r.push_back ({ v.usedMs, k });
    std::sort (r.rbegin(), r.rend());
    juce::Array<juce::File> out; for (auto& x : r) out.add (juce::File (x.second));
    return out;
}

int PresetIndex::forgetMissing()
{
    int n = 0;
    for (auto it = items.begin(); it != items.end();) { if (! juce::File (it->first).existsAsFile()) { it = items.erase (it); ++n; } else ++it; }
    return n;
}

std::vector<PresetIndex::Hit> PresetIndex::search (const juce::Array<juce::File>& roots, const String& query, int maxResults) const
{
    juce::StringArray words; words.addTokens (query.toLowerCase(), " ", "\""); words.removeEmptyStrings();
    const bool favOnly = words.contains ("fav:"); words.removeString ("fav:");
    std::vector<Hit> hits;
    const auto exts = presetExtensions();
    std::set<String> seen;
    for (auto& root : roots)
    {
        if (! root.isDirectory()) continue;
        int scanned = 0;
        for (const auto& entry : juce::RangedDirectoryIterator (root, true, "*", juce::File::findFiles))
        {
            if (++scanned > 50000) break;   // bounded: preset folders only
            const auto f = entry.getFile();
            if (f.getFullPathName().contains (".dudu-backups")) continue;
            const auto ext = f.getFileExtension().toLowerCase();
            if (! exts.contains (ext) || ! seen.insert (f.getFullPathName()).second) continue;
            const auto it = items.find (f.getFullPathName());
            const bool fav = it != items.end() && it->second.fav;
            const auto tg = it != items.end() ? it->second.tags : juce::StringArray();
            if (favOnly && ! fav) continue;
            const auto name = f.getFileNameWithoutExtension().toLowerCase();
            bool ok = true;
            for (auto& w : words)
            {
                if (w.startsWithChar ('#')) { if (! tg.contains (w.substring (1))) { ok = false; break; } }
                else if (! name.contains (w) && ! [&] { for (auto& t : tg) if (t.contains (w)) return true; return false; }()) { ok = false; break; }
            }
            if (! ok) continue;
            hits.push_back ({ f, ext.substring (1), fav, tg });
        }
    }
    std::sort (hits.begin(), hits.end(), [] (const Hit& a, const Hit& b)
               { if (a.favourite != b.favourite) return a.favourite; return a.file.getFileName().compareNatural (b.file.getFileName()) < 0; });
    if ((int) hits.size() > maxResults) hits.resize ((size_t) maxResults);
    return hits;
}
// ================================================================================================= v0.2.1 file helpers
bool moveFileNoReplace (const juce::File& from, const juce::File& to)
{
    // GPT-BETA-10: never a check-then-replace. Windows: MoveFileExW without MOVEFILE_REPLACE_EXISTING fails if `to`
    // exists. POSIX: files are published with link() (fails with EEXIST) + unlink; directories with rename(), which
    // refuses a non-empty target, after an explicit check for an empty or file target.
   #if JUCE_WINDOWS
    return MoveFileExW (from.getFullPathName().toWideCharPointer(), to.getFullPathName().toWideCharPointer(), 0x8 /* MOVEFILE_WRITE_THROUGH, never MOVEFILE_REPLACE_EXISTING */) != 0;
   #else
    if (from.isDirectory())
    {
        if (to.exists()) return false;
        return ::rename (from.getFullPathName().toRawUTF8(), to.getFullPathName().toRawUTF8()) == 0 && to.isDirectory();
    }
    if (::link (from.getFullPathName().toRawUTF8(), to.getFullPathName().toRawUTF8()) != 0) return false;
    ::unlink (from.getFullPathName().toRawUTF8());
    return true;
   #endif
}

int pruneMonolithCache (const juce::File& cacheRoot, juce::int64 maxBytes, const juce::File& keep)
{
    if (! cacheRoot.isDirectory()) return 0;
    struct D { juce::File f; juce::int64 bytes; juce::Time used; };
    std::vector<D> dirs; juce::int64 total = 0; int removed = 0;
    const auto now = juce::Time::getCurrentTime();
    for (auto& d : cacheRoot.findChildFiles (juce::File::findDirectories, false))
    {
        const auto name = d.getFileName();
        if (name.contains (".part-") || name.contains (".old-"))
        {   // leftovers of an interrupted extraction (another instance may still be writing a fresh one)
            juce::Time newest = d.getLastModificationTime();   // a folder's own time cannot be set on every OS: its files decide
            const auto kids = d.findChildFiles (juce::File::findFiles, false);
            if (! kids.isEmpty()) { newest = kids[0].getLastModificationTime(); for (auto& f : kids) newest = std::max (newest, f.getLastModificationTime()); }
            if (now - newest > juce::RelativeTime::hours (1) && d.deleteRecursively()) ++removed;
            continue;
        }
        juce::int64 b = 0; for (auto& f : d.findChildFiles (juce::File::findFiles, false)) b += f.getSize();
        const auto c = d.getChildFile ("complete");
        dirs.push_back ({ d, b, c.existsAsFile() ? c.getLastModificationTime() : d.getLastModificationTime() });   // "complete" is touched on every use
        total += b;
    }
    std::sort (dirs.begin(), dirs.end(), [] (const D& a, const D& b) { return a.used < b.used; });   // least recently used first
    for (auto& d : dirs)
    {
        if (total <= maxBytes) break;
        if (d.f == keep) continue;
        if (d.f.deleteRecursively()) { total -= d.bytes; ++removed; }
    }
    return removed;
}
} // namespace sd
