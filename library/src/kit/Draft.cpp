// L0c C4 Kit Builder model - see Draft.h.
#include "kit/Draft.h"
#include "kit/Export.h"
#include <chrono>

namespace sld::kit
{
namespace
{
using juce::var;
std::string str (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); }
std::int64_t num (const store::Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : 0; }
std::string u (const juce::String& s) { return s.toStdString(); }
juce::String j (const std::string& s) { return juce::String::fromUTF8 (s.c_str(), (int) s.size()); }
std::string compact (const var& v) { return u (juce::JSON::toString (v, true)); }
std::int64_t nowMs() { return (std::int64_t) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::system_clock::now().time_since_epoch()).count(); }

var libToVar (const std::map<std::string, LibEntry>& lib, bool withLocation)
{
    auto* layers = new juce::DynamicObject();
    for (auto& [k, e] : lib)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("pcm", j (e.pcm)); o->setProperty ("fileHash", j (e.fileHash));
        if (withLocation) o->setProperty ("location", j (e.location));
        if (! e.role.empty()) o->setProperty ("role", j (e.role));
        layers->setProperty (j (k), var (o));
    }
    return var (layers);
}
std::map<std::string, LibEntry> libFromVar (const var& layers)
{
    std::map<std::string, LibEntry> out;
    if (auto* o = layers.getDynamicObject())
        for (auto& kv : o->getProperties())
        {
            if (! kv.value.isObject()) continue;
            LibEntry e;
            e.pcm = u (kv.value.getProperty ("pcm", "").toString()); e.fileHash = u (kv.value.getProperty ("fileHash", "").toString());
            e.location = u (kv.value.getProperty ("location", "").toString()); e.role = u (kv.value.getProperty ("role", "").toString());
            out[u (kv.name.toString())] = e;
        }
    return out;
}
bool splitKey (const std::string& k, int& pad, int& layer)
{
    const auto dot = k.find ('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= k.size()) return false;
    for (std::size_t i = 0; i < k.size(); ++i) if (i != dot && ! std::isdigit ((unsigned char) k[i])) return false;
    if (dot > 3 || k.size() - dot - 1 > 2) return false;
    pad = std::stoi (k.substr (0, dot)); layer = std::stoi (k.substr (dot + 1));
    return pad < sd::kMaxPads && layer < sd::kMaxLayers;
}
bool padFromJson (const std::string& json, int index, sd::Pad& out, std::string& error)
{
    var pv;
    if (const auto r = juce::JSON::parse (j (json), pv); r.failed() || ! pv.isObject()) { error = "pad_json"; return false; }
    auto* root = new juce::DynamicObject();
    root->setProperty ("schemaVersion", sd::kSchemaVersion);
    juce::Array<var> pads; pads.add (pv); root->setProperty ("pads", pads);
    sd::LoadReport rep;
    const auto k = sd::kitFromVar (var (root), rep);
    if (! rep.ok || ! rep.padErrors.isEmpty() || ! k.pads[(size_t) index].used) { error = "pad_json: " + u (rep.padErrors.joinIntoString ("; ") + rep.fatal); return false; }
    out = k.pads[(size_t) index];
    return true;
}
} // namespace

// ================================================================================================= serialisation
std::string Draft::padJson (const sd::Pad& pad, int index)
{
    sd::Kit k; for (auto& p : k.pads) p.used = false;
    k.pads[(size_t) index] = pad; k.pads[(size_t) index].used = true;
    const auto v = sd::kitToVar (k, juce::File());
    const auto* arr = v.getProperty ("pads", {}).getArray();
    return arr && arr->size() == 1 ? compact (arr->getReference (0)) : std::string();
}

std::string Draft::rowJson (int pad) const
{   // {"pad": <the core's pad JSON>, "lib": {"<layer>": {pcm, fileHash, location, role}}}
    var pv; juce::JSON::parse (j (padJson (kit_.pads[(size_t) pad], pad)), pv);
    std::map<std::string, LibEntry> mine;
    for (auto& [k, e] : libOfPad (pad)) mine[k.substr (k.find ('.') + 1)] = e;
    auto* o = new juce::DynamicObject();
    o->setProperty ("pad", pv); o->setProperty ("lib", libToVar (mine, true));
    return compact (var (o));
}

