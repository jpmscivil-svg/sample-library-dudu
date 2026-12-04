// L0c C3 Organise (design D2 4.2/4.3; review B1-05/-10/-18/-19): ratings, favourites, tags, collections, archive,
// protect, label overrides, smart collections and saved searches - all user-data rows; nothing touches a file.
#include "AppModel.h"
#include "worker/Dispatcher.h"
#include "organise/Roles.h"
#include "organise/Rule.h"
#include "util/MiniJson.h"
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <set>

namespace sld::app
{
namespace
{
constexpr std::size_t kMaxKeySet = 200000;                    // a user-data term larger than this asks for a narrower rule
std::int64_t nowMs() { return (std::int64_t) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::system_clock::now().time_since_epoch()).count(); }
std::string str (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); }
std::string esc (const std::string& word) { std::string e; for (char c : word) { if (c == '%' || c == '_' || c == '\\') e += '\\'; e += c; } return e; }
const std::map<std::string, int>& factBits()
{
    static const std::map<std::string, int> facts {
        { "digital_silence", store::kFactDigitalSilence }, { "identical_channels", store::kFactIdenticalChannels }, { "inverted_copy", store::kFactInvertedCopy },
        { "silent_channel", store::kFactSilentChannel }, { "flat_top", store::kFactFlatTop }, { "float", store::kFactFloat },
        { "grid_below_container", store::kFactGridBelowContainer } };
    return facts;
}
// B2-18: an error inside the edit transaction rolls ALL of it back - no item counts as done, and every item that had no
// outcome yet is reported "not_done" (nothing is skipped silently)
AppModel::EditReport failAll (AppModel::EditReport& rep, const std::vector<AppModel::DiscoverRow>& rows, const std::string& msg)
{
    std::set<std::int64_t> had; for (auto& k : rep.skipped) had.insert (k.id);
    for (auto& r : rows) if (! had.count (r.id)) rep.skipped.push_back ({ r.id, r.pcmId, "not_done" });
    rep.ok = 0; rep.error = msg;
    return rep;
}
std::string placeholders (std::size_t n) { std::string s; for (std::size_t i = 0; i < n; ++i) s += i ? ",?" : "?"; return s; }
const char* kInSet = "(SELECT value FROM json_each(?))";
} // namespace

// ------------------------------------------------------------------------------------------------- key sets (phase 1)
bool AppModel::userSet (const std::string& sql, const store::Row& args, std::string& jsonOut, std::string& error)
{
    // L-P2 (CI bench, 50k tagged): a key set is computed once per state of the user data, not once per query (count and
    // page of one view ask for the same sets). The cache is keyed by the exact SQL and arguments and is valid while the
    // user data is unchanged: PRAGMA data_version (other connections) and total_changes() (this one) are both the same.
    std::string key = sql;
    for (auto& a : args)
    {
        key += '\x1f';
        if (std::holds_alternative<std::int64_t> (a)) key += "i" + std::to_string (std::get<std::int64_t> (a));
        else if (std::holds_alternative<double> (a)) key += "d" + std::to_string (std::get<double> (a));
        else if (std::holds_alternative<std::string> (a)) key += "s" + std::get<std::string> (a);
        else key += "n";
    }
    const auto v1 = ud_.db().scalarInt ("PRAGMA data_version"), v2 = ud_.db().scalarInt ("SELECT total_changes()");
    {
        std::lock_guard<std::mutex> g (keySetMu_);
        if (! v1 || ! v2 || *v1 != keySetVer_.first || *v2 != keySetVer_.second) { keySets_.clear(); keySetBytes_ = 0; if (v1 && v2) keySetVer_ = { *v1, *v2 }; }
        else if (auto it = keySets_.find (key); it != keySets_.end()) { jsonOut = it->second; return true; }
    }
    std::vector<store::Row> rows;
    if (auto r = ud_.db().query (sql + " LIMIT " + std::to_string (kMaxKeySet + 1), args, rows); ! r.ok) { error = "user data: " + r.message; return false; }
    if (rows.size() > kMaxKeySet) { error = "rule_too_broad: a user-data term matches more than " + std::to_string (kMaxKeySet) + " items - narrow the rule"; return false; }
    mj::Value a = mj::Value::array();
    for (auto& r : rows) a.a.push_back (mj::Value::string (str (r[0])));
    jsonOut = mj::write (a);
    if (v1 && v2)
    {
        std::lock_guard<std::mutex> g (keySetMu_);
        if (keySetVer_ == std::make_pair (*v1, *v2) && keySetBytes_ + jsonOut.size() <= kKeySetCacheBytes)
        { keySetBytes_ += jsonOut.size() + key.size(); keySets_[key] = jsonOut; }
    }
    return true;
}

