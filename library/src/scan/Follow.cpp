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
        if (c != std::string::npos && v.substr (0, c) == std::to_string (*inst))
        {   // N20 R19 (note 5): a malformed marker is refused, never an exception (and never "apply everything again")
            try { size_t used = 0; last = std::stoll (v.substr (c + 1), &used); if (used != v.size() - c - 1 || last < 0) return { false, 0, "index_events_marker_unreadable" }; }
            catch (const std::exception&) { return { false, 0, "index_events_marker_unreadable" }; }
        }
    }
  // N20 R1-13: bounded chunks, each in its own transaction with its own exactly-once marker; a scan's events are never
  // split across chunks (a scan's moves are applied together: swaps and chains).
  // N20 R3-01/R3-02: events are applied as soon as they are committed - NOT held until their scan completes (R2-01 did
  // that, which blocked every root behind one interrupted scan, and let a replaced file keep the old item's data while
  // the scan was open). A replaced event that later turns out to be a move is continued by a separate 'moved' event that
  // names it (from_event) and takes the data from the replaced offer.
  const std::string cols = "SELECT id, kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, scan_root, generation, from_event, old_checked_at, at, new_content_hash FROM index_events";
  for (;;)
  {
    std::vector<Row> ev;
    if (auto r = ix.query (cols + " WHERE id > ? ORDER BY id LIMIT 2000", { last }, ev); ! r.ok) return r;
    if (ev.empty()) return {};
    {   // extend to the end of the last scan's events
        const auto& t = ev.back();
        std::vector<Row> more;
        if (auto r = ix.query (cols + " WHERE scan_root = ? AND generation = ? AND id > ? ORDER BY id", { isNull (t[8]) ? asText (t[2]) : asText (t[8]), asInt (t[9]), asInt (t[0]) }, more); ! r.ok) return r;
        // N20 R20-01: EVERY event up to the extended end is applied - events of other scans that lie between are part of
        // this chunk too (the marker below covers them); they were skipped for ever before
        if (! more.empty())
        {
            const auto upTo = asInt (more.back()[0]);
            ev.clear();
            if (auto r = ix.query (cols + " WHERE id > ? AND id <= ? ORDER BY id", { last, upTo }, ev); ! r.ok) return r;
        }
    }
    store::Db::Tx tx (u);
    if (! tx.active()) return tx.beginResult();
    // N20 R5-02: the app's own writes are not owner edits (transaction-local: removed before the commit below)
    if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('system_write', '1') ON CONFLICT (key) DO UPDATE SET value = '1'", {}); ! r.ok) return r;
    // N20 R19-01: events are applied IN ORDER, one scan at a time (a maximal run of consecutive events of one scan, i.e.
    // one scan_root + generation). Within a scan the phases below keep moves together (swaps and chains). A later scan's
    // events never overtake an earlier scan's: e.g. "moved A:p -> B:z" (root A's scan) is applied before "replaced B:z"
    // (root B's later scan), so the replacement offers the moved data instead of the move restoring it onto the new file.
    auto unitKey = [] (const Row& e) { return (isNull (e[8]) ? asText (e[2]) : asText (e[8])) + "\x1f" + std::to_string (asInt (e[9])); };
    for (size_t ui = 0; ui < ev.size();)
    {
    size_t uj = ui + 1;
    while (uj < ev.size() && unitKey (ev[uj]) == unitKey (ev[ui])) ++uj;
    const std::vector<Row> unit (ev.begin() + (std::ptrdiff_t) ui, ev.begin() + (std::ptrdiff_t) uj);
    ui = uj;
    // 1. replaced: the departed item's location data is offered
    for (auto& e : unit)
    {
        if (asText (e[1]) != "replaced") continue;
        const std::string to = asText (e[2]) + ":" + asText (e[3]);
        mj::Value data; bool any = false;
        if (auto r = collect (u, to, data, any); ! r.ok) return r;
        ++out.replaced;
        if (! any) continue;
        mj::Value certain, uncertain; bool anyCertain = false, anyUncertain = false;
        if (auto r = takeDeparted (u, to, e[11], data, certain, uncertain, anyCertain, anyUncertain); ! r.ok) return r;
        data = std::move (certain);
        if (anyUncertain) data.set ("uncertain", uncertain);
        // N20 R8-03: an offer names the content it is meant for (here: the new file now at the location); accepting it
        // checks that this file is still there
        data.set ("for_content", val (e[13]));
        // N20 R4-01: the offer names the event that made it; a later move of this departed item takes exactly this offer
        data.set ("source_event", mj::Value::string (std::to_string (*inst) + ":" + std::to_string (asInt (e[0]))));
        if (auto r = offer (u, to, "replaced", e[6], e[7], data); ! r.ok) return r;
        ++out.offers;
    }
    // 1b. ambiguous (N20 R2-09): the data of each candidate source is offered at the new location
    for (auto& e : unit)
    {
        if (asText (e[1]) != "ambiguous") continue;
        const std::string from = asText (e[4]) + ":" + asText (e[5]), to = asText (e[2]) + ":" + asText (e[3]);
        mj::Value data; bool any = false;
        if (auto r = collect (u, from, data, any); ! r.ok) return r;
        if (! any) continue;
        if (auto r = remove (u, from); ! r.ok) return r;
        data.set ("for_content", val (e[13]));                         // N20 R9-05: the file at `to`
        if (auto r = offer (u, to, "ambiguous_move (from " + from + "; several names of one file)", e[6], e[7], data); ! r.ok) return r;
        ++out.offers;
    }
    // 2. moved, all at once (N20 R2-01: swaps and chains): every source is taken first, then every target is filled
    struct Move { std::string from, to; mj::Value data, uncertain, fromNewContent; bool any = false, anyUncertain = false; const Row* e = nullptr; std::int64_t offerId = 0; };
    std::vector<Move> moves;
    for (auto& e : unit)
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
                m.fromNewContent = pl.get ("for_content");                    // the new file at `from`
                // N20 R6: only the CERTAIN rows follow the departed item; the uncertain ones (changed since the last
                // check - possibly made on the new file) are offered at its new location, never applied by a guess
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
        {   // N20 R9-04: uncertain rows (changed after the last check, while the library still showed the departed item at
            // `from`) are offered to BOTH candidates - the moved departed item at `to` and the new file now at `from`.
            // Each offer is bound to its file's content (a stale one is refused); accepting one withdraws the other.
            const std::string group = std::to_string (*inst) + ":" + std::to_string (asInt ((*m.e)[0])) + ":uncertain";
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
    // N20 R9-04: pending offers meant for a file that moved follow it (their for_content is that file's content).
    // N20 R10-05: decided from a SNAPSHOT taken before any offer is relocated - in a swap of two identical files, each
    // offer moves once, with the move that started at its own location (never again with a later move)
    std::vector<std::pair<std::int64_t, std::string>> relocate;     // offer id -> new location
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
    }   // one scan's events
    const std::string mark = std::to_string (*inst) + ":" + std::to_string (asInt (ev.back()[0]));
    if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('index_events_applied', ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value", { mark }); ! r.ok) return r;
    if (auto r = u.run ("DELETE FROM settings WHERE key = 'system_write'", {}); ! r.ok) return r;
    if (auto r = tx.commit(); ! r.ok) return r;
    last = asInt (ev.back()[0]);
  }
}

store::DbResult reattach (store::UserData& ud, store::Index& idx, std::int64_t offerId, bool accept)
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
