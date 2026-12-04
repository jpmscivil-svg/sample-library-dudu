// L0c C3 Organise (design D2 4.2/4.3; review B1-05/-10/-18/-19): ratings, favourites, tags, collections, archive,
// protect, label overrides, smart collections and saved searches - all user-data rows; nothing touches a file.
#include "AppModel.h"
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
std::string placeholders (std::size_t n) { std::string s; for (std::size_t i = 0; i < n; ++i) s += i ? ",?" : "?"; return s; }
const char* kInSet = "(SELECT value FROM json_each(?))";
} // namespace

// ------------------------------------------------------------------------------------------------- key sets (phase 1)
bool AppModel::userSet (const std::string& sql, const store::Row& args, std::string& jsonOut, std::string& error)
{
    std::vector<store::Row> rows;
    if (auto r = ud_.db().query (sql + " LIMIT " + std::to_string (kMaxKeySet + 1), args, rows); ! r.ok) { error = "user data: " + r.message; return false; }
    if (rows.size() > kMaxKeySet) { error = "rule_too_broad: a user-data term matches more than " + std::to_string (kMaxKeySet) + " items - narrow the rule"; return false; }
    mj::Value a = mj::Value::array();
    for (auto& r : rows) a.a.push_back (mj::Value::string (str (r[0])));
    jsonOut = mj::write (a);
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
                if (fd != "archived") { s += " OR (f.root_id || ':' || f.rel_path) IN " + std::string (kInSet); args.push_back (loc); }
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


AppModel::EditReport AppModel::setItemField (const std::vector<DiscoverRow>& rows, ItemField field, int value)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (field == ItemField::Rating && (value < 0 || value > 5)) { rep.error = "rating must be 0..5"; return rep; }
    const char* col = field == ItemField::Rating ? "rating" : field == ItemField::Favourite ? "favourite" : field == ItemField::Archived ? "soft_archived" : "protected";
    const std::int64_t v = field == ItemField::Rating ? value : (value ? 1 : 0);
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
        if (auto x = ud_.db().run (q, { now.pcmId, v, nowMs() }); ! x.ok) { rep.error = x.message; return rep; }   // Tx rolls back
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; rep.ok = 0; }
    return rep;
}

AppModel::EditReport AppModel::tagItems (const std::vector<DiscoverRow>& rows, const std::string& tag, bool add)
{
    EditReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (tag.empty() || tag.size() > 128) { rep.error = "tag must be 1..128 bytes"; return rep; }
    store::Db::Tx tx (ud_.db());
    if (! tx.active()) { rep.error = tx.beginResult().message; return rep; }
    if (add) if (auto r = ud_.db().run ("INSERT OR IGNORE INTO tags (name) VALUES (?)", { tag }); ! r.ok) { rep.error = r.message; return rep; }
    const auto tagId = ud_.db().scalarInt ("SELECT id FROM tags WHERE name = ?", { tag });
    if (! tagId) { if (! add) { rep.ok = (int) rows.size(); (void) tx.commit(); return rep; } rep.error = "tag"; return rep; }
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        if (rows.size() > 1 && ud_.db().scalarInt ("SELECT protected FROM item_user WHERE pcm_id = ?", { now.pcmId }).value_or (0))
        { rep.skipped.push_back ({ r.id, r.pcmId, "protected" }); continue; }
        auto x = add ? ud_.db().run ("INSERT OR IGNORE INTO item_tags (tag_id, scope, key) VALUES (?, 'pcm', ?)", { *tagId, now.pcmId })
                     : ud_.db().run ("DELETE FROM item_tags WHERE tag_id = ? AND scope = 'pcm' AND key = ?", { *tagId, now.pcmId });
        if (! x.ok) { rep.error = x.message; return rep; }
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; rep.ok = 0; }
    return rep;
}

AppModel::EditReport AppModel::collectItems (const std::vector<DiscoverRow>& rows, const std::string& collection, bool add)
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
    for (auto& r : rows)
    {
        ResolvedRow now;
        if (auto why = resolveRow (r, now); ! why.empty()) { rep.skipped.push_back ({ r.id, r.pcmId, why }); continue; }
        auto x = add ? ud_.db().run ("INSERT OR IGNORE INTO collection_items (collection_id, scope, key, added_at) VALUES (?, 'pcm', ?, ?)", { *cid, now.pcmId, nowMs() })
                     : ud_.db().run ("DELETE FROM collection_items WHERE collection_id = ? AND scope = 'pcm' AND key = ?", { *cid, now.pcmId });
        if (! x.ok) { rep.error = x.message; return rep; }
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; rep.ok = 0; }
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
                                   { now.pcmId, family, role, articulation.empty() ? store::Value() : store::Value (articulation), nowMs() }); ! x.ok) { rep.error = x.message; return rep; }
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; rep.ok = 0; }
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
        if (auto x = ud_.db().run ("DELETE FROM label_override WHERE pcm_id = ?", { now.pcmId }); ! x.ok) { rep.error = x.message; return rep; }
        ++rep.ok;
    }
    if (auto c = tx.commit(); ! c.ok) { rep.error = c.message; rep.ok = 0; }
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
    if (discover_.query ("SELECT label_family, label_role, label_art, label_evidence, label_ver, label_path, rel_path FROM files WHERE id = ?", { row.id }, x).ok && ! x.empty()
        && std::holds_alternative<std::int64_t> (x[0][4]) && std::get<std::int64_t> (x[0][4]) == organise::kLexiconVersion && str (x[0][5]) == str (x[0][6]))
    { L.family = str (x[0][0]); L.role = str (x[0][1]); L.articulation = str (x[0][2]); L.evidence = str (x[0][3]); return L; }
    const auto p = organise::labelFromPath (row.rel);             // not labelled in the index yet: computed the same way
    L.family = p.family; L.role = p.role; L.articulation = p.articulation; L.evidence = p.evidence;
    return L;
}

int AppModel::relabel (int maxRows)
{
    if (closed_.load()) return 0;
    std::vector<store::Row> rows;
    if (! idx_.db().query ("SELECT id, rel_path FROM files WHERE label_ver != ? OR label_path IS NOT rel_path LIMIT ?", { (std::int64_t) organise::kLexiconVersion, (std::int64_t) maxRows }, rows).ok)
        return 0;
    if (rows.empty()) return 0;
    store::Db::Tx tx (idx_.db());
    if (! tx.active()) return 0;
    for (auto& r : rows)
    {
        const auto rel = str (r[1]);
        const auto L = organise::labelFromPath (rel);
        if (! idx_.db().run ("UPDATE files SET label_family = ?, label_role = ?, label_art = ?, label_evidence = ?, label_path = ?, label_ver = ? WHERE id = ?",
                             { L.family, L.role, L.articulation, L.evidence, rel, (std::int64_t) organise::kLexiconVersion, r[0] }).ok) return 0;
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
