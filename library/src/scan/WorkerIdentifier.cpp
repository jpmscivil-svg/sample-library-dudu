// L0b: see WorkerIdentifier.h
#include "WorkerIdentifier.h"
#include "util/MiniJson.h"

namespace sld::scan
{
IdentifyResult WorkerIdentifier::identify (const IdentifyRequest& q)
{
    IdentifyResult r;
    std::string err;
    mj::Value req = mj::Value::object();
    req.set ("op", mj::Value::string ("identify"));
    req.set ("root", mj::Value::string (q.rootPath));
    mj::Value rid = mj::Value::object();
    rid.set ("volume", mj::Value::integer ((std::int64_t) q.rootIdentity.volume));
    rid.set ("id_hi", mj::Value::integer ((std::int64_t) q.rootIdentity.idHigh));
    rid.set ("id_lo", mj::Value::integer ((std::int64_t) q.rootIdentity.idLow));
    req.set ("root_id", rid);
    req.set ("rel", mj::Value::string (q.rel));
    worker::CallResult c;
    for (int attempt = 0; ; ++attempt)
    {
        auto lease = pool_.lease ("scan", err, waitMs_);
        if (! lease) { r.status = IdentifyResult::Failed; r.detail = "no_worker: " + err; return r; }
        c = lease.get()->call (req, timeoutMs_);
        if (c.fatal()) lease.retire();
        // N20 R3-03: a crash is charged to the file only if it happens again in another worker (the crashed one is retired first)
        if (c.kind != worker::CallResult::Crashed || attempt == 1) break;
    }
    if (c.fatal())
    {
        r.status = IdentifyResult::Quarantined;
        r.detail = std::string (worker::kindName (c.kind)) + (c.detail.empty() ? "" : " " + c.detail);
        return r;
    }
    if (c.kind != worker::CallResult::Ok)
    {
        const auto& d = c.detail;
        r.detail = d;
        r.status = d == "busy" ? IdentifyResult::Busy : d == "missing" ? IdentifyResult::Missing : IdentifyResult::Failed;
        return r;
    }
    const auto& v = c.result;
    // binding: the result must be about exactly the file asked for
    const auto& echoId = v.get ("root_id");
    if (v.get ("rel").type != mj::Type::String || v.get ("rel").s != q.rel || echoId.type != mj::Type::Object
        || (std::uint64_t) echoId.get ("volume").i != q.rootIdentity.volume || (std::uint64_t) echoId.get ("id_hi").i != q.rootIdentity.idHigh
        || (std::uint64_t) echoId.get ("id_lo").i != q.rootIdentity.idLow)
    { r.status = IdentifyResult::Failed; r.detail = "result_not_bound_to_request"; return r; }
    const auto& fs = v.get ("fs");
    r.id = { (std::uint64_t) fs.get ("volume").i, (std::uint64_t) fs.get ("id_hi").i, (std::uint64_t) fs.get ("id_lo").i };
    r.size = (std::uint64_t) fs.get ("size").i;
    r.mtimeNs = fs.get ("mtime_ns").i;
    r.ctimeNs = fs.get ("ctime_ns").type == mj::Type::Int ? fs.get ("ctime_ns").i : 0;
    r.links = fs.get ("links").type == mj::Type::Int && fs.get ("links").i > 0 ? (std::uint64_t) fs.get ("links").i : 1;
    r.stable = v.get ("stable").type == mj::Type::Bool && v.get ("stable").b;
    r.contentHash = v.get ("content_hash").s;
    r.format = v.get ("format").s;
    const auto status = v.get ("status").s;
    if (status == "ok")
    {
        r.pcmId = v.get ("pcm_id").s;
        if (v.get ("facts").type == mj::Type::Object) r.factsJson = mj::write (v.get ("facts"));
        r.status = IdentifyResult::Ok;
    }
    else { r.status = IdentifyResult::Unsupported; r.detail = status + (v.get ("admission").s.empty() ? "" : " (" + v.get ("admission").s + ")"); }
    return r;
}
} // namespace sld::scan
