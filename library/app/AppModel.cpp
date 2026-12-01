#include "AppModel.h"
#include "util/Platform.h"
#include <ctime>
#include <filesystem>

namespace sld::app
{
namespace fsys = std::filesystem;
namespace
{
fsys::path p8 (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
const char* kindName (fs::RootKind k)
{
    switch (k) { case fs::RootKind::Source: return "source"; case fs::RootKind::Protected: return "protected"; case fs::RootKind::Data: return "data";
                 case fs::RootKind::Assets: return "assets"; case fs::RootKind::Export: return "export"; }
    return "?";
}
fs::RootKind kindFrom (const std::string& s)
{
    return s == "assets" ? fs::RootKind::Assets : s == "export" ? fs::RootKind::Export : s == "protected" ? fs::RootKind::Protected : fs::RootKind::Source;
}
} // namespace

bool AppModel::open (const std::string& dataDir, const std::string& exePath, std::string& error)
{
    exe_ = exePath;
    appDir_ = s8 (p8 (exePath).parent_path());
    dataDir_ = dataDir;
    std::error_code ec;
    fsys::create_directories (p8 (dataDir_), ec);                       // the data root itself (owner-chosen or portable default)
    if (ec) { error = "cannot create the data folder: " + ec.message(); return false; }
    if (auto s = reg_.add ("data", dataDir_, fs::RootKind::Data); ! s.ok) { error = "data folder refused: " + s.error + " " + s.detail; return false; }
    writer_ = std::make_unique<fs::SafeWriter> (reg_);
    if (auto r = ud_.open (reg_, "data"); ! r.ok) { error = "user data: " + r.message; return false; }
    if (auto r = idx_.open (reg_, "data"); ! r.ok) { error = "index: " + r.message; return false; }
    // saved roots: re-registered at every start (identity + disjointness checked again)
    std::vector<store::Row> rows;
    ud_.db().query ("SELECT id, path, kind FROM roots ORDER BY added_at", {}, rows);
    for (auto& r : rows)
    {
        const auto id = std::get<std::string> (r[0]); const auto path = std::get<std::string> (r[1]); const auto kind = std::get<std::string> (r[2]);
        if (auto s = reg_.add (id, path, kindFrom (kind)); ! s.ok) failed_.push_back ({ id, path, kind, s.error });
    }
    pool_ = std::make_unique<worker::WorkerPool> (exe_, s8 (p8 (dataDir_) / "scratch"));
    return true;
}

fs::Status AppModel::addRoot (const std::string& path, fs::RootKind kind, const std::string& prefix)
{
    const std::string id = prefix + "-" + std::to_string (std::time (nullptr)) + "-" + std::to_string (reg_.roots().size());
    if (auto s = reg_.add (id, path, kind); ! s.ok) return s;
    ud_.db().run ("INSERT INTO roots (id, path, kind, added_at) VALUES (?,?,?,?)", { id, path, std::string (kindName (kind)), (std::int64_t) std::time (nullptr) });
    return fs::Status::good();
}

fs::Status AppModel::addSource (const std::string& path) { return addRoot (path, fs::RootKind::Source, "src"); }
fs::Status AppModel::addExport (const std::string& path) { return addRoot (path, fs::RootKind::Export, "exp"); }

fs::Status AppModel::setAssets (const std::string& path)
{
    if (fs::insideByIdentity (path, appDir_)) return fs::Status::fail ("assets_inside_app_folder", path);
    if (fs::insideByIdentity (path, dataDir_)) return fs::Status::fail ("assets_inside_data_root", path);
    if (fs::insideByIdentity (dataDir_, path)) return fs::Status::fail ("data_root_inside_assets", path);
    for (auto& r : reg_.roots()) if (r.kind == fs::RootKind::Assets) return fs::Status::fail ("assets_already_set", r.path);
    return addRoot (path, fs::RootKind::Assets, "assets");
}

std::vector<RootRow> AppModel::roots()
{
    std::vector<RootRow> out;
    for (auto& r : reg_.roots()) out.push_back ({ r.id, r.path, kindName (r.kind), "ok" });
    for (auto& f : failed_) out.push_back (f);
    return out;
}

std::string AppModel::backup (std::string& error)
{
    char stamp[32]; const std::time_t t = std::time (nullptr); std::strftime (stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", std::gmtime (&t));
    std::string rel;
    if (auto r = ud_.writeBackup (*writer_, "data", stamp, rel); ! r.ok) { error = r.message; return {}; }
    return rel;
}

std::string AppModel::workerStatus()
{
    std::string err;
    auto* w = pool_->get ("scan", err);
    if (! w) return "worker unavailable: " + err;
    mj::Value req = mj::Value::object(); req.set ("op", mj::Value::string ("selfcheck"));
    const auto r = w->call (req, 10000);
    if (r.kind != worker::CallResult::Ok) return std::string ("worker selfcheck failed: ") + worker::kindName (r.kind);
    const auto il = r.result.get ("integrity_rid").i;
    std::string s = "worker ok";
    if (il == 0x1000) s += ", Low integrity";
    else if (il >= 0) s += ", integrity " + std::to_string (il);
    if (r.result.get ("in_job").b) s += ", job memory limit " + std::to_string (r.result.get ("job_memory_limit").i >> 20) + " MB";
    return s;
}
} // namespace sld::app
