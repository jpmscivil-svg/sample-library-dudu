// L0b WP3: see Follow.h
#include "Follow.h"
#include <algorithm>
#include <limits>
#include "util/MiniJson.h"
#include <chrono>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace sld::scan
{
namespace
{
using store::Row;
using store::Value;
std::int64_t asInt (const Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : 0; }
bool isNull (const Value& v) { return std::holds_alternative<std::monostate> (v); }
std::string asText (const Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); }
std::int64_t wallMs() { return (std::int64_t) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::system_clock::now().time_since_epoch()).count(); }
mj::Value val (const Value& v)
{
    if (std::holds_alternative<std::int64_t> (v)) return mj::Value::integer (std::get<std::int64_t> (v));
    if (std::holds_alternative<std::string> (v)) return mj::Value::string (std::get<std::string> (v));
    if (std::holds_alternative<double> (v)) return mj::Value::real (std::get<double> (v));
    return mj::Value();
}
Value back (const mj::Value& v)
{
    if (v.type == mj::Type::Int) return Value { v.i };
    if (v.type == mj::Type::String) return Value { v.s };
    if (v.type == mj::Type::Real) return Value { v.d };
    return Value {};
}

// everything location-scoped at `loc`, as JSON; empty object if there is nothing
store::DbResult collect (store::Db& db, const std::string& loc, mj::Value& out, bool& any)
{
    out = mj::Value::object(); any = false;
    std::vector<Row> lu, ci, it;
    if (auto r = db.query ("SELECT favourite, protected, updated_at FROM location_user WHERE location = ?", { loc }, lu); ! r.ok) return r;
    if (auto r = db.query ("SELECT collection_id, added_at FROM collection_items WHERE scope = 'location' AND key = ? ORDER BY collection_id", { loc }, ci); ! r.ok) return r;
    if (auto r = db.query ("SELECT tag_id FROM item_tags WHERE scope = 'location' AND key = ? ORDER BY tag_id", { loc }, it); ! r.ok) return r;
    if (! lu.empty()) { mj::Value o = mj::Value::object(); o.set ("favourite", val (lu[0][0])); o.set ("protected", val (lu[0][1])); o.set ("updated_at", val (lu[0][2])); out.set ("location_user", o); any = true; }
    mj::Value ca = mj::Value::array(); for (auto& r : ci) { mj::Value o = mj::Value::object(); o.set ("collection_id", val (r[0])); o.set ("added_at", val (r[1])); ca.a.push_back (o); }
    mj::Value ta = mj::Value::array(); for (auto& r : it) ta.a.push_back (val (r[0]));
    if (! ca.a.empty() || ! ta.a.empty()) any = true;
    out.set ("collections", ca); out.set ("tags", ta);
    return {};
}
store::DbResult remove (store::Db& db, const std::string& loc)
{
    if (auto r = db.run ("DELETE FROM location_user WHERE location = ?", { loc }); ! r.ok) return r;
    if (auto r = db.run ("DELETE FROM collection_items WHERE scope = 'location' AND key = ?", { loc }); ! r.ok) return r;
    return db.run ("DELETE FROM item_tags WHERE scope = 'location' AND key = ?", { loc });
}
store::DbResult restore (store::Db& db, const std::string& loc, const mj::Value& p)
{
    const auto& lu = p.get ("location_user");
    if (lu.type == mj::Type::Object)   // N20 R8-01: merged - a flag already set stays set (nothing is taken away)
        if (auto r = db.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, ?, ?, ?)"
                             " ON CONFLICT (location) DO UPDATE SET favourite = max (favourite, excluded.favourite), protected = max (protected, excluded.protected),"
                             " updated_at = max (updated_at, excluded.updated_at)",
                             { loc, back (lu.get ("favourite")), back (lu.get ("protected")), back (lu.get ("updated_at")) }); ! r.ok) return r;
    for (auto& c : p.get ("collections").a)   // a collection deleted meanwhile is simply not restored
        if (auto r = db.run ("INSERT OR IGNORE INTO collection_items (collection_id, scope, key, added_at) SELECT ?, 'location', ?, ? WHERE EXISTS (SELECT 1 FROM collections WHERE id = ?)",
                             { back (c.get ("collection_id")), loc, back (c.get ("added_at")), back (c.get ("collection_id")) }); ! r.ok) return r;
    for (auto& t : p.get ("tags").a)
        if (auto r = db.run ("INSERT OR IGNORE INTO item_tags (tag_id, scope, key) SELECT ?, 'location', ? WHERE EXISTS (SELECT 1 FROM tags WHERE id = ?)", { back (t), loc, back (t) }); ! r.ok) return r;
    // N20 R6: a replaced offer carries its uncertain rows nested; accepting the offer restores them as well
    if (const auto& u = p.get ("uncertain"); u.type == mj::Type::Object) return restore (db, loc, u);
    return {};
}
store::DbResult offer (store::Db& db, const std::string& loc, const std::string& reason, const Value& oldHash, const Value& oldPcm, const mj::Value& payload)
{
    return db.run ("INSERT INTO reattach_offers (location, reason, old_content_hash, old_pcm_id, payload, created_at) VALUES (?, ?, ?, ?, ?, ?)",
                   { loc, reason, oldHash, oldPcm, mj::write (payload), wallMs() });
}
// N20 R6-01/02/06 (replaces R5-02's time split): ALL of a replaced location's data leaves the location (nothing is
// ever kept on the new file by a guess). It is split by certainty, using only this machine's clock: rows the owner last
// changed BEFORE the library last checked the departed item there (oldCheckedAt) certainly belong to it; rows changed
// since - or rows of a location never checked (0/NULL) when an edit record exists - are "uncertain" (they may have been
// made on the new file). Rows with no edit record (made before the edit log existed, restored, or moved here by the app)
// count as certain. The favourite/protected row is one unit: if it changed since the check, all of it is uncertain.
// N20 R8-01 (replaces R7-03's "made on the new file" class): until index events are applied the library still shows
// the departed item at this location, so an owner edit made since the last check - even after the scan committed - is
// UNCERTAIN, never assumed to be about the new file. Favourite and protected are judged separately (edit kinds 'fav' and
// 'prot'; a legacy 'user' record counts for both), so a checked flag is never made uncertain by editing the other one.
store::DbResult takeDeparted (store::Db& db, const std::string& loc, const Value& oldCheckedAt, const mj::Value& all, mj::Value& certain, mj::Value& uncertain, bool& anyCertain, bool& anyUncertain)
{
    certain = mj::Value::object(); uncertain = mj::Value::object(); anyCertain = false; anyUncertain = false;
    const std::int64_t checked = isNull (oldCheckedAt) ? 0 : asInt (oldCheckedAt);
    auto unsure = [&] (std::initializer_list<const char*> kinds, std::int64_t ref) -> bool
    {
        for (auto* k : kinds)
        {
            std::vector<Row> x;
            if (! db.query ("SELECT at FROM location_edits WHERE location = ? AND kind = ? AND ref = ?", { loc, std::string (k), ref }, x).ok) return true;
            if (! x.empty() && asInt (x[0][0]) >= checked) return true;  // changed (or removed) since the last check
        }
        return false;                                                   // no owner edit since: certain
    };
    const auto& lu = all.get ("location_user");
    if (lu.type == mj::Type::Object)
    {
        const bool favU = unsure ({ "fav", "user" }, 0), protU = unsure ({ "prot", "user" }, 0);
        const auto fav = lu.get ("favourite"), prot = lu.get ("protected");
        auto part = [&] (bool takeFav, bool takeProt)
        {
            mj::Value o = mj::Value::object();
            o.set ("favourite", takeFav ? fav : mj::Value::integer (0)); o.set ("protected", takeProt ? prot : mj::Value::integer (0)); o.set ("updated_at", lu.get ("updated_at"));
            return o;
        };
        auto nonzero = [] (const mj::Value& v) { return v.type == mj::Type::Int && v.i != 0; };
        if ((! favU && nonzero (fav)) || (! protU && nonzero (prot))) { certain.set ("location_user", part (! favU, ! protU)); anyCertain = true; }
        if ((favU && nonzero (fav)) || (protU && nonzero (prot))) { uncertain.set ("location_user", part (favU, protU)); anyUncertain = true; }
    }
    mj::Value cc = mj::Value::array(), uc = mj::Value::array(), ct = mj::Value::array(), ut = mj::Value::array();
    for (auto& c : all.get ("collections").a) { if (unsure ({ "collection" }, c.get ("collection_id").i)) { uc.a.push_back (c); anyUncertain = true; } else { cc.a.push_back (c); anyCertain = true; } }
    for (auto& t : all.get ("tags").a) { if (unsure ({ "tag" }, t.i)) { ut.a.push_back (t); anyUncertain = true; } else { ct.a.push_back (t); anyCertain = true; } }
    certain.set ("collections", cc); certain.set ("tags", ct);
    uncertain.set ("collections", uc); uncertain.set ("tags", ut);
    return remove (db, loc);                                            // all of it leaves the location
}