std::string Draft::kitJson() const
{
    sd::Kit k = kit_; for (auto& p : k.pads) p.used = false;
    auto* lib = new juce::DynamicObject();
    lib->setProperty ("v", 2);                               // B2-05: per-layer entries live in their pad's row (v2)
    lib->setProperty ("beyondV1", beyondV1_);
    k.library = var (lib);
    auto v = sd::kitToVar (k, juce::File());
    if (auto* o = v.getDynamicObject()) o->removeProperty ("pads");
    return compact (v);
}

// ================================================================================================= store
bool Draft::create (store::UserData& ud, const std::string& name, std::int64_t& id, std::string& error)
{
    if (name.empty() || name.size() > 256) { error = "name must be 1..256 bytes"; return false; }
    Draft d; d.kit_ = sd::Kit(); for (auto& p : d.kit_.pads) p = sd::Pad();
    d.kit_.name = j (name); d.kit_.layout = 16;
    const auto json = d.kitJson();
    const auto t = nowMs();
    if (auto r = ud.db().run ("INSERT INTO kit_drafts (name, kit_json, created_at, updated_at) VALUES (?, ?, ?, ?)", { name, json, t, t }); ! r.ok) { error = r.message; return false; }
    const auto got = ud.db().scalarInt ("SELECT max(id) FROM kit_drafts WHERE name = ?", { name });
    if (! got) { error = "draft_id"; return false; }
    id = *got;
    return true;
}

std::vector<Draft::Info> Draft::list (store::UserData& ud)
{
    std::vector<Info> out; std::vector<store::Row> rows;
    if (ud.db().query ("SELECT d.id, d.name, d.updated_at, (SELECT count(*) FROM kit_draft_pads p WHERE p.draft_id = d.id) FROM kit_drafts d ORDER BY d.updated_at DESC, d.id", {}, rows).ok)
        for (auto& r : rows) out.push_back ({ num (r[0]), str (r[1]), num (r[2]), (int) num (r[3]) });
    return out;
}

bool Draft::remove (store::UserData& ud, std::int64_t id, std::string& error)
{
    store::Db::Tx tx (ud.db());
    if (! tx.active()) { error = tx.beginResult().message; return false; }
    for (const char* q : { "DELETE FROM kit_ops WHERE draft_id = ?", "DELETE FROM kit_draft_pads WHERE draft_id = ?", "DELETE FROM kit_drafts WHERE id = ?" })
        if (auto r = ud.db().run (q, { id }); ! r.ok) { error = r.message; return false; }
    if (auto c = tx.commit(); ! c.ok) { error = c.message; return false; }
    return true;
}

