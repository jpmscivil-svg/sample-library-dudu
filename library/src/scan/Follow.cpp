// L0b WP3: see Follow.h
#include "Follow.h"
#include <algorithm>
#include <limits>
#include "util/MiniJson.h"
#include <chrono>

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
    if (lu.type == mj::Type::Object)
        if (auto r = db.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, ?, ?, ?)",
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
// N20 R7-03: rows the owner changed at or after `shownAt` (the moment the index started showing the NEW file there,
// this machine's clock) were made on the new file: they stay. Only [oldCheckedAt, shownAt) is uncertain.
store::DbResult takeDeparted (store::Db& db, const std::string& loc, const Value& oldCheckedAt, const Value& shownAt, const mj::Value& all, mj::Value& certain, mj::Value& uncertain, bool& anyUncertain)
{
    certain = mj::Value::object(); uncertain = mj::Value::object(); anyUncertain = false;
    const std::int64_t checked = isNull (oldCheckedAt) ? 0 : asInt (oldCheckedAt);
    const std::int64_t shown = isNull (shownAt) ? std::numeric_limits<std::int64_t>::max() : asInt (shownAt);
    enum Where { Old, Unsure, New };
    auto where = [&] (const char* kind, std::int64_t ref) -> Where
    {
        std::vector<Row> x;
        if (! db.query ("SELECT at FROM location_edits WHERE location = ? AND kind = ? AND ref = ? AND deleted = 0", { loc, std::string (kind), ref }, x).ok) return Unsure;
        if (x.empty()) return Old;                                     // no owner edit recorded: predates the check
        const auto at = asInt (x[0][0]);
        return at < checked ? Old : at >= shown ? New : Unsure;
    };
    auto drop = [&] (const char* sql, Row params) { return db.run (sql, params); };
    const auto& lu = all.get ("location_user");
    if (lu.type == mj::Type::Object)
    {
        const auto w = where ("user", 0);
        if (w == Old) certain.set ("location_user", lu); else if (w == Unsure) { uncertain.set ("location_user", lu); anyUncertain = true; }
        if (w != New) if (auto r = drop ("DELETE FROM location_user WHERE location = ?", { loc }); ! r.ok) return r;
    }
    mj::Value cc = mj::Value::array(), uc = mj::Value::array(), ct = mj::Value::array(), ut = mj::Value::array();
    for (auto& c : all.get ("collections").a)
    {
        const auto w = where ("collection", c.get ("collection_id").i);
        if (w == New) continue;
        (w == Old ? cc : (anyUncertain = true, uc)).a.push_back (c);
        if (auto r = drop ("DELETE FROM collection_items WHERE scope = 'location' AND key = ? AND collection_id = ?", { loc, c.get ("collection_id").i }); ! r.ok) return r;
    }
    for (auto& t : all.get ("tags").a)
    {
        const auto w = where ("tag", t.i);
        if (w == New) continue;
        (w == Old ? ct : (anyUncertain = true, ut)).a.push_back (t);
        if (auto r = drop ("DELETE FROM item_tags WHERE scope = 'location' AND key = ? AND tag_id = ?", { loc, t.i }); ! r.ok) return r;
    }
    certain.set ("collections", cc); certain.set ("tags", ct);
    uncertain.set ("collections", uc); uncertain.set ("tags", ut);
    return {};
}
} // namespace