std::string AppModel::organiseWhere (const DiscoverFilter& f, std::vector<store::Value>& args, std::string& error)
{
    std::string w;
    if (! f.rule.empty())
    {
        organise::Term t;
        if (! organise::parseRule (f.rule, t, error)) return {};       // validated on every use (B1-18)
        std::function<std::string (const organise::Term&)> compile = [&] (const organise::Term& x) -> std::string
        {
            if (! error.empty()) return "0";
            if (x.kind == organise::Term::All || x.kind == organise::Term::Any)
            {
                std::string s; for (auto& k : x.kids) s += (s.empty() ? "(" : (x.kind == organise::Term::All ? " AND " : " OR ")) + compile (k);
                return s + ")";
            }
            if (x.kind == organise::Term::Not) return "(NOT " + compile (x.kids[0]) + ")";
            const auto& fd = x.field;
            if (fd == "format" || fd == "root")
            {
                for (auto& v : x.values) args.push_back (v);
                return std::string (fd == "format" ? "f.format" : "f.root_id") + " IN (" + placeholders (x.values.size()) + ")";
            }
            if (fd == "text") { args.push_back ("%" + esc (x.values[0]) + "%"); return "f.rel_path LIKE ? ESCAPE '\\'"; }
            if (fd == "fact")
            {
                const auto it = factBits().find (x.values[0]);
                if (it == factBits().end()) { error = "rule_invalid: unknown fact '" + x.values[0] + "'"; return "0"; }
                return "((f.facts_flags & " + std::to_string (it->second) + ") != 0)";
            }
            if (fd == "duplicate") return std::string (x.flag ? "" : "NOT ") + "(f.pcm_id IN (SELECT pcm_id FROM dup_pcm))";
            if (fd == "family" || fd == "role")
            {   // effective label: the owner's override wins; the path label applies to audio without an override
                std::string matched, all;
                const std::string col = fd == "family" ? "family" : "role";
                store::Row a; for (auto& v : x.values) a.push_back (v);
                if (! userSet ("SELECT pcm_id FROM label_override WHERE " + col + " IN (" + placeholders (x.values.size()) + ")", a, matched, error)) return "0";
                if (! userSet ("SELECT pcm_id FROM label_override", {}, all, error)) return "0";
                std::string s = "(f.pcm_id IN " + std::string (kInSet) + " OR (f.label_" + col + " IN (" + placeholders (x.values.size()) + ") AND (f.pcm_id IS NULL OR f.pcm_id NOT IN " + kInSet + ")))";
                args.push_back (matched); for (auto& v : x.values) args.push_back (v); args.push_back (all);
                return s;
            }
            // user-data fields: phase 1 on the user-data connection, phase 2 as a bound set
            std::string pcm, loc;
            if (fd == "rating")
            {
                const std::string op = x.op == "=" ? "=" : x.op;
                if (! userSet ("SELECT pcm_id FROM item_user WHERE rating " + op + " ?", { x.number }, pcm, error)) return "0";
                args.push_back (pcm); return std::string ("(f.pcm_id IN ") + kInSet + ")";
            }
            if (fd == "favourite" || fd == "archived" || fd == "protected")
            {
                const std::string col = fd == "favourite" ? "favourite" : fd == "archived" ? "soft_archived" : "protected";
                if (! userSet ("SELECT pcm_id FROM item_user WHERE " + col + " = 1", {}, pcm, error)) return "0";
                // location-scoped favourite / protect ("this file here") count too
                if (fd != "archived" && ! userSet ("SELECT location FROM location_user WHERE " + col + " = 1", {}, loc, error)) return "0";
                std::string s = "(f.pcm_id IN " + std::string (kInSet);
                args.push_back (pcm);
                if (fd != "archived" && loc != "[]") { s += " OR (f.root_id || ':' || f.rel_path) IN " + std::string (kInSet); args.push_back (loc); }
                s += ")";
                return x.flag ? s : "(NOT " + s + ")";
            }
            if (fd == "tag" || fd == "collection")
            {
                store::Row a; std::string cond;
                if (fd == "tag") { cond = "t.name = ?"; a.push_back (x.values[0]); }
                else
                {   // static collections only: a smart collection is a rule of its own (no nesting)
                    for (auto& v : x.values)
                    {
                        std::vector<store::Row> rr;
                        if (! ud_.db().query ("SELECT smart_rule FROM collections WHERE name = ?", { v }, rr).ok) { error = "user data"; return "0"; }
                        if (! rr.empty() && ! str (rr[0][0]).empty()) { error = "rule_invalid: '" + v + "' is a smart collection (smart collections are not nested)"; return "0"; }
                        a.push_back (v);
                    }
                    cond = "c.name IN (" + placeholders (x.values.size()) + ")";
                }
                const std::string from = fd == "tag" ? "item_tags i JOIN tags t ON t.id = i.tag_id" : "collection_items i JOIN collections c ON c.id = i.collection_id";
                if (! userSet ("SELECT i.key FROM " + from + " WHERE i.scope = 'pcm' AND " + cond, a, pcm, error)) return "0";
                if (! userSet ("SELECT i.key FROM " + from + " WHERE i.scope = 'location' AND " + cond, a, loc, error)) return "0";
                // L-P2: an empty set adds no clause (the location form cannot use an index: it is only paid when used)
                if (loc == "[]") { args.push_back (pcm); return "(f.pcm_id IN " + std::string (kInSet) + ")"; }
                if (pcm == "[]") { args.push_back (loc); return "((f.root_id || ':' || f.rel_path) IN " + std::string (kInSet) + ")"; }
                args.push_back (pcm); args.push_back (loc);
                return "(f.pcm_id IN " + std::string (kInSet) + " OR (f.root_id || ':' || f.rel_path) IN " + kInSet + ")";
            }
            error = "rule_invalid: field '" + fd + "'";
            return "0";
        };
        const auto s = compile (t);
        if (! error.empty()) return {};
        w += " AND " + s;
    }
    if (! f.showArchived)
    {
        std::string arch;
        if (! userSet ("SELECT pcm_id FROM item_user WHERE soft_archived = 1", {}, arch, error)) return {};
        if (arch != "[]") { w += " AND (f.pcm_id IS NULL OR f.pcm_id NOT IN " + std::string (kInSet) + ")"; args.push_back (arch); }
    }
    return w;
}

