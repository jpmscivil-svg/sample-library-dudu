#include "Dispatcher.h"
#include <chrono>
#include <cctype>
#include <filesystem>
#include <ctime>

namespace sld::worker
{
namespace
{
store::Row key (const plat::FileStat& st)
{
    return { (std::int64_t) st.volume, (std::int64_t) st.idHigh, (std::int64_t) st.idLow };
}
} // namespace

bool Quarantine::isQuarantined (const plat::FileStat& st, std::string* reason)
{
    std::vector<store::Row> rows;
    if (! db_.query ("SELECT size, mtime_ns, reason FROM quarantine WHERE fs_volume=? AND fs_id_hi=? AND fs_id_lo=?", key (st), rows).ok || rows.empty())
        return false;
    const auto size = std::get<std::int64_t> (rows[0][0]); const auto mtime = std::get<std::int64_t> (rows[0][1]);
    if (size != (std::int64_t) st.size || mtime != st.mtimeNs)
    {
        release (st);                       // the file changed: retry automatically
        return false;
    }
    if (reason) *reason = std::get<std::string> (rows[0][2]);
    return true;
}

void Quarantine::add (const plat::FileStat& st, const std::string& location, const std::string& op, const std::string& reason, const std::string& detail)
{
    auto row = key (st);
    row.insert (row.end(), { (std::int64_t) st.size, st.mtimeNs, location, op, reason, detail, (std::int64_t) std::time (nullptr) });
    db_.run ("INSERT OR REPLACE INTO quarantine (fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, location, op, reason, detail, at) VALUES (?,?,?,?,?,?,?,?,?,?)", row);
}

void Quarantine::release (const plat::FileStat& st)
{
    db_.run ("DELETE FROM quarantine WHERE fs_volume=? AND fs_id_hi=? AND fs_id_lo=?", key (st));
}

std::int64_t Quarantine::count() { return db_.scalarInt ("SELECT count(*) FROM quarantine").value_or (-1); }

namespace
{
mj::Value idJson (const fs::FileIdentity& id)
{
    mj::Value v = mj::Value::object();
    v.set ("volume", mj::Value::integer ((std::int64_t) id.volume)); v.set ("id_hi", mj::Value::integer ((std::int64_t) id.idHigh));
    v.set ("id_lo", mj::Value::integer ((std::int64_t) id.idLow));
    return v;
}
std::string generic (std::string p) { for (auto& c : p) if (c == '\\') c = '/'; while (p.size() > 1 && p.back() == '/') p.pop_back(); return p; }
} // namespace

bool sourceRef (const fs::RootRegistry& reg, const std::string& path, mj::Value& req, std::string& error)
{
    const auto loc = reg.locate (path);
    if (! loc.status.ok) { error = loc.status.error; return false; }
    if (! loc.root) { error = "outside_library_roots"; return false; }
    const auto fp = generic (path);
    const auto rootG = generic (loc.root->path);
#ifdef _WIN32
    auto lower = [] (std::string s) { for (auto& c : s) c = (char) std::tolower ((unsigned char) c); return s; };
    const bool beneath = fp.size() > rootG.size() + 1 && lower (fp.substr (0, rootG.size())) == lower (rootG) && fp[rootG.size()] == '/';
#else
    const bool beneath = fp.size() > rootG.size() + 1 && fp.compare (0, rootG.size(), rootG) == 0 && fp[rootG.size()] == '/';
#endif
    if (! beneath) { error = "not_beneath_root"; return false; }
    req.set ("root", mj::Value::string (loc.root->path));
    req.set ("root_id", idJson (loc.root->identity));
    req.set ("rel", mj::Value::string (fp.substr (rootG.size() + 1)));
    return true;
}

mj::Value sourceRefIn (const std::string& dir, const std::string& rel)
{
    mj::Value v = mj::Value::object();
    const auto st = plat::statNoFollow (dir);
    v.set ("root", mj::Value::string (dir));
    v.set ("root_id", idJson ({ st.volume, st.idHigh, st.idLow }));
    v.set ("rel", mj::Value::string (rel));
    return v;
}

ItemResult Dispatcher::run (const std::string& op, const std::string& path, const std::string& location, int totalTimeoutMs)
{
    ItemResult r;
    const auto st = plat::statNoFollow (path);   // metadata only - no content is read in the host
    if (! st.ok || ! st.isRegular) { r.status = ItemResult::NotARegularFile; r.detail = st.ok ? "not_regular" : st.error; return r; }
    if (std::string why; q_.isQuarantined (st, &why)) { r.status = ItemResult::Skipped; r.detail = "quarantined:" + why; return r; }
    std::string err;
    Worker* w = pool_.get ("scan", err);
    if (! w) { r.status = ItemResult::NoWorker; r.detail = err; return r; }
    mj::Value req = mj::Value::object();
    req.set ("op", mj::Value::string (op));
    if (std::string e; ! sourceRef (reg_, path, req, e)) { r.status = ItemResult::NotARegularFile; r.detail = e; return r; }
    r.call = w->call (req, totalTimeoutMs);
    if (r.call.kind == CallResult::Crashed)
    {   // N20 R3-03: a crash is charged to the file only if it happens again in another worker (the crashed one is retired first) (the worker may have died
        // for another reason - OOM killer, external kill - between calls or just before this one)
        pool_.retire (w);
        w = pool_.get ("scan", err);
        if (! w) { r.status = ItemResult::NoWorker; r.detail = err; return r; }
        r.call = w->call (req, totalTimeoutMs);
        r.retriedAfterCrash = true;
    }
    if (r.call.fatal())
    {
        pool_.retire (w);
        q_.add (st, location, op, kindName (r.call.kind), r.call.detail);
        r.status = ItemResult::Quarantined; r.detail = kindName (r.call.kind);
        return r;
    }
    r.status = r.call.kind == CallResult::Ok ? ItemResult::Done : ItemResult::WorkerError;
    r.detail = r.call.detail;
    return r;
}
} // namespace sld::worker