// 2. moved (N20 R2-01: swaps and chains): every source is taken first, then every target is filled, then the pending offers
// meant for a moved file follow it. Called with whole CLOSED components (design v2 4.2): moves that share a location are
// always in one call, so this is exactly what one call for the scan's whole set of moves did.
store::DbResult applyMoves (store::Db& u, const std::string& instS, const std::vector<Row>& rows, FollowReport& out)
{
    struct Move { std::string from, to; mj::Value data, uncertain, fromNewContent; bool any = false, anyUncertain = false; const Row* e = nullptr; std::int64_t offerId = 0; };
    std::vector<Move> moves;
    for (auto& e : rows)
    {
        if (asText (e[1]) != "moved") continue;
        Move m; m.from = asText (e[4]) + ":" + asText (e[5]); m.to = asText (e[2]) + ":" + asText (e[3]); m.e = &e;
        if (! isNull (e[10]))
        {   // N20 R3-02 / R4-01: the departed item of a replaced location: its data is exactly the offer made by the replaced
            // event this move continues (if the owner has not accepted or dismissed it) - never the live data at `from`
            const std::string want = instS + ":" + std::to_string (asInt (e[10]));
            std::vector<Row> o;
            if (auto r = u.query ("SELECT id, payload FROM reattach_offers WHERE location = ? AND reason = 'replaced' ORDER BY id", { m.from }, o); ! r.ok) return r;
            for (auto& x : o)
            {
                mj::Value pl; std::string perr;
                if (! mj::parse (asText (x[1]), pl, perr)) continue;                 // unreadable: never taken
                if (pl.get ("source_event").type != mj::Type::String || pl.get ("source_event").s != want) continue;
                m.data = pl; m.any = true; m.offerId = asInt (x[0]);
                m.fromNewContent = pl.get ("for_content");                    // the new file at `from`
                // N20 R6: only the CERTAIN rows follow the departed item; the uncertain ones are offered, never applied
                if (const auto& un = pl.get ("uncertain"); un.type == mj::Type::Object)
                {
                    m.uncertain = un; m.anyUncertain = true;
                    mj::Value rest = mj::Value::object();
                    for (auto& kv : pl.o) if (kv.first != "uncertain" && kv.first != "for_content") rest.o.push_back (kv);
                    m.data = std::move (rest);
                }
                break;
            }
        }
        else if (auto r = collect (u, m.from, m.data, m.any); ! r.ok) return r;
        moves.push_back (std::move (m));
    }
    for (auto& m : moves)
    {
        if (! m.any) continue;
        if (m.offerId) { if (auto r = u.run ("DELETE FROM reattach_offers WHERE id = ?", { m.offerId }); ! r.ok) return r; }
        else if (auto r = remove (u, m.from); ! r.ok) return r;
    }
    for (auto& m : moves)
    {
        ++out.moved;
        if (! m.any) continue;
        if (m.anyUncertain)
        {   // N20 R9-04: uncertain rows are offered to BOTH candidates (bound to their file's content; accepting one
            // withdraws the other)
            const std::string group = instS + ":" + std::to_string (asInt ((*m.e)[0])) + ":uncertain";
            mj::Value atTo = m.uncertain, atFrom = m.uncertain;
            atTo.set ("for_content", val ((*m.e)[13])); atTo.set ("group", mj::Value::string (group));
            atFrom.set ("for_content", m.fromNewContent); atFrom.set ("group", mj::Value::string (group));
            if (auto r = offer (u, m.to, "edited_since_last_check (changed after the library last checked " + m.from + "; this file was there then)", (*m.e)[6], (*m.e)[7], atTo); ! r.ok) return r;
            if (auto r = offer (u, m.from, "edited_since_last_check (changed after the library last checked this location; the earlier file there is now "
                                + m.to + ")", (*m.e)[6], (*m.e)[7], atFrom); ! r.ok) return r;
            out.offers += 2;
            const auto& d = m.data;
            if (d.get ("location_user").type != mj::Type::Object && d.get ("collections").a.empty() && d.get ("tags").a.empty()) continue;   // nothing certain
        }
        mj::Value existing; bool anyExisting = false;
        if (auto r = collect (u, m.to, existing, anyExisting); ! r.ok) return r;
        if (anyExisting)
        {   // the target has its own location data: nothing is overwritten
            mj::Value cd = m.data; cd.set ("for_content", val ((*m.e)[13]));
            if (auto r = offer (u, m.to, "move_conflict (from " + m.from + ")", (*m.e)[6], (*m.e)[7], cd); ! r.ok) return r;
            ++out.conflicts; ++out.offers;
        }
        else if (auto r = restore (u, m.to, m.data); ! r.ok) return r;
    }
    // N20 R9-04 / R10-05: pending offers meant for a file that moved follow it - decided from a SNAPSHOT taken before any
    // offer is relocated (a component is closed under shared locations, so its snapshot is the scan's snapshot)
    std::vector<std::pair<std::int64_t, std::string>> relocate;
    for (auto& m : moves)
    {
        std::vector<Row> po;
        if (auto r = u.query ("SELECT id, payload FROM reattach_offers WHERE location = ?", { m.from }, po); ! r.ok) return r;
        for (auto& x : po)
        {
            mj::Value pl; std::string pe;
            if (! mj::parse (asText (x[1]), pl, pe)) continue;
            if (pl.get ("for_content").type == mj::Type::String && ! isNull ((*m.e)[13]) && pl.get ("for_content").s == asText ((*m.e)[13]))
                relocate.push_back ({ asInt (x[0]), m.to });
        }
    }
    for (auto& [id, to] : relocate)
        if (auto r = u.run ("UPDATE reattach_offers SET location = ? WHERE id = ?", { to, id }); ! r.ok) return r;
    return {};
}
} // namespace