std::int64_t AppModel::archivedHidden (const DiscoverFilter& f)
{
    DiscoverFilter all = f; all.showArchived = true;
    std::string e;
    const auto n = discoverCount (all, &e);
    return e.empty() ? n - discoverCount (f) : 0;
}

// ------------------------------------------------------------------------------------------------- edits
std::string AppModel::resolveRow (const DiscoverRow& shown, ResolvedRow& now)
{
    std::vector<store::Row> rows;
    if (! discover_.query ("SELECT id, pcm_id, root_id, rel_path, state FROM files WHERE id = ?", { shown.id }, rows).ok || rows.empty()) return "not_current";
    now.id = shown.id; now.pcmId = str (rows[0][1]); now.rootId = str (rows[0][2]); now.rel = str (rows[0][3]); now.state = str (rows[0][4]);
    if (now.state != "present" || now.pcmId.empty()) return "not_current";
    if (now.pcmId != shown.pcmId) return "changed";               // the audio is no longer what the owner saw/heard
    return {};
}


// ------------------------------------------------------------------------------------------------- location scope (C2)
std::function<void()> AppModel::testAfterLocationCheck;
std::function<void (const char*)> AppModel::testRemovalPhase;
std::string AppModel::locIdentity (const DiscoverRow& shown, LocIdent& out)
{
    std::vector<store::Row> rows;
    if (! discover_.query ("SELECT id, pcm_id, root_id, rel_path, state, dir_rel, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, ctime_ns, weak_id FROM files WHERE id = ?",
                           { shown.id }, rows).ok || rows.empty()) return "not_current";
    auto& r = rows[0];
    auto i = [] (const store::Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : (std::int64_t) 0; };
    out.now.id = shown.id; out.now.pcmId = str (r[1]); out.now.rootId = str (r[2]); out.now.rel = str (r[3]); out.now.state = str (r[4]);
    out.dir = str (r[5]); out.vol = i (r[6]); out.hi = i (r[7]); out.lo = i (r[8]); out.size = i (r[9]); out.mt = i (r[10]); out.ct = i (r[11]); out.weak = i (r[12]) != 0;
    if (out.now.state != "present" || out.now.pcmId.empty()) return "not_current";
    if (out.now.pcmId != shown.pcmId) return "changed";
    return {};
}