bool Draft::load (store::UserData& ud, std::int64_t id, std::vector<DraftIssue>& issues, std::string& error)
{
    std::vector<store::Row> rows;
    if (! ud.db().query ("SELECT kit_json FROM kit_drafts WHERE id = ?", { id }, rows).ok || rows.empty()) { error = "no such draft"; return false; }
    var root;
    if (const auto r = juce::JSON::parse (j (str (rows[0][0])), root); r.failed() || ! root.isObject()) { error = "draft_json"; return false; }
    std::vector<store::Row> pads;
    if (! ud.db().query ("SELECT pad, json FROM kit_draft_pads WHERE draft_id = ? ORDER BY pad", { id }, pads).ok) { error = "draft_pads"; return false; }
    juce::Array<var> arr;
    std::map<std::string, LibEntry> rowLib;                     // B2-05: v2 rows carry their layers' entries
    for (auto& p : pads)
    {
        var pv;
        if (const auto r = juce::JSON::parse (j (str (p[1])), pv); r.failed() || ! pv.isObject())
        { issues.push_back ({ "pad " + std::to_string (num (p[0]) + 1), "pad_unreadable", "" }); continue; }
        if (pv.hasProperty ("pad"))
        {
            for (auto& [l, e] : libFromVar (pv.getProperty ("lib", {}))) rowLib[std::to_string (num (p[0])) + "." + l] = e;
            pv = pv.getProperty ("pad", {});
            if (! pv.isObject()) { issues.push_back ({ "pad " + std::to_string (num (p[0]) + 1), "pad_unreadable", "" }); continue; }
        }
        if ((int) pv.getProperty ("index", -1) != (int) num (p[0])) { issues.push_back ({ "pad " + std::to_string (num (p[0]) + 1), "pad_index_mismatch", "" }); continue; }
        arr.add (pv);
    }
    root.getDynamicObject()->setProperty ("pads", arr);
    sd::LoadReport rep;
    kit_ = sd::kitFromVar (root, rep);
    if (! rep.ok) { error = "draft: " + u (rep.fatal); return false; }
    for (auto& e : rep.padErrors) issues.push_back ({ "", "load", u (e) });
    // the library namespace: self-validating entries
    const auto lib = kit_.library;
    kit_.library = var();
    beyondV1_ = (bool) lib.getProperty ("beyondV1", false);
    lib_.clear();
    auto entries = libFromVar (lib.getProperty ("layers", {}));   // v1 drafts kept them at kit level
    const bool v1Layout = lib.getProperty ("layers", {}).isObject();
    for (auto& kv : rowLib) entries[kv.first] = kv.second;
    for (auto& [k, e] : entries)
    {
        int p = 0, l = 0;
        const bool shape = splitKey (k, p, l);
        const bool live = shape && kit_.pads[(size_t) p].used && l < (int) kit_.pads[(size_t) p].layers.size();
        const auto& s = live ? kit_.pads[(size_t) p].layers[(size_t) l].sample : sd::SampleRef();
        if (! live || u (s.fileHash) != e.fileHash || u (s.pcmDigest) != e.pcm) { issues.push_back ({ "library " + k, "library_stale", "ignored: the layer's digests no longer match" }); continue; }
        lib_[k] = e;
    }
    // undo history (not owner authority: an unreadable op only shortens the history)
    ops_.clear(); opBytes_ = 0; deletedSeqs_.clear(); nextSeq_ = 1;
    std::vector<store::Row> ops;
    if (ud.db().query ("SELECT seq, op_json FROM kit_ops WHERE draft_id = ? ORDER BY seq", { id }, ops).ok)
        for (auto& o : ops)
        {
            var ov; const auto text = str (o[1]);
            nextSeq_ = std::max (nextSeq_, num (o[0]) + 1);
            if (juce::JSON::parse (j (text), ov).failed() || ! ov.isObject()) { deletedSeqs_.insert (num (o[0])); continue; }
            Op op; op.pad = (int) ov.getProperty ("pad", -1); op.before = u (ov.getProperty ("before", "").toString());
            op.libBefore = libFromVar (ov.getProperty ("lib", {})); op.seq = num (o[0]); op.persisted = true; op.bytes = text.size();
            if (op.pad < 0 || op.pad >= sd::kMaxPads) { deletedSeqs_.insert (op.seq); continue; }
            opBytes_ += op.bytes; ops_.push_back (std::move (op));
        }
    id_ = id; kitDirty_ = false; dirtyPads_.clear(); opsDirty_ = ! deletedSeqs_.empty(); flushRequested_ = false;
    if (v1Layout)
    {   // B3-07: a v1 draft is migrated whole on its first save - every used pad's row is rewritten with its library
        // entries ({"pad","lib"}) before the kit row drops the kit-level "layers"; no untouched pad loses its entries
        kitDirty_ = true;
        for (int p = 0; p < sd::kMaxPads; ++p) if (kit_.pads[(size_t) p].used) dirtyPads_.insert (p);
    }
    return true;
}

