#include "Dispatcher.h"
#include <chrono>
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
    req.set ("op", mj::Value::string (op)); req.set ("path", mj::Value::string (path));
    r.call = w->call (req, totalTimeoutMs);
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