void AppModel::checkLocations (std::vector<LocIdent>& items)
{
    std::set<std::string> removed;
    { std::vector<store::Row> rr; if (ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL", {}, rr).ok) for (auto& x : rr) removed.insert (str (x[0])); }
    std::map<std::pair<std::string, std::string>, std::vector<LocIdent*>> byDir;
    for (auto& it : items)
    {
        if (! it.why.empty()) continue;
        if (it.weak) { it.why = "weak_identity"; continue; }
        byDir[{ it.now.rootId, it.dir }].push_back (&it);
    }
    for (auto& [key, group] : byDir)
    {
        const auto root = reg_.find (key.first);
        if (! root || removed.count (key.first)) { for (auto* g : group) g->why = "offline"; continue; }
        for (std::size_t from = 0; from < group.size(); from += 1000)              // one request per directory (<= 1000 names)
        {
            const auto to = std::min (group.size(), from + 1000);
            mj::Value req = mj::Value::object(); std::string err;
            if (! worker::sourceRef (reg_, root->path + "/" + group[from]->now.rel, req, err))
            { for (auto k = from; k < to; ++k) group[k]->why = err == "outside_library_roots" ? "offline" : "check_failed"; continue; }
            req.set ("op", mj::Value::string ("meta_check"));
            mj::Value rels = mj::Value::array();
            for (auto k = from; k < to; ++k) rels.a.push_back (mj::Value::string (group[k]->now.rel));
            req.set ("rels", rels);
            auto lease = pool_->lease ("scan", err, 30000);
            if (! lease) { for (auto k = from; k < to; ++k) group[k]->why = "check_failed"; continue; }
            const auto r = lease.get()->call (req, 60000);
            if (r.fatal()) lease.retire();
            const auto& got = r.result.get ("items");
            if (r.kind != worker::CallResult::Ok || got.type != mj::Type::Array || got.a.size() != to - from)
            { for (auto k = from; k < to; ++k) group[k]->why = "check_failed"; continue; }
            for (auto k = from; k < to; ++k)
            {
                auto& g = *group[k]; const auto& one = got.a[k - from];
                if (one.get ("rel").s != g.now.rel) { g.why = "check_failed"; continue; }
                if (const auto& e = one.get ("error"); e.type == mj::Type::String)
                {   // gone / replaced by a link or folder -> changed; open for writing -> busy; the folder itself gone -> offline
                    g.why = e.s == "busy" ? "busy" : (e.s == "missing" || e.s == "link" || e.s == "not_regular" || e.s == "not_a_directory") ? "changed"
                          : (e.s == "root_unavailable" || e.s == "root_swapped") ? "offline" : "check_failed";
                    continue;
                }
                const auto& f = one.get ("fs");
                const bool same = f.get ("volume").i == g.vol && f.get ("id_hi").i == g.hi && f.get ("id_lo").i == g.lo && f.get ("size").i == g.size
                                  && f.get ("mtime_ns").i == g.mt && f.get ("ctime_ns").i == g.ct;
                if (! same) g.why = "changed";
            }
        }
    }
}

AppModel::EditReport AppModel::locationEdit (const std::vector<DiscoverRow>& rows, const std::string& kind, bool protectBlocks,
                                              const std::function<store::DbResult (const std::string&)>& fn)
{
    EditReport rep;
    std::vector<LocIdent> items (rows.size());
    for (std::size_t k = 0; k < rows.size(); ++k) items[k].why = locIdentity (rows[k], items[k]);
    checkLocations (items);                                                 // file I/O happens BEFORE the transaction
    if (testAfterLocationCheck) testAfterLocationCheck();
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    std::set<std::string> done;
    for (std::size_t k = 0; k < rows.size(); ++k)
    {
        auto& it = items[k];
        if (it.why.empty())
        {   // stale generation / TOCTOU: the index row must still carry exactly the identity that was just checked
            LocIdent again;
            if (auto w = locIdentity (rows[k], again); ! w.empty()) it.why = w;
            else if (again.now.rootId != it.now.rootId || again.now.rel != it.now.rel || again.vol != it.vol || again.hi != it.hi || again.lo != it.lo
                     || again.size != it.size || again.mt != it.mt || again.ct != it.ct || again.weak) it.why = "changed";
        }
        if (! it.why.empty()) { rep.skipped.push_back ({ rows[k].id, rows[k].pcmId, it.why }); continue; }
        const auto loc = it.now.rootId + ":" + it.now.rel;
        if (protectBlocks && (ud_.db().scalarInt ("SELECT protected FROM location_user WHERE location = ?", { loc }).value_or (0)
                              || ud_.db().scalarInt ("SELECT protected FROM item_user WHERE pcm_id = ?", { it.now.pcmId }).value_or (0)))
        { rep.skipped.push_back ({ rows[k].id, rows[k].pcmId, "protected" }); continue; }
        if (! done.insert (loc).second) { ++rep.ok; continue; }
        if (auto x = fn (loc); ! x.ok) return failAll (rep, rows, x.message);   // Tx rolls back
        mj::Value idv = mj::Value::object();
        idv.set ("pcm_id", mj::Value::string (it.now.pcmId));
        idv.set ("volume", mj::Value::integer (it.vol)); idv.set ("id_hi", mj::Value::integer (it.hi)); idv.set ("id_lo", mj::Value::integer (it.lo));
        idv.set ("size", mj::Value::integer (it.size)); idv.set ("mtime_ns", mj::Value::integer (it.mt)); idv.set ("ctime_ns", mj::Value::integer (it.ct));
        if (auto x = ud_.db().run ("INSERT INTO edit_identity (location, kind, identity_json, at) VALUES (?, ?, ?, ?) ON CONFLICT (location, kind)"
                                   " DO UPDATE SET identity_json = excluded.identity_json, at = excluded.at", { loc, kind, mj::write (idv), nowMs() }); ! x.ok)
        return failAll (rep, rows, x.message);
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) return failAll (rep, rows, c.message);   // B3-18: rolled back - every item gets an outcome
    return rep;
}

AppModel::EditReport AppModel::setItemField (const std::vector<DiscoverRow>& rows, ItemField field, int value, Scope scope)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (field == ItemField::Rating && (value < 0 || value > 5)) { rep.error = "rating must be 0..5"; return rep; }
    const char* col = field == ItemField::Rating ? "rating" : field == ItemField::Favourite ? "favourite" : field == ItemField::Archived ? "soft_archived" : "protected";
    const std::int64_t v = field == ItemField::Rating ? value : (value ? 1 : 0);
    if (scope == Scope::Location)
    {
        if (field != ItemField::Favourite && field != ItemField::Protected) { rep.error = "rating, archive and labels belong to the audio, not to one file"; return rep; }
        const auto q = std::string ("INSERT INTO location_user (location, ") + col + ", updated_at) VALUES (?, ?, ?) ON CONFLICT (location) DO UPDATE SET " + col + " = excluded." + col + ", updated_at = excluded.updated_at";
        return locationEdit (rows, field == ItemField::Favourite ? "fav" : "prot", field == ItemField::Favourite && rows.size() > 1 && v,
                             [&] (const std::string& loc) { return ud_.db().run (q, { loc, v, nowMs() }); });
    }
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    std::set<std::string> done;
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        if (field != ItemField::Protected && (field == ItemField::Archived || rows.size() > 1) && value)
        {
            const auto prot = ud_.db().scalarInt ("SELECT protected FROM item_user WHERE pcm_id = ?", { now.pcmId }).value_or (0);
            if (prot) { rep.skipped.push_back ({ r.id, r.pcmId, "protected" }); continue; }
        }
        if (! done.insert (now.pcmId).second) { ++rep.ok; continue; }    // two copies of the same audio: one row
        const auto q = std::string ("INSERT INTO item_user (pcm_id, ") + col + ", updated_at) VALUES (?, ?, ?) ON CONFLICT (pcm_id) DO UPDATE SET " + col + " = excluded." + col + ", updated_at = excluded.updated_at";
        if (auto x = ud_.db().run (q, { now.pcmId, v, nowMs() }); ! x.ok) return failAll (rep, rows, x.message);   // Tx rolls back
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) return failAll (rep, rows, c.message);   // B3-18: rolled back - every item gets an outcome
    return rep;
}

