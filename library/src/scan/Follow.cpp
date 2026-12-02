// L0b WP3: see Follow.h
#include "Follow.h"
#include "util/MiniJson.h"
#include <chrono>

namespace sld::scan
{
namespace
{
using store::Row;
using store::Value;
std::int64_t asInt (const Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : 0; }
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
    return {};
}
store::DbResult offer (store::Db& db, const std::string& loc, const std::string& reason, const Value& oldHash, const Value& oldPcm, const mj::Value& payload)
{
    return db.run ("INSERT INTO reattach_offers (location, reason, old_content_hash, old_pcm_id, payload, created_at) VALUES (?, ?, ?, ?, ?, ?)",
                   { loc, reason, oldHash, oldPcm, mj::write (payload), wallMs() });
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
  // N20 R1-13: bounded chunks, each in its own transaction with its own exactly-once marker
  for (;;)
  {
    std::vector<Row> ev;
    if (auto r = ix.query ("SELECT id, kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id FROM index_events WHERE id > ? ORDER BY id LIMIT 2000", { last }, ev); ! r.ok) return r;
    if (ev.empty()) return {};
    store::Db::Tx tx (u);
    if (! tx.active()) return tx.beginResult();
    for (auto& e : ev)
    {
        const auto kind = asText (e[1]);
        const std::string to = asText (e[2]) + ":" + asText (e[3]);
        if (kind == "moved")
        {
            const std::string from = asText (e[4]) + ":" + asText (e[5]);
            mj::Value moving, existing; bool anyMoving = false, anyExisting = false;
            if (auto r = collect (u, from, moving, anyMoving); ! r.ok) return r;
            if (! anyMoving) { ++out.moved; continue; }
            if (auto r = collect (u, to, existing, anyExisting); ! r.ok) return r;
            if (auto r = remove (u, from); ! r.ok) return r;
            if (anyExisting)
            {   // the target has its own location data: nothing is overwritten
                if (auto r = offer (u, to, "move_conflict (from " + from + ")", e[6], e[7], moving); ! r.ok) return r;
                ++out.conflicts; ++out.offers;
            }
            else if (auto r = restore (u, to, moving); ! r.ok) return r;
            ++out.moved;
        }
        else if (kind == "replaced")
        {
            mj::Value data; bool any = false;
            if (auto r = collect (u, to, data, any); ! r.ok) return r;
            ++out.replaced;
            if (! any) continue;
            if (auto r = remove (u, to); ! r.ok) return r;
            if (auto r = offer (u, to, "replaced", e[6], e[7], data); ! r.ok) return r;
            ++out.offers;
        }
    }
    const std::string mark = std::to_string (*inst) + ":" + std::to_string (asInt (ev.back()[0]));
    if (auto r = u.run ("INSERT INTO settings (key, value) VALUES ('index_events_applied', ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value", { mark }); ! r.ok) return r;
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
        mj::Value existing; bool any = false;
        if (auto r = collect (u, loc, existing, any); ! r.ok) return r;
        if (any) return { false, 0, "location_has_its_own_data" };
        mj::Value payload; std::string perr;
        if (! mj::parse (asText (o[0][1]), payload, perr)) return { false, 0, "offer_unreadable: " + perr };
        if (auto r = restore (u, loc, payload); ! r.ok) return r;
    }
    if (auto r = u.run ("DELETE FROM reattach_offers WHERE id = ?", { offerId }); ! r.ok) return r;
    return tx.commit();
}
} // namespace sld::scan