namespace
{
const std::string kCols = "SELECT id, kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, scan_root, generation, from_event, old_checked_at, at, new_content_hash FROM index_events";
std::string unitKeyOf (const Row& e) { return (isNull (e[8]) ? asText (e[2]) : asText (e[8])) + "\x1f" + std::to_string (asInt (e[9])); }

// the applied marker and the cursor of the unit in progress, as stored (read inside or outside a batch)
struct ApplyState
{
    std::int64_t last = 0;                 // events <= last are applied
    std::string markerRaw, cursorRaw;      // the rows as stored (compare-and-swap)
    bool cursor = false, foreignCursor = false;
    std::int64_t lo = 0, hi = 0, pos = 0;  // the unit [lo, hi]; pos: last event id (R/A) or last component's first id (M)
    char phase = 'R';
    bool operator== (const ApplyState& o) const { return markerRaw == o.markerRaw && cursorRaw == o.cursorRaw; }
};
bool parseInts (const std::string& v, std::vector<std::string>& parts, size_t n)
{
    parts.clear(); size_t at = 0;
    for (;;) { const auto c = v.find (':', at); parts.push_back (v.substr (at, c == std::string::npos ? std::string::npos : c - at)); if (c == std::string::npos) break; at = c + 1; }
    return parts.size() == n;
}
bool toInt (const std::string& t, std::int64_t& v)
{
    if (t.empty() || t.size() > 18 || t.find_first_not_of ("0123456789") != std::string::npos) return false;
    v = std::stoll (t); return true;
}
store::DbResult readState (store::Db& u, const std::string& inst, ApplyState& s)
{
    s = {};
    std::vector<Row> st;
    if (auto r = u.query ("SELECT key, value FROM settings WHERE key IN ('index_events_applied', 'index_events_progress')", {}, st); ! r.ok) return r;
    for (auto& row : st) (asText (row[0]) == "index_events_applied" ? s.markerRaw : s.cursorRaw) = asText (row[1]);
    if (! s.markerRaw.empty())
    {   // "<index_instance>:<last id>"; N20 R19 (note 5): a malformed marker is refused (never "apply everything again")
        const auto c = s.markerRaw.find (':');
        if (c != std::string::npos && s.markerRaw.substr (0, c) == inst && ! toInt (s.markerRaw.substr (c + 1), s.last)) return { false, 0, "index_events_marker_unreadable" };
    }
    if (! s.cursorRaw.empty())
    {   // "<index_instance>:<lo>:<hi>:<phase>:<pos>"
        std::vector<std::string> p;
        if (! parseInts (s.cursorRaw, p, 5)) return { false, 0, "index_events_progress_unreadable" };
        if (p[0] != inst) { s.foreignCursor = true; return {}; }       // a rebuilt index: its events start afresh
        if (! toInt (p[1], s.lo) || ! toInt (p[2], s.hi) || ! toInt (p[4], s.pos) || p[3].size() != 1 || std::string ("RAM").find (p[3][0]) == std::string::npos
            || s.lo <= s.last || s.hi < s.lo || s.pos < s.lo - 1 || s.pos > s.hi)
            return { false, 0, "index_events_progress_unreadable" };
        s.cursor = true; s.phase = p[3][0];
    }
    return {};
}

// moves of one unit in closed components: moves that share a location (exact "<root>:<rel>") are one component
struct MovePlan
{
    std::int64_t lo = -1, hi = -1;
    std::vector<std::vector<std::int64_t>> comps;      // ids, ascending; components ordered by their first id
    std::vector<std::int64_t> firstIds;
};
store::DbResult planMoves (store::Db& ix, std::int64_t lo, std::int64_t hi, MovePlan& mp)
{
    mp = {}; mp.lo = lo; mp.hi = hi;
    std::vector<Row> mv;
    if (auto r = ix.query ("SELECT id, from_root_id || ':' || from_rel_path, root_id || ':' || rel_path FROM index_events WHERE id >= ? AND id <= ? AND kind = 'moved' ORDER BY id", { lo, hi }, mv); ! r.ok) return r;
    std::unordered_map<std::string, int> at; std::vector<int> parent;
    auto node = [&] (const std::string& k) { auto [it, fresh] = at.try_emplace (k, (int) parent.size()); if (fresh) parent.push_back ((int) parent.size()); return it->second; };
    std::function<int (int)> find = [&] (int x) { while (parent[(size_t) x] != x) { parent[(size_t) x] = parent[(size_t) parent[(size_t) x]]; x = parent[(size_t) x]; } return x; };
    std::vector<int> fromNode; fromNode.reserve (mv.size());
    for (auto& m : mv)
    {
        const int a = node (asText (m[1])), b = node (asText (m[2]));
        const int ra = find (a), rb = find (b); if (ra != rb) parent[(size_t) std::max (ra, rb)] = std::min (ra, rb);
        fromNode.push_back (a);
    }
    std::unordered_map<int, size_t> compOf;
    for (size_t i = 0; i < mv.size(); ++i)
    {
        const int root = find (fromNode[i]);
        auto [it, fresh] = compOf.try_emplace (root, mp.comps.size());
        if (fresh) mp.comps.emplace_back();
        mp.comps[it->second].push_back (asInt (mv[i][0]));            // ids ascending: components appear by first id
    }
    for (auto& c : mp.comps) mp.firstIds.push_back (c.front());
    return {};
}

// one batch, planned from the index before the user-data store is locked
struct Step { char kind; std::vector<Row> rows; };                    // 'R' / 'A': events; 'M': the moves of whole components
struct BatchPlan
{
    std::vector<Step> steps;
    std::int64_t events = 0;
    std::string marker, cursor;                                         // the state the batch commits ("" cursor: deleted)
};
store::DbResult unitEnd (store::Db& ix, std::int64_t lo, std::int64_t& hi)
{   // the maximal run of consecutive events of the scan that made event `lo`
    std::vector<Row> first;
    if (auto r = ix.query (kCols + " WHERE id = ?", { lo }, first); ! r.ok) return r;
    if (first.empty()) return { false, 0, "index_event_missing" };
    const auto& e = first[0];
    const auto root = isNull (e[8]) ? asText (e[2]) : asText (e[8]);
    auto other = ix.scalarInt ("SELECT min (id) FROM index_events WHERE id > ? AND NOT (coalesce (scan_root, root_id) = ? AND generation = ?)", { lo, root, asInt (e[9]) });
    if (other) { auto h = ix.scalarInt ("SELECT max (id) FROM index_events WHERE id < ?", { *other }); hi = h.value_or (lo); }
    else { auto h = ix.scalarInt ("SELECT max (id) FROM index_events"); hi = h.value_or (lo); }
    return {};
}
store::DbResult loadRows (store::Db& ix, const std::vector<std::int64_t>& ids, std::vector<Row>& out)
{
    out.clear(); if (ids.empty()) return {};
    std::vector<std::int64_t> s (ids); std::sort (s.begin(), s.end());
    if (s.back() - s.front() + 1 <= (std::int64_t) s.size() * 4)
    {   // dense: one range read, filtered
        std::vector<Row> all;
        if (auto r = ix.query (kCols + " WHERE id >= ? AND id <= ? ORDER BY id", { s.front(), s.back() }, all); ! r.ok) return r;
        size_t k = 0;
        for (auto& row : all) { while (k < s.size() && s[k] < asInt (row[0])) ++k; if (k < s.size() && s[k] == asInt (row[0])) out.push_back (std::move (row)); }
    }
    else
        for (auto id : s) { std::vector<Row> one; if (auto r = ix.query (kCols + " WHERE id = ?", { id }, one); ! r.ok) return r; for (auto& x : one) out.push_back (std::move (x)); }
    if (out.size() != s.size()) return { false, 0, "index_event_missing" };
    return {};
}
store::DbResult planBatch (store::Db& ix, const std::string& inst, const ApplyState& s, std::int64_t budget, MovePlan& mp, BatchPlan& bp)
{
    bp = {};
    std::int64_t last = s.last, lo = 0, hi = 0, pos = 0; char phase = 'R';
    if (s.cursor) { lo = s.lo; hi = s.hi; pos = s.pos; phase = s.phase; }
    for (;;)
    {
        if (lo == 0)
        {   // the next unit
            auto next = ix.scalarInt ("SELECT min (id) FROM index_events WHERE id > ?", { last });
            if (! next) break;
            lo = *next; if (auto r = unitEnd (ix, lo, hi); ! r.ok) return r;
            pos = lo - 1; phase = 'R';
        }
        bool unitDone = false;
        while (budget > 0 && ! unitDone)
        {
            if (phase == 'R' || phase == 'A')
            {
                Step st { phase, {} };
                if (auto r = ix.query (kCols + " WHERE id > ? AND id <= ? AND kind = ? ORDER BY id LIMIT ?", { pos, hi, std::string (phase == 'R' ? "replaced" : "ambiguous"), budget }, st.rows); ! r.ok) return r;
                if (! st.rows.empty()) { pos = asInt (st.rows.back()[0]); budget -= (std::int64_t) st.rows.size(); bp.events += (std::int64_t) st.rows.size(); bp.steps.push_back (std::move (st)); }
                if (budget > 0) { phase = phase == 'R' ? 'A' : 'M'; pos = lo - 1; }   // this phase has nothing more
            }
            else
            {
                if (mp.lo != lo || mp.hi != hi) if (auto r = planMoves (ix, lo, hi, mp); ! r.ok) return r;
                size_t c = (size_t) (std::upper_bound (mp.firstIds.begin(), mp.firstIds.end(), pos) - mp.firstIds.begin());
                std::vector<std::int64_t> ids;
                // whole components only (at least one, however large: a component is never split - disclosed)
                while (c < mp.comps.size() && (ids.empty() || (std::int64_t) (ids.size() + mp.comps[c].size()) <= budget))
                { ids.insert (ids.end(), mp.comps[c].begin(), mp.comps[c].end()); pos = mp.firstIds[c]; ++c; }
                if (! ids.empty())
                {
                    Step st { 'M', {} }; if (auto r = loadRows (ix, ids, st.rows); ! r.ok) return r;
                    budget -= (std::int64_t) ids.size(); bp.events += (std::int64_t) ids.size(); bp.steps.push_back (std::move (st));
                }
                if (c >= mp.comps.size()) unitDone = true;
                else budget = 0;                                                // the next component does not fit: batch full
            }
        }
        if (! unitDone)
        {   // the batch ends inside this unit
            bp.cursor = inst + ":" + std::to_string (lo) + ":" + std::to_string (hi) + ":" + std::string (1, phase) + ":" + std::to_string (pos);
            break;
        }
        bp.steps.push_back ({ 'U', {} });                                // unit boundary (moves of the next unit never mix)
        last = hi; bp.marker = inst + ":" + std::to_string (hi); lo = 0;
        if (budget <= 0) break;
    }
    if (bp.marker.empty() && ! bp.steps.empty() && s.cursor && s.markerRaw.rfind (inst + ":", 0) == 0) bp.marker = s.markerRaw;
    return {};
}
} // namespace