AppModel::EditReport AppModel::tagItems (const std::vector<DiscoverRow>& rows, const std::string& tag, bool add, Scope scope)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (tag.empty() || tag.size() > 128) { rep.error = "tag must be 1..128 bytes"; return rep; }
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    if (add) if (auto r = ud_.db().run ("INSERT OR IGNORE INTO tags (name) VALUES (?)", { tag }); ! r.ok) { rep.error = r.message; return rep; }
    const auto tagId = ud_.db().scalarInt ("SELECT id FROM tags WHERE name = ?", { tag });
    if (! tagId) { if (! add) { rep.ok = (int) rows.size(); (void) tx.commit(); return rep; } rep.error = "tag"; return rep; }
    if (scope == Scope::Location)
    {
        if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; return rep; }    // the tag name itself; items below
        const auto id = *tagId;
        return locationEdit (rows, "tag:" + std::to_string (id), rows.size() > 1, [&] (const std::string& loc)
        { return add ? ud_.db().run ("INSERT OR IGNORE INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { id, loc })
                     : ud_.db().run ("DELETE FROM item_tags WHERE tag_id = ? AND scope = 'location' AND key = ?", { id, loc }); });
    }
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        if (rows.size() > 1 && ud_.db().scalarInt ("SELECT protected FROM item_user WHERE pcm_id = ?", { now.pcmId }).value_or (0))
        { rep.skipped.push_back ({ r.id, r.pcmId, "protected" }); continue; }
        auto x = add ? ud_.db().run ("INSERT OR IGNORE INTO item_tags (tag_id, scope, key) VALUES (?, 'pcm', ?)", { *tagId, now.pcmId })
                     : ud_.db().run ("DELETE FROM item_tags WHERE tag_id = ? AND scope = 'pcm' AND key = ?", { *tagId, now.pcmId });
        if (! x.ok) return failAll (rep, rows, x.message);
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) return failAll (rep, rows, c.message);   // B3-18: rolled back - every item gets an outcome
    return rep;
}