// ================================================================================================= edits
std::string Draft::limits (int pad, std::size_t layers) const
{
    if (pad < 0 || pad >= sd::kMaxPads) return "pad out of range";
    if (layers > (std::size_t) sd::kMaxLayers) return "at most " + std::to_string (sd::kMaxLayers) + " layers per pad";
    if (! beyondV1_ && pad >= sd::kV1Pads) return "beyond_v1: pads above " + std::to_string (sd::kV1Pads) + " are not visible in Sampler Dudu v1 (choose 'beyond v1' to allow)";
    if (! beyondV1_ && layers > (std::size_t) sd::kV1Layers) return "beyond_v1: more than " + std::to_string (sd::kV1Layers) + " layers are not visible in Sampler Dudu v1 (choose 'beyond v1' to allow)";
    return {};
}

std::map<std::string, LibEntry> Draft::libOfPad (int pad) const
{
    std::map<std::string, LibEntry> out;
    const auto prefix = std::to_string (pad) + ".";
    for (auto it = lib_.lower_bound (prefix); it != lib_.end() && it->first.compare (0, prefix.size(), prefix) == 0; ++it) out.insert (*it);
    return out;
}

std::string Draft::begin (int pad, Op& op) const
{
    if (pad < 0 || pad >= sd::kMaxPads) return "pad out of range";
    op.pad = pad;
    op.before = kit_.pads[(size_t) pad].used ? padJson (kit_.pads[(size_t) pad], pad) : std::string();
    op.libBefore = libOfPad (pad);
    return {};
}

std::string Draft::commitEdit (int pad, Op&& op)
{
    std::string why;
    if (kit_.pads[(size_t) pad].used)
    {   // B2-04: the pad is normalised through the core's own reader, so memory, the persisted row and every undo agree
        sd::Pad norm; std::string e;
        if (! padFromJson (padJson (kit_.pads[(size_t) pad], pad), pad, norm, e)) why = "pad_invalid: " + e;
        else kit_.pads[(size_t) pad] = norm;
        if (why.empty() && rowJson (pad).size() > kMaxPadJson) why = "pad_too_large: a pad is limited to " + std::to_string (kMaxPadJson / 1024) + " KiB";
    }
    if (! why.empty())
    {   // refuse: restore the pad exactly as it was
        std::string e;
        if (op.before.empty()) kit_.pads[(size_t) pad] = sd::Pad(); else (void) padFromJson (op.before, pad, kit_.pads[(size_t) pad], e);
        for (auto& k : libOfPad (pad)) lib_.erase (k.first);
        for (auto& k : op.libBefore) lib_.insert (k);
        return why;
    }
    // the inverse patch, as it is persisted
    auto* o = new juce::DynamicObject();
    o->setProperty ("pad", pad); o->setProperty ("before", j (op.before)); o->setProperty ("lib", libToVar (op.libBefore, true));
    op.bytes = compact (var (o)).size();
    if (op.bytes > kMaxOpBytes)
    {   // undo barrier: this edit cannot be undone, so neither can anything before it
        for (auto& x : ops_) if (x.persisted) deletedSeqs_.insert (x.seq);
        ops_.clear(); opBytes_ = 0;
    }
    else
    {
        op.seq = nextSeq_++; op.persisted = false;
        opBytes_ += op.bytes; ops_.push_back (std::move (op));
        while (opBytes_ > kMaxOpsPerDraft && ! ops_.empty())
        {   // pruned oldest first
            if (ops_.front().persisted) deletedSeqs_.insert (ops_.front().seq);
            opBytes_ -= ops_.front().bytes; ops_.pop_front();
        }
    }
    opsDirty_ = true; dirtyPads_.insert (pad);
    return {};
}

std::string Draft::setBeyondV1 (bool allow)
{
    if (! allow)
        for (int p = 0; p < sd::kMaxPads; ++p)
            if (kit_.pads[(size_t) p].used && (p >= sd::kV1Pads || kit_.pads[(size_t) p].layers.size() > (std::size_t) sd::kV1Layers))
                return "pad " + std::to_string (p + 1) + " is beyond v1: clear it first";
    beyondV1_ = allow; kitDirty_ = true;
    return {};
}