store::DbResult ensureIndexInstance (store::Index& idx)
{
    auto& ix = idx.db();
    if (ix.scalarInt ("SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'index_instance'")) return {};
    return ix.run ("INSERT OR IGNORE INTO meta (key, value) VALUES ('index_instance', ?)", { std::to_string (wallMs()) });
}

store::DbResult applyProgress (store::UserData& ud, ApplyProgress& out)
{
    out = {};
    std::vector<Row> st;
    if (auto r = ud.db().query ("SELECT value FROM settings WHERE key = 'index_events_progress'", {}, st); ! r.ok) return r;
    if (st.empty()) return {};
    std::vector<std::string> p;
    out.inProgress = true;
    if (parseInts (asText (st[0][0]), p, 5)) { toInt (p[1], out.lo); toInt (p[2], out.hi); out.phase = p[3]; toInt (p[4], out.pos); }
    return {};
}

store::DbResult applyIndexEvents (store::UserData& ud, store::Index& idx, FollowReport& out)
{
    if (auto r = ensureIndexInstance (idx); ! r.ok) return r;
    // the synchronous form keeps no UI waiting (tests, CLI, non-GUI start-up): larger batches, fewer commits; memory
    // stays bounded by the batch clamp (at most 1000 events / moves per batch)
    ApplyControl ctl; ctl.targetMs = 100;
    return applyIndexEvents (ud, idx.db(), out, ctl);
}