AppModel::EditReport AppModel::collectItems (const std::vector<DiscoverRow>& rows, const std::string& collection, bool add, Scope scope)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (collection.empty() || collection.size() > 128) { rep.error = "collection name must be 1..128 bytes"; return rep; }
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    {
        std::vector<store::Row> rr;
        if (! ud_.db().query ("SELECT smart_rule FROM collections WHERE name = ?", { collection }, rr).ok) { rep.error = "user data"; return rep; }
        if (! rr.empty() && ! str (rr[0][0]).empty()) { rep.error = "'" + collection + "' is a smart collection: its items come from its rule"; return rep; }
    }
    if (add) if (auto r = ud_.db().run ("INSERT OR IGNORE INTO collections (name, created_at) VALUES (?, ?)", { collection, nowMs() }); ! r.ok) { rep.error = r.message; return rep; }
    const auto cid = ud_.db().scalarInt ("SELECT id FROM collections WHERE name = ?", { collection });
    if (! cid) { if (! add) { rep.ok = (int) rows.size(); (void) tx.commit(); return rep; } rep.error = "collection"; return rep; }
    if (scope == Scope::Location)
    {
        if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; return rep; }
        const auto id = *cid;
        return locationEdit (rows, "collection:" + std::to_string (id), false, [&] (const std::string& loc)
        { return add ? ud_.db().run ("INSERT OR IGNORE INTO collection_items (collection_id, scope, key, added_at) VALUES (?, 'location', ?, ?)", { id, loc, nowMs() })
                     : ud_.db().run ("DELETE FROM collection_items WHERE collection_id = ? AND scope = 'location' AND key = ?", { id, loc }); });
    }
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        auto x = add ? ud_.db().run ("INSERT OR IGNORE INTO collection_items (collection_id, scope, key, added_at) VALUES (?, 'pcm', ?, ?)", { *cid, now.pcmId, nowMs() })
                     : ud_.db().run ("DELETE FROM collection_items WHERE collection_id = ? AND scope = 'pcm' AND key = ?", { *cid, now.pcmId });
        if (! x.ok) return failAll (rep, rows, x.message);
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) return failAll (rep, rows, c.message);   // B3-18: rolled back - every item gets an outcome
    return rep;
}