std::string Draft::assign (int pad, int layer, const SampleChoice& c)
{
    if (c.contentHash.empty() || c.pcmId.empty()) return "unidentified: the sample has no verified identity";
    if (c.rootId.empty() || c.rel.empty() || c.absPath.empty()) return "no location";
    if (pad < 0 || pad >= sd::kMaxPads) return "pad out of range";
    auto& P = kit_.pads[(size_t) pad];
    const auto count = P.used ? P.layers.size() : 0;
    if (layer < -1 || layer > (int) count) return "layer out of range";
    const bool append = layer == -1 || layer == (int) count;
    if (auto w = limits (pad, append ? count + 1 : count); ! w.empty()) return w;
    Op op; if (auto w = begin (pad, op); ! w.empty()) return w;
    if (! P.used)
    {
        P = sd::Pad(); P.used = true;
        auto stem = c.rel.substr (c.rel.find_last_of ('/') == std::string::npos ? 0 : c.rel.find_last_of ('/') + 1);
        if (const auto dot = stem.find_last_of ('.'); dot != std::string::npos && dot > 0) stem.resize (dot);
        P.name = j (c.role.empty() ? stem : c.role);
        if (36 + pad <= 127) P.notes = { { 36 + pad, 0 } };
    }
    const int idx = append ? (int) P.layers.size() : layer;
    if (append) P.layers.push_back (sd::Layer());
    auto& s = P.layers[(size_t) idx].sample;
    s = sd::SampleRef();
    s.absPath = j (c.absPath); s.fileHash = j (c.contentHash); s.pcmDigest = j (c.pcmId);
    s.frames = c.frames; s.rate = c.rate; s.channels = c.channels;
    lib_[key (pad, idx)] = { c.pcmId, c.contentHash, c.rootId + ":" + c.rel, c.role };
    return commitEdit (pad, std::move (op));
}

std::string Draft::removeLayer (int pad, int layer)
{
    if (pad < 0 || pad >= sd::kMaxPads || ! kit_.pads[(size_t) pad].used) return "empty pad";
    auto& P = kit_.pads[(size_t) pad];
    if (layer < 0 || layer >= (int) P.layers.size()) return "layer out of range";
    Op op; begin (pad, op);
    P.layers.erase (P.layers.begin() + layer);
    // library keys follow their layers
    auto old = libOfPad (pad);
    for (auto& k : old) lib_.erase (k.first);
    for (auto& [k, e] : old)
    {
        int p = 0, l = 0; if (! splitKey (k, p, l) || l == layer) continue;
        lib_[key (pad, l > layer ? l - 1 : l)] = e;
    }
    return commitEdit (pad, std::move (op));
}

std::string Draft::clearPad (int pad)
{
    if (pad < 0 || pad >= sd::kMaxPads || ! kit_.pads[(size_t) pad].used) return "empty pad";
    Op op; begin (pad, op);
    kit_.pads[(size_t) pad] = sd::Pad();
    for (auto& k : libOfPad (pad)) lib_.erase (k.first);
    return commitEdit (pad, std::move (op));
}

std::string Draft::setPad (int pad, const sd::Pad& np, const std::map<int, LibEntry>& layerLib)
{
    if (pad < 0 || pad >= sd::kMaxPads) return "pad out of range";
    if (! np.used) return clearPad (pad);
    if (auto w = limits (pad, np.layers.size()); ! w.empty()) return w;
    for (auto& [l, e] : layerLib)
    {
        if (l < 0 || l >= (int) np.layers.size()) return "library entry for a missing layer";
        const auto& s = np.layers[(size_t) l].sample;
        if (u (s.fileHash) != e.fileHash || u (s.pcmDigest) != e.pcm) return "library entry does not match its layer";
    }
    Op op; begin (pad, op);
    kit_.pads[(size_t) pad] = np;
    for (auto& k : libOfPad (pad)) lib_.erase (k.first);
    for (auto& [l, e] : layerLib) lib_[key (pad, l)] = e;
    return commitEdit (pad, std::move (op));
}

