#include "SavedRoots.h"
#include <algorithm>

namespace sld::app
{
fs::RootKind rootKindFrom (const std::string& s)
{
    return s == "assets" ? fs::RootKind::Assets : s == "export" ? fs::RootKind::Export : s == "protected" ? fs::RootKind::Protected : fs::RootKind::Source;
}

namespace
{
// N20 R17-01: where a saved path leads AS TEXT through its links (also a dangling link, e.g. a drive not connected at
// start) is protected too - its own followLink entry: by identity at every check, and by path text - so removing the
// leftover link later in the session releases nothing
fs::Status followTarget (fs::RootRegistry& reg, const std::string& id, const std::string& path, fs::RootKind kind)
{
    std::string t;
    if (! fs::linkTextResolution (path, t) || t.empty() || t == path) return fs::Status::good();
    return reg.addOfflineLink (id + "-follow-target", t, kind);
}
} // namespace

bool registerSavedRoots (fs::RootRegistry& reg, std::vector<store::Row> rows, std::vector<RootRow>& failed, std::string& error)
{
    for (auto& r : rows)
    {   // N17 (ADV-5): a malformed saved root record is a controlled refusal, never an exception
        auto isS = [&] (size_t i) { return std::holds_alternative<std::string> (r[i]); };
        auto isI = [&] (size_t i) { return std::holds_alternative<std::int64_t> (r[i]); };
        auto isN = [&] (size_t i) { return std::holds_alternative<std::monostate> (r[i]); };
        if (! (r.size() == 6 && isS (0) && isS (1) && isS (2) && ((isI (3) && isI (4) && isI (5)) || (isN (3) && isN (4) && isN (5)))))
        { error = "saved roots unreadable: a saved root record is malformed (refusing to start without its protection)"; return false; }
    }
    {   // N17 (ADV-8) / N20 R15-04: the bootstrap bounds, here too, so --diagnose's replay refuses what a start refuses
        std::uint64_t bytes = 0, maxPath = 0;
        for (auto& r : rows)
        {
            for (size_t i = 0; i < 3; ++i) bytes += std::get<std::string> (r[i]).size();
            for (size_t i = 3; i < 6; ++i)                                   // as SQLite's length(CAST(x AS BLOB)) counts an integer
                if (std::holds_alternative<std::int64_t> (r[i])) bytes += std::to_string (std::get<std::int64_t> (r[i])).size();
            maxPath = std::max<std::uint64_t> (maxPath, std::get<std::string> (r[1]).size());
        }
        if (rows.size() > 100000 || bytes > (4ull << 20) || maxPath > (128ull << 10))
        { error = "saved roots unreadable: saved_roots_exceed_bootstrap_limit (" + std::to_string (rows.size()) + " roots, " + std::to_string (bytes) + " bytes; refusing to start without their protection)"; return false; }
    }
    // N20 R13-01: protected roots (sources...) are registered FIRST, export/assets roots after them - so an overlap is
    // always found on the writable side, which is then not used (never fatal); protection never depends on order
    std::stable_partition (rows.begin(), rows.end(), [] (const store::Row& r)
    { const auto& k = std::get<std::string> (r[2]); return k != "assets" && k != "export"; });
    for (auto& r : rows)
    {
        const auto id = std::get<std::string> (r[0]); const auto path = std::get<std::string> (r[1]); const auto kind = std::get<std::string> (r[2]);
        const auto kindE = rootKindFrom (kind);
        // N17: anything that is not explicitly a writable kind is protected (an unknown kind string never loses protection)
        const bool protectedKind = kind != "assets" && kind != "export";
        fs::FileIdentity saved; const bool haveSaved = std::holds_alternative<std::int64_t> (r[3]);
        if (haveSaved) { saved.volume = (std::uint64_t) std::get<std::int64_t> (r[3]); saved.idHigh = (std::uint64_t) std::get<std::int64_t> (r[4]); saved.idLow = (std::uint64_t) std::get<std::int64_t> (r[5]); }
        auto unresolved = [&] (const fs::Status& o) { error = "protection unresolved for saved " + kind + " root " + path + ": " + o.error + " " + o.detail; return false; };
        auto s = reg.add (id, path, kindE);
        if (s.ok && haveSaved && reg.find (id)->identity != saved)
        {   // a different folder now sits at the saved path
            if (protectedKind)
            {   // conservative: protect BOTH the new folder at the path and the old identity (it may reappear). N20
                // R2-04: the new folder is NOT the saved source - it is protected offline, never scanned or listed
                // under the old id (the owner adds it again if it is a library to index)
                const auto now = reg.find (id)->identity;
                reg.remove (id);
                if (auto o = reg.addOffline (id + "-at-path", path, kindE, now); ! o.ok) return unresolved (o);
                if (auto o = reg.addOffline (id + "-previous", path, kindE, saved); ! o.ok) return unresolved (o);
                // N20 R16-02: and whatever the saved path leads to at every check (a link at any level of it)
                if (auto o = reg.addOfflineLink (id + "-follow", path, kindE); ! o.ok) return unresolved (o);
            if (auto o = followTarget (reg, id, path, kindE); ! o.ok) return unresolved (o);
                failed.push_back ({ id, path, kind, "replaced by another folder (both protected; not indexed)" });
                continue;
            }
            reg.remove (id);
            failed.push_back ({ id, path, kind, "replaced by another folder (not used)" });
            continue;
        }
        if (s.ok) continue;
        if (! protectedKind)
        {   // N20 R1-14 / R10-03 / R13-01 / R14-01: an export/assets root that cannot be used for ANY reason (missing,
            // unsupported volume, not provable, overlapping a source, a link in its place...) is simply not used this
            // session - never written - and the library starts. Not registering a writable root withholds writes only.
            const bool missing = s.error == "open_failed" || s.error == "root_unavailable";
            failed.push_back ({ id, path, kind, missing ? std::string ("unavailable") : "unavailable: " + s.error + " (not written)" + (s.error == "not_disjoint" ? ": " + s.detail : std::string()) });
            continue;
        }
        const bool unavailable = s.error == "open_failed" || s.error == "root_unavailable";
        if (unavailable && haveSaved)
        {
            if (auto o = reg.addOffline (id, path, kindE, saved); ! o.ok) return unresolved (o);
            // N20 R16-02: a saved path that does not open NOW may lead somewhere later in the session (a drive connected,
            // a link one level up whose target appears): protected as resolved at every check
            if (auto o = reg.addOfflineLink (id + "-follow", path, kindE); ! o.ok) return unresolved (o);
            if (auto o = followTarget (reg, id, path, kindE); ! o.ok) return unresolved (o);
            failed.push_back ({ id, path, kind, "offline (still protected)" }); continue;
        }
        // N20 R14-02: a protected folder REPLACED BY A LINK (e.g. a library moved to another drive with a junction left
        // behind): protected by its saved identity (wherever it now is) AND by the folder the link leads to; not indexed
        // under the old id. The owner adds the new location if it is the library.
        const bool linkOrOther = s.error == "reparse_point" || s.error == "not_directory" || s.error == "identity_failed";
        if (linkOrOther && haveSaved)
        {   // N20 R15-03: the saved identity under the root's OWN id (so re-adding the moved folder relabels it and its
            // data follows); N20 R15-01: the link's target is protected as resolved at every check, not once at start
            if (auto o = reg.addOffline (id, path, kindE, saved); ! o.ok) return unresolved (o);
            if (auto o = reg.addOfflineLink (id + "-follow", path, kindE); ! o.ok) return unresolved (o);
            if (auto o = followTarget (reg, id, path, kindE); ! o.ok) return unresolved (o);
            failed.push_back ({ id, path, kind, "replaced by a link or file (" + s.error + "; protected; not indexed)" });
            continue;
        }
        return unresolved (s);                                                // fail closed
    }
    return true;
}
} // namespace sld::app