AppModel::EditReport AppModel::setLabel (const std::vector<DiscoverRow>& rows, const std::string& family, const std::string& role, const std::string& articulation)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (std::string e; ! organise::validLabel (family, role, articulation, e)) { rep.error = e; return rep; }
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        if (rows.size() > 1 && ud_.db().scalarInt ("SELECT protected FROM item_user WHERE pcm_id = ?", { now.pcmId }).value_or (0))
        { rep.skipped.push_back ({ r.id, r.pcmId, "protected" }); continue; }
        if (auto x = ud_.db().run ("INSERT INTO label_override (pcm_id, family, role, articulation, at) VALUES (?, ?, ?, ?, ?) ON CONFLICT (pcm_id) DO UPDATE SET "
                                   "family = excluded.family, role = excluded.role, articulation = excluded.articulation, at = excluded.at",
                                   { now.pcmId, family, role, articulation.empty() ? store::Value() : store::Value (articulation), nowMs() }); ! x.ok) return failAll (rep, rows, x.message);
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) return failAll (rep, rows, c.message);   // B3-18: rolled back - every item gets an outcome
    if (rep.ok) { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }   // B3-03: the family partition follows your labels
    return rep;
}

AppModel::EditReport AppModel::clearLabel (const std::vector<DiscoverRow>& rows)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        if (auto x = ud_.db().run ("DELETE FROM label_override WHERE pcm_id = ?", { now.pcmId }); ! x.ok) return failAll (rep, rows, x.message);
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) return failAll (rep, rows, c.message);   // B3-18: rolled back - every item gets an outcome
    if (rep.ok) { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }   // B3-03: the family partition follows your labels
    return rep;
}

AppModel::ItemLabel AppModel::labelOf (const DiscoverRow& row)
{
    ItemLabel L;
    if (closed_.load()) return L;
    std::vector<store::Row> o;
    if (! row.pcmId.empty() && ud_.db().query ("SELECT family, role, articulation FROM label_override WHERE pcm_id = ?", { row.pcmId }, o).ok && ! o.empty())
    { L.family = str (o[0][0]); L.role = str (o[0][1]); L.articulation = str (o[0][2]); L.evidence = "your label"; L.overridden = true; return L; }
    std::vector<store::Row> x;
    // a row's rel_path never changes (a move is a new row), so the lexicon version alone says whether the label is current
    // (L-P7: the path is not stored twice)
    if (discover_.query ("SELECT label_family, label_role, label_art, label_evidence, label_ver FROM files WHERE id = ?", { row.id }, x).ok && ! x.empty()
        && std::holds_alternative<std::int64_t> (x[0][4]) && std::get<std::int64_t> (x[0][4]) == organise::kLexiconVersion)
    { L.family = str (x[0][0]); L.role = str (x[0][1]); L.articulation = str (x[0][2]); L.evidence = str (x[0][3]); return L; }
    const auto p = organise::labelFromPath (row.rel);             // not labelled in the index yet: computed the same way
    L.family = p.family; L.role = p.role; L.articulation = p.articulation; L.evidence = p.evidence;
    return L;
}

std::vector<organise::GroupItem> AppModel::groupItems (const std::vector<DiscoverRow>& rows)
{
    std::vector<organise::GroupItem> out;
    if (closed_.load()) return out;
    for (auto& r : rows)
    {
        std::vector<store::Row> x;
        if (! discover_.query ("SELECT f.rel_path, f.pcm_id, f.content_hash, c.json FROM files f LEFT JOIN container_facts c ON c.content_hash = f.content_hash"
                               " WHERE f.id = ? AND f.state = 'present' AND f.pcm_id = ?", { r.id, r.pcmId }, x).ok || x.empty()) continue;
        organise::GroupItem g; g.id = r.id; g.rel = str (x[0][0]); g.pcmId = str (x[0][1]); g.contentHash = str (x[0][2]);
        const auto L = labelOf (r); g.family = L.family; g.role = L.role; g.articulation = L.articulation;
        mj::Value f; std::string e;
        if (! str (x[0][3]).empty() && mj::parse (str (x[0][3]), f, e))
        {
            g.rate = f.get ("rate").type == mj::Type::Real ? f.get ("rate").d : (double) f.get ("rate").i;
            g.channels = (int) f.get ("channels").i; g.frames = f.get ("frames").i;
            for (auto& v : f.get ("rms_u").a) g.rms = std::max (g.rms, (double) v.i / 1e6);
            for (auto& v : f.get ("peak").a) g.peak = std::max (g.peak, v.type == mj::Type::Real ? v.d : (double) v.i);
            const auto& sm = f.get ("sampler");
            if (sm.type == mj::Type::Object)
            {
                if (sm.get ("root_note").type == mj::Type::Int) g.rootNote = (int) sm.get ("root_note").i;
                if (sm.get ("key_range").a.size() == 2) { g.keyLo = (int) sm.get ("key_range").a[0].i; g.keyHi = (int) sm.get ("key_range").a[1].i; }
                if (sm.get ("vel_range").a.size() == 2) { g.velLo = (int) sm.get ("vel_range").a[0].i; g.velHi = (int) sm.get ("vel_range").a[1].i; }
                g.loops = (int) sm.get ("loops").a.size();
            }
        }
        out.push_back (std::move (g));
    }
    return out;
}