std::string Draft::setPadName (int pad, const std::string& name)
{
    if (pad < 0 || pad >= sd::kMaxPads || ! kit_.pads[(size_t) pad].used) return "empty pad";
    if (name.size() > 256) return "name too long";
    Op op; begin (pad, op);
    kit_.pads[(size_t) pad].name = j (name);
    return commitEdit (pad, std::move (op));
}

std::string Draft::setPadNumber (int pad, const std::string& field, double v)
{
    if (pad < 0 || pad >= sd::kMaxPads || ! kit_.pads[(size_t) pad].used) return "empty pad";
    if (! std::isfinite (v)) return "not a number";
    struct R { double lo, hi; };
    static const std::map<std::string, R> ranges { { "levelDb", { -96, 12 } }, { "pan", { -1, 1 } }, { "tuneSemis", { -48, 48 } },
        { "chokeGroup", { 0, 16 } }, { "output", { 0, sd::kNumAux } }, { "polyLimit", { 1, 16 } }, { "note", { 0, 127 } } };
    const auto it = ranges.find (field);
    if (it == ranges.end()) return "unknown field";
    if (v < it->second.lo || v > it->second.hi) return field + " must be " + std::to_string ((int) it->second.lo) + ".." + std::to_string ((int) it->second.hi);
    Op op; begin (pad, op);
    auto& P = kit_.pads[(size_t) pad];
    if (field == "levelDb") P.levelDb = v; else if (field == "pan") P.pan = v; else if (field == "tuneSemis") P.tuneSemis = v;
    else if (field == "chokeGroup") P.chokeGroup = (int) v; else if (field == "output") P.output = (int) v; else if (field == "polyLimit") P.polyLimit = (int) v;
    else P.notes = { { (int) v, 0 } };
    return commitEdit (pad, std::move (op));
}

std::string Draft::setName (const std::string& name)
{
    if (name.empty() || name.size() > 256) return "name must be 1..256 bytes";
    kit_.name = j (name); kitDirty_ = true;
    return {};
}

bool Draft::undo (std::string* why)
{
    if (ops_.empty()) { if (why) *why = "nothing to undo"; return false; }
    std::string e;
    sd::Pad restored;
    {
        const auto& top = ops_.back();
        if (! top.before.empty() && ! padFromJson (top.before, top.pad, restored, e)) { if (why) *why = e; ops_.clear(); opBytes_ = 0; return false; }
        // B2-06: undo obeys the same limits as an edit (e.g. 'beyond v1' was switched off since)
        if (! top.before.empty()) if (auto w = limits (top.pad, restored.layers.size()); ! w.empty()) { if (why) *why = "cannot undo: " + w; return false; }
    }
    Op op = std::move (ops_.back()); ops_.pop_back(); opBytes_ -= op.bytes;
    kit_.pads[(size_t) op.pad] = op.before.empty() ? sd::Pad() : restored;
    for (auto& k : libOfPad (op.pad)) lib_.erase (k.first);
    for (auto& k : op.libBefore) lib_.insert (k);
    if (op.persisted) deletedSeqs_.insert (op.seq);
    dirtyPads_.insert (op.pad); opsDirty_ = true;
    return true;
}