store::DbResult applyIndexEvents (store::UserData& ud, store::Index& idx, FollowReport& out)
{
    auto& u = ud.db(); auto& ix = idx.db();
    // the index's instance id: created once per index database; a rebuilt index starts its events afresh
    auto inst = ix.scalarInt ("SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'index_instance'");
    if (! inst)
    {
        const std::int64_t fresh = wallMs();
        if (auto r = ix.run ("INSERT OR IGNORE INTO meta (key, value) VALUES ('index_instance', ?)", { std::to_string (fresh) }); ! r.ok) return r;
        inst = ix.scalarInt ("SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'index_instance'");
    }
    std::vector<Row> st;
    if (auto r = u.query ("SELECT value FROM settings WHERE key = 'index_events_applied'", {}, st); ! r.ok) return r;
    std::int64_t last = 0;
    if (! st.empty())
    {   // "<index_instance>:<last id>"
        const auto v = asText (st[0][0]); const auto c = v.find (':');
        if (c != std::string::npos && v.substr (0, c) == std::to_string (*inst)) last = std::stoll (v.substr (c + 1));
    }
  // N20 R1-13: bounded chunks, each in its own transaction with its own exactly-once marker; a scan's events are never
  // split across chunks (a scan's moves are applied together: swaps and chains).
  // N20 R3-01/R3-02: events are applied as soon as they are committed - NOT held until their scan completes (R2-01 did
  // that, which blocked every root behind one interrupted scan, and let a replaced file keep the old item's data while
  // the scan was open). A replaced event that later turns out to be a move is continued by a separate 'moved' event that
  // names it (from_event) and takes the data from the replaced offer.
  const std::string cols = "SELECT id, kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, scan_root, generation, from_event, old_checked_at, at FROM index_events";
  for (;;)
  {
    std::vector<Row> ev;
    if (auto r = ix.query (cols + " WHERE id > ? ORDER BY id LIMIT 2000", { last }, ev); ! r.ok) return r;
    if (ev.empty()) return {};
    {   // extend to the end of the last scan's events
        const auto& t = ev.back();
        std::vector<Row> more;
        if (auto r = ix.query (cols + " WHERE scan_root = ? AND generation = ? AND id > ? ORDER BY id", { isNull (t[8]) ? asText (t[2]) : asText (t[8]), asInt (t[9]), asInt (t[0]) }, more); ! r.ok) return r;
        ev.insert (ev.end(), more.begin(), more.end());
        std::sort (ev.begin(), ev.end(), [] (const Row& x, const Row& y) { return asInt (x[0]) < asInt (y[0]); });
    }
    store::Db::Tx tx (u);
    if (! tx.active()) return tx.beginResult();
    // N20 R5-02: the app's own writes are not owner edits (transaction-local: removed before the commit below)
    if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('system_write', '1') ON CONFLICT (key) DO UPDATE SET value = '1'", {}); ! r.ok) return r;
    // 1. replaced: the departed item's location data is offered
    for (auto& e : ev)
    {
        if (asText (e[1]) != "replaced") continue;
        const std::string to = asText (e[2]) + ":" + asText (e[3]);
        mj::Value data; bool any = false;
        if (auto r = collect (u, to, data, any); ! r.ok) return r;
        ++out.replaced;
        if (! any) continue;
        mj::Value certain, uncertain; bool anyUncertain = false;
        if (auto r = takeDeparted (u, to, e[11], e[12], data, certain, uncertain, anyUncertain); ! r.ok) return r;
        data = std::move (certain);
        if (anyUncertain) data.set ("uncertain", uncertain);
        if (! anyUncertain && data.get ("location_user").type != mj::Type::Object && data.get ("collections").a.empty() && data.get ("tags").a.empty()) continue;   // all made on the new file
        // N20 R4-01: the offer names the event that made it; a later move of this departed item takes exactly this offer
        data.set ("source_event", mj::Value::string (std::to_string (*inst) + ":" + std::to_string (asInt (e[0]))));
        if (auto r = offer (u, to, "replaced", e[6], e[7], data); ! r.ok) return r;
        ++out.offers;
    }
    // 1b. ambiguous (N20 R2-09): the data of each candidate source is offered at the new location
    for (auto& e : ev)
    {
        if (asText (e[1]) != "ambiguous") continue;
        const std::string from = asText (e[4]) + ":" + asText (e[5]), to = asText (e[2]) + ":" + asText (e[3]);
        mj::Value data; bool any = false;
        if (auto r = collect (u, from, data, any); ! r.ok) return r;
        if (! any) continue;
        if (auto r = remove (u, from); ! r.ok) return r;
        if (auto r = offer (u, to, "ambiguous_move (from " + from + "; several names of one file)", e[6], e[7], data); ! r.ok) return r;
        ++out.offers;
    }
    // 2. moved, all at once (N20 R2-01: swaps and chains): every source is taken first, then every target is filled
    struct Move { std::string from, to; mj::Value data, uncertain; bool any = false, anyUncertain = false; const Row* e = nullptr; std::int64_t offerId = 0; };
    std::vector<Move> moves;
    for (auto& e : ev)
    {
        if (asText (e[1]) != "moved") continue;
        Move m; m.from = asText (e[4]) + ":" + asText (e[5]); m.to = asText (e[2]) + ":" + asText (e[3]); m.e = &e;
        if (! isNull (e[10]))
        {   // N20 R3-02: the departed item of a replaced location: its data is the replaced offer (if the owner has not
            // already accepted or dismissed it), never the live data at `from` (that belongs to the new occupant)
            // N20 R4-01: exactly the offer made by the replaced event this move continues - never another (older) offer at
            // the same location; if that offer is gone (accepted, dismissed, or the item had no data), nothing moves
            const std::string want = std::to_string (*inst) + ":" + std::to_string (asInt (e[10]));
            std::vector<Row> o;
            if (auto r = u.query ("SELECT id, payload FROM reattach_offers WHERE location = ? AND reason = 'replaced' ORDER BY id", { m.from }, o); ! r.ok) return r;
            for (auto& x : o)
            {
                mj::Value pl; std::string perr;
                if (! mj::parse (asText (x[1]), pl, perr)) continue;                 // unreadable: never taken
                if (pl.get ("source_event").type != mj::Type::String || pl.get ("source_event").s != want) continue;
                m.data = pl; m.any = true; m.offerId = asInt (x[0]);
                // N20 R6: only the CERTAIN rows follow the departed item; the uncertain ones (changed since the last
                // check - possibly made on the new file) are offered at its new location, never applied by a guess
                if (const auto& un = pl.get ("uncertain"); un.type == mj::Type::Object)
                {
                    m.uncertain = un; m.anyUncertain = true;
                    mj::Value rest = mj::Value::object();
                    for (auto& kv : pl.o) if (kv.first != "uncertain") rest.o.push_back (kv);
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
        {   // N20 R7-03: uncertain rows are offered at BOTH candidates - the moved old item and the new file at the old
            // location; accepting one withdraws the other (same "group")
            mj::Value un = m.uncertain;
            un.set ("group", mj::Value::string (std::to_string (*inst) + ":" + std::to_string (asInt ((*m.e)[0])) + ":uncertain"));
            if (auto r = offer (u, m.to, "edited_since_last_check (from " + m.from + "; may belong to the file now there)", (*m.e)[6], (*m.e)[7], un); ! r.ok) return r;
            if (auto r = offer (u, m.from, "edited_since_last_check (the earlier file here moved to " + m.to + "; may belong to it)", (*m.e)[6], (*m.e)[7], un); ! r.ok) return r;
            out.offers += 2;
            const auto& d = m.data;
            if (d.get ("location_user").type != mj::Type::Object && d.get ("collections").a.empty() && d.get ("tags").a.empty()) continue;   // nothing certain
        }
        mj::Value existing; bool anyExisting = false;
        if (auto r = collect (u, m.to, existing, anyExisting); ! r.ok) return r;
        if (anyExisting)
        {   // the target has its own location data: nothing is overwritten
            if (auto r = offer (u, m.to, "move_conflict (from " + m.from + ")", (*m.e)[6], (*m.e)[7], m.data); ! r.ok) return r;
            ++out.conflicts; ++out.offers;
        }
        else if (auto r = restore (u, m.to, m.data); ! r.ok) return r;
    }
    const std::string mark = std::to_string (*inst) + ":" + std::to_string (asInt (ev.back()[0]));
    if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('index_events_applied', ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value", { mark }); ! r.ok) return r;
    if (auto r = u.run ("DELETE FROM settings WHERE key = 'system_write'", {}); ! r.ok) return r;
    if (auto r = tx.commit(); ! r.ok) return r;
    last = asInt (ev.back()[0]);
  }
}

store::DbResult reattach (store::UserData& ud, std::int64_t offerId, bool accept)
{
    auto& u = ud.db();
    std::vector<Row> o;
    if (auto r = u.query ("SELECT location, payload FROM reattach_offers WHERE id = ?", { offerId }, o); ! r.ok) return r;
    if (o.empty()) return { false, 0, "no_such_offer" };
    store::Db::Tx tx (u);
    if (! tx.active()) return tx.beginResult();
    if (accept)
    {
        const auto loc = asText (o[0][0]);
        mj::Value payload; std::string perr;
        if (! mj::parse (asText (o[0][1]), payload, perr)) return { false, 0, "offer_unreadable: " + perr };
        // N20 R7-04: tags and collections MERGE with the location's own (sets - nothing is overwritten); only a second
        // favourite/protected state is a real conflict
        const bool offersUser = payload.get ("location_user").type == mj::Type::Object || payload.get ("uncertain").get ("location_user").type == mj::Type::Object;
        if (offersUser && u.scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { loc }).value_or (1) > 0)
            return { false, 0, "location_has_its_own_favourite_state" };
        if (auto r = restore (u, loc, payload); ! r.ok) return r;
        // N20 R7-03: the twin offer of the same uncertain rows (at the other candidate) is withdrawn
        if (const auto& g = payload.get ("group"); g.type == mj::Type::String)
        {
            std::vector<Row> twins;
            if (auto r = u.query ("SELECT id, payload FROM reattach_offers WHERE id <> ? AND reason LIKE 'edited_since_last_check%'", { offerId }, twins); ! r.ok) return r;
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