int AppModel::relabel (int maxRows)
{
    if (closed_.load()) return 0;
    std::vector<store::Row> rows;
    if (! idx_.db().query ("SELECT id, rel_path FROM files WHERE label_ver IS NOT ? LIMIT ?", { (std::int64_t) organise::kLexiconVersion, (std::int64_t) maxRows }, rows).ok)
        return 0;
    if (rows.empty()) return 0;
    store::Db::Tx tx (idx_.db());
    if (! tx.active()) return 0;
    for (auto& r : rows)
    {
        const auto rel = str (r[1]);
        const auto L = organise::labelFromPath (rel);
        if (! idx_.db().run ("UPDATE files SET label_family = ?, label_role = ?, label_art = ?, label_evidence = ?, label_path = NULL, label_ver = ? WHERE id = ?",
                             { L.family, L.role, L.articulation, L.evidence, (std::int64_t) organise::kLexiconVersion, r[0] }).ok) return 0;
    }
    return tx.commit().ok ? (int) rows.size() : 0;
}

// ------------------------------------------------------------------------------------------------- named rules
bool AppModel::saveSmartCollection (const std::string& name, const std::string& rule, std::string& error)
{
    if (closed_.load()) { error = "closed"; return false; }
    organise::Term t;
    if (name.empty() || name.size() > 128) { error = "name must be 1..128 bytes"; return false; }
    if (! organise::parseRule (rule, t, error)) return false;
    auto r = ud_.db().run ("INSERT INTO collections (name, smart_rule, created_at) VALUES (?, ?, ?) ON CONFLICT (name) DO UPDATE SET smart_rule = excluded.smart_rule "
                           "WHERE collections.smart_rule IS NOT NULL", { name, rule, nowMs() });
    if (! r.ok) { error = r.message; return false; }
    if (ud_.db().scalarInt ("SELECT count(*) FROM collections WHERE name = ? AND smart_rule = ?", { name, rule }).value_or (0) != 1)
    { error = "'" + name + "' is an ordinary collection"; return false; }
    return true;
}

bool AppModel::saveSearch (const std::string& name, const std::string& rule, std::string& error)
{
    if (closed_.load()) { error = "closed"; return false; }
    organise::Term t;
    if (name.empty() || name.size() > 128) { error = "name must be 1..128 bytes"; return false; }
    if (! organise::parseRule (rule, t, error)) return false;
    auto r = ud_.db().run ("INSERT INTO saved_searches (name, query, created_at) VALUES (?, ?, ?) ON CONFLICT (name) DO UPDATE SET query = excluded.query", { name, rule, nowMs() });
    if (! r.ok) { error = r.message; return false; }
    return true;
}

std::vector<AppModel::NamedRule> AppModel::smartCollections()
{
    std::vector<NamedRule> out; std::vector<store::Row> rows;
    if (closed_.load() || ! ud_.db().query ("SELECT name, smart_rule FROM collections WHERE smart_rule IS NOT NULL ORDER BY name", {}, rows).ok) return out;
    for (auto& r : rows) out.push_back ({ str (r[0]), str (r[1]), true });
    return out;
}

std::vector<AppModel::NamedRule> AppModel::savedSearches()
{
    std::vector<NamedRule> out; std::vector<store::Row> rows;
    if (closed_.load() || ! ud_.db().query ("SELECT name, query FROM saved_searches ORDER BY name", {}, rows).ok) return out;
    for (auto& r : rows) out.push_back ({ str (r[0]), str (r[1]), false });
    return out;
}
} // namespace sld::app