// ================================================================================================= persistence
bool Draft::flush (store::UserData& ud, std::int64_t now, bool force, std::string& error)
{
    if (! dirty()) { flushRequested_ = false; return true; }
    if (! force && ! (flushRequested_ && now - lastFlushMs_ >= kPersistEveryMs)) return true;
    const auto t0 = std::chrono::steady_clock::now();
    const auto kj = kitJson();
    if (kj.size() > kMaxKitJson) { error = "kit_too_large"; return false; }
    store::Db::Tx tx (ud.db());
    if (! tx.active()) { error = tx.beginResult().message; return false; }
    if (! ud.db().scalarInt ("SELECT 1 FROM kit_drafts WHERE id = ?", { id_ })) { error = "draft_gone"; return false; }
    if (auto r = ud.db().run ("UPDATE kit_drafts SET name = ?, kit_json = ?, updated_at = ? WHERE id = ?", { u (kit_.name), kj, nowMs(), id_ }); ! r.ok) { error = r.message; return false; }
    for (int p : dirtyPads_)
    {
        const auto& P = kit_.pads[(size_t) p];
        auto r = P.used ? ud.db().run ("INSERT INTO kit_draft_pads (draft_id, pad, json) VALUES (?, ?, ?) ON CONFLICT (draft_id, pad) DO UPDATE SET json = excluded.json", { id_, (std::int64_t) p, rowJson (p) })
                        : ud.db().run ("DELETE FROM kit_draft_pads WHERE draft_id = ? AND pad = ?", { id_, (std::int64_t) p });
        if (! r.ok) { error = r.message; return false; }
    }
    for (auto s : deletedSeqs_) if (auto r = ud.db().run ("DELETE FROM kit_ops WHERE draft_id = ? AND seq = ?", { id_, s }); ! r.ok) { error = r.message; return false; }
    for (auto& op : ops_)
    {
        if (op.persisted) continue;
        auto* o = new juce::DynamicObject();
        o->setProperty ("pad", op.pad); o->setProperty ("before", j (op.before)); o->setProperty ("lib", libToVar (op.libBefore, true));
        if (auto r = ud.db().run ("INSERT INTO kit_ops (draft_id, seq, op_json) VALUES (?, ?, ?)", { id_, op.seq, compact (var (o)) }); ! r.ok) { error = r.message; return false; }
    }
    if (auto c = tx.commit(); ! c.ok) { error = c.message; return false; }
    for (auto& op : ops_) op.persisted = true;
    deletedSeqs_.clear(); dirtyPads_.clear(); kitDirty_ = false; opsDirty_ = false; flushRequested_ = false;
    lastFlushMs_ = now; ++commits_;
    lastCommitUs_ = (std::int64_t) std::chrono::duration_cast<std::chrono::microseconds> (std::chrono::steady_clock::now() - t0).count();
    maxCommitUs_ = std::max (maxCommitUs_, lastCommitUs_);
    return true;
}

// ================================================================================================= building
sd::Kit Draft::build (const fs::RootRegistry& reg, std::vector<DraftIssue>& issues) const
{
    sd::Kit k = kit_;
    for (auto& [key, e] : lib_)
    {
        int p = 0, l = 0;
        if (! splitKey (key, p, l) || ! k.pads[(size_t) p].used || l >= (int) k.pads[(size_t) p].layers.size()) continue;
        const auto colon = e.location.find (':');
        const auto rootId = colon == std::string::npos ? std::string() : e.location.substr (0, colon);
        const auto abs = rootId.empty() ? std::string() : absPathIn (reg, rootId, e.location.substr (colon + 1));
        if (abs.empty()) { issues.push_back ({ "pad " + std::to_string (p + 1) + " layer " + std::to_string (l + 1), "offline", e.location }); continue; }
        k.pads[(size_t) p].layers[(size_t) l].sample.absPath = j (abs);              // derived: the location is authoritative
    }
    auto* lib = new juce::DynamicObject();
    lib->setProperty ("v", 1);
    lib->setProperty ("layers", libToVar (lib_, true));
    k.library = var (lib);
    return k;
}

std::vector<DraftIssue> Draft::fidelity (const fs::RootRegistry& reg) const
{
    std::vector<DraftIssue> out;
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        const auto& P = kit_.pads[(size_t) p];
        if (! P.used) continue;
        if (p >= sd::kV1Pads) out.push_back ({ "pad " + std::to_string (p + 1), "beyond_v1", "not visible in Sampler Dudu v1" });
        else if (P.layers.size() > (std::size_t) sd::kV1Layers)
            out.push_back ({ "pad " + std::to_string (p + 1), "beyond_v1", "layers above " + std::to_string (sd::kV1Layers) + " are not visible in Sampler Dudu v1" });
    }
    (void) build (reg, out);                                           // offline locations
    return out;
}
} // namespace sld::kit