store::DbResult applyIndexEvents (store::UserData& ud, store::Db& ix, FollowReport& out, const ApplyControl& ctl)
{
    std::lock_guard<std::mutex> one (ud.applyMutex());                // one applier per store (design v2 4.2)
    auto& u = ud.db();
    const auto instV = ix.scalarInt ("SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'index_instance'");
    if (! instV) return { false, 0, "index_instance_missing" };
    const std::string instS = std::to_string (*instV);
    auto hit = [&] (const char* p) { if (ctl.at) ctl.at (p); };
    MovePlan mp;
    std::int64_t budget = ctl.fixedBatch > 0 ? ctl.fixedBatch : 200, total = -1;
    for (;;)
    {
        ApplyState s;
        if (auto r = readState (u, instS, s); ! r.ok) return r;
        if (s.foreignCursor)
        {   // the progress of an index that was rebuilt since: its events start afresh (the marker is reset the same way)
            store::Db::Tx tx (u);
            if (! tx.active()) return tx.beginResult();
            ApplyState again; if (auto r = readState (u, instS, again); ! r.ok) return r;
            if (! (again == s)) { ++out.replans; continue; }
            if (auto r = u.run ("DELETE FROM settings WHERE key = 'index_events_progress'", {}); ! r.ok) return r;
            if (auto r = tx.commit(); ! r.ok) return r;
            out.note = "the progress record of an earlier index was dropped (the index was rebuilt)";
            continue;
        }
        // N20 R23-03 / R24 nit 1: a cancel counts only when something is still pending (a finished apply is never
        // "paused") - decided cheaply, before the next batch is planned
        if (ctl.cancelled && ctl.cancelled())
        {
            std::vector<Row> more;
            // (R25 nit: if the index cannot be read, the stop is reported as a pause, never as a finished apply)
            if (s.cursor || ! ix.query ("SELECT 1 FROM index_events WHERE id > ? LIMIT 1", { s.last }, more).ok || ! more.empty()) out.cancelled = true;
            return {};
        }
        if (total < 0)
        {
            const auto from = s.cursor ? std::max (s.last, s.pos) : s.last;
            total = ix.scalarInt ("SELECT count (*) FROM index_events WHERE id > ?", { from }).value_or (0);
            if (ctl.progress && total > 0) ctl.progress (0, total);
        }
        // 1. plan from the index (the user-data store is not locked meanwhile)
        BatchPlan bp;
        {   // N20 R21-01: the whole plan (the unit's end, its events, its move components) from ONE index snapshot - a
            // scan committing meanwhile can never put its events inside the unit being planned
            store::Db::ReadTx snap (ix);
            if (! snap.beginResult().ok) return snap.beginResult();
            if (auto r = planBatch (ix, instS, s, budget, mp, bp); ! r.ok) return r;
        }
        if (bp.steps.empty()) return {};
        // 2. one user-data transaction
        FollowReport part;
        // N20 R25-01: the record is armed WITHOUT the connection
        // (the Tx re-arms the record without the connection if a UI write used or outdated this one - R26-03)
        u.prearm();
        store::Db::Tx tx (u, store::Db::Tx::Sync::Deferred);
        if (! tx.active()) return tx.beginResult();
        hit ("batch_begin");
        {   // compare-and-swap: the state the plan was made from must still be the stored one
            ApplyState again; if (auto r = readState (u, instS, again); ! r.ok) return r;
            if (! (again == s)) { ++out.replans; if (out.replans > 1000) return { false, 0, "index_events_replan_limit" }; continue; }
        }
        const auto t0 = std::chrono::steady_clock::now();
        // N20 R5-02: the app's own writes are not owner edits (transaction-local: removed before the commit below)
        if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('system_write', '1') ON CONFLICT (key) DO UPDATE SET value = '1'", {}); ! r.ok) return r;
        for (auto& stp : bp.steps)
        {
            if (stp.kind == 'U') continue;
            if (stp.kind == 'R')
                for (auto& e : stp.rows)
                {   // 1. replaced: the departed item's location data is offered
                    const std::string to = asText (e[2]) + ":" + asText (e[3]);
                    mj::Value data; bool any = false;
                    if (auto r = collect (u, to, data, any); ! r.ok) return r;
                    ++part.replaced;
                    if (! any) continue;
                    mj::Value certain, uncertain; bool anyCertain = false, anyUncertain = false;
                    if (auto r = takeDeparted (u, to, e[11], data, certain, uncertain, anyCertain, anyUncertain); ! r.ok) return r;
                    data = std::move (certain);
                    if (anyUncertain) data.set ("uncertain", uncertain);
                    // N20 R8-03: an offer names the content it is meant for (the new file now at the location)
                    data.set ("for_content", val (e[13]));
                    // N20 R4-01: the offer names the event that made it; a later move of this departed item takes exactly it
                    data.set ("source_event", mj::Value::string (instS + ":" + std::to_string (asInt (e[0]))));
                    if (auto r = offer (u, to, "replaced", e[6], e[7], data); ! r.ok) return r;
                    ++part.offers;
                }
            else if (stp.kind == 'A')
                for (auto& e : stp.rows)
                {   // 1b. ambiguous (N20 R2-09): the data of each candidate source is offered at the new location
                    const std::string from = asText (e[4]) + ":" + asText (e[5]), to = asText (e[2]) + ":" + asText (e[3]);
                    mj::Value data; bool any = false;
                    if (auto r = collect (u, from, data, any); ! r.ok) return r;
                    if (! any) continue;
                    if (auto r = remove (u, from); ! r.ok) return r;
                    data.set ("for_content", val (e[13]));                         // N20 R9-05: the file at `to`
                    if (auto r = offer (u, to, "ambiguous_move (from " + from + "; several names of one file)", e[6], e[7], data); ! r.ok) return r;
                    ++part.offers;
                }
            else if (auto r = applyMoves (u, instS, stp.rows, part); ! r.ok) return r;
        }
        if (! bp.marker.empty() && bp.marker != s.markerRaw)
            if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('index_events_applied', ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value", { bp.marker }); ! r.ok) return r;
        if (bp.cursor.empty()) { if (auto r = u.run ("DELETE FROM settings WHERE key = 'index_events_progress'", {}); ! r.ok) return r; }
        else if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('index_events_progress', ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value", { bp.cursor }); ! r.ok) return r;
        if (auto r = u.run ("DELETE FROM settings WHERE key = 'system_write'", {}); ! r.ok) return r;
        const auto workMs = (int) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
        hit ("before_commit");
        if (auto r = tx.commit(); ! r.ok) return r;
        hit ("after_commit");
        // N20 R25-01: durable now - the WAL's sync (and any due checkpoint's sync) WITHOUT holding the connection
        if (auto r = u.syncDeferred(); ! r.ok) return r;
        if (ctl.phase) { std::vector<std::string> cp; ctl.phase (! bp.cursor.empty() && parseInts (bp.cursor, cp, 5) && cp[3].size() == 1 ? cp[3][0] : (char) 0); }
        out.moved += part.moved; out.replaced += part.replaced; out.offers += part.offers; out.conflicts += part.conflicts;
        out.applied += bp.events; ++out.batches;
        if (out.applied > total) total = out.applied;
        if (ctl.progress) ctl.progress (out.applied, total);
        if (ctl.fixedBatch <= 0)
        {   // ~targetMs of work per batch (the commit excluded): proportional, halfway, within [16, 1000] (design 4.2)
            const std::int64_t want = workMs <= 0 ? budget * 2 : budget * ctl.targetMs / workMs;
            budget = std::clamp<std::int64_t> ((budget + want) / 2, 16, 1000);
        }
    }
}

store::DbResult reattach (store::UserData& ud, store::Index& idx, std::int64_t offerId, bool accept)
{
    auto& u = ud.db();
    store::Db::Tx tx (u);
    if (! tx.active()) return tx.beginResult();
    std::vector<Row> o;
    if (auto r = u.query ("SELECT location, payload FROM reattach_offers WHERE id = ?", { offerId }, o); ! r.ok) return r;
    if (o.empty()) return { false, 0, "no_such_offer" };
    {   // N20 bounded saves (design v2 4.2): an offer made by the scan whose events are still being applied may yet be taken
        // by one of its moves (R3-02/R4-01) - it cannot be accepted or dismissed until that scan's events are applied
        std::vector<Row> cur;
        if (auto r = u.query ("SELECT value FROM settings WHERE key = 'index_events_progress'", {}, cur); ! r.ok) return r;
        mj::Value pl; std::string pe;
        std::vector<std::string> c, se;
        if (! cur.empty() && parseInts (asText (cur[0][0]), c, 5) && mj::parse (asText (o[0][1]), pl, pe)
            && pl.get ("source_event").type == mj::Type::String && parseInts (pl.get ("source_event").s, se, 2) && se[0] == c[0])
        {
            std::int64_t lo = 0, hi = 0, id = 0;
            if (toInt (c[1], lo) && toInt (c[2], hi) && toInt (se[1], id) && id >= lo && id <= hi)
                return { false, 0, "offer_pending (the index changes of that indexing pass are not finished yet - they continue in the background, or at the next indexing or start if paused; try again then)" };
        }
    }
    if (accept)
    {
        const auto loc = asText (o[0][0]);
        mj::Value payload; std::string perr;
        if (! mj::parse (asText (o[0][1]), payload, perr)) return { false, 0, "offer_unreadable: " + perr };
        // N20 R8-03: the offer is applied only onto the file it was made for - if the location now holds other content,
        // it is stale (refused; the owner can still dismiss it)
        // N20 R9-05: an offer that does not name the content it is meant for (made by an earlier version) cannot be
        // checked - it is not applied blind (it can still be dismissed)
        if (payload.get ("for_content").type != mj::Type::String) return { false, 0, "offer_unverifiable (made by an earlier version; dismiss it and re-apply by hand)" };
        if (const auto& fc = payload.get ("for_content"); fc.type == mj::Type::String)
        {
            const auto c = loc.find (':');
            std::string now;
            if (c != std::string::npos)
            {
                std::vector<Row> h;
                if (auto r = idx.db().query ("SELECT content_hash FROM files WHERE root_id = ? AND rel_path = ? AND state = 'present'", { loc.substr (0, c), loc.substr (c + 1) }, h); ! r.ok) return r;
                if (! h.empty()) now = asText (h[0][0]);
            }
            if (now != fc.s) return { false, 0, "offer_stale (the file at " + loc + " is no longer the one this offer was made for)" };
        }
        // N20 R7-04/R8-01: merged into the location's own data (sets; flags OR-ed) - nothing is overwritten or removed
        if (auto r = restore (u, loc, payload); ! r.ok) return r;
        // N20 R9-04: the twin of a grouped offer (the other candidate) is withdrawn once this one is accepted
        if (const auto& g = payload.get ("group"); g.type == mj::Type::String)
        {
            std::vector<Row> twins;
            // N20 R10-09: only offers whose payload mentions the group are parsed (was: every offer)
            if (auto r = u.query ("SELECT id, payload FROM reattach_offers WHERE id <> ? AND instr (payload, ?) > 0", { offerId, g.s }, twins); ! r.ok) return r;
            for (auto& t : twins)
            {
                mj::Value tp; std::string te;
                if (mj::parse (asText (t[1]), tp, te) && tp.get ("group").type == mj::Type::String && tp.get ("group").s == g.s)
                    if (auto r = u.run ("DELETE FROM reattach_offers WHERE id = ?", { t[0] }); ! r.ok) return r;
            }
        }
    }
    if (auto r = u.run ("DELETE FROM reattach_offers WHERE id = ?", { offerId }); ! r.ok) return r;
    return tx.commit();
}
} // namespace sld::scan
