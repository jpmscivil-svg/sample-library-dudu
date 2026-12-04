// L0c C7 Health (design D1 C7, D2 4 C7): a read-only overview of what needs the owner's attention. Nothing here writes
// except resolveOffer (an explicit owner action through the reviewed reattach path).
#include "AppModel.h"
#include "scan/Follow.h"

namespace sld::app
{
namespace
{
std::string str (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); }
std::int64_t num (const store::Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : 0; }
} // namespace

AppModel::HealthReport AppModel::health()
{
    HealthReport h;
    if (closed_.load()) { h.error = "closed"; return h; }
    const auto cap = (std::int64_t) kHealthListCap;
    // sources: state and counts (index), removed / offline
    for (auto& r : roots())
    {
        HealthReport::Root x { r.id, r.path, r.kind, r.state };
        if (r.kind == "source")
        {
            std::vector<store::Row> c;
            if (discover_.query ("SELECT sum(state = 'present' AND pcm_id IS NOT NULL), sum(state = 'missing'), sum(state = 'present' AND pcm_id IS NULL) FROM files WHERE root_id = ?", { r.id }, c).ok && ! c.empty())
            { x.present = num (c[0][0]); x.missing = num (c[0][1]); x.notPlayable = num (c[0][2]); }
            if (r.state == "removed") h.advice.push_back ("Source '" + r.path + "' was removed: its user data is kept - restore it to use it again.");
            else if (r.state != "ok") h.advice.push_back ("Source '" + r.path + "' is " + r.state + ": connect it and index again.");
            else if (x.missing > 0) h.advice.push_back (std::to_string (x.missing) + " file(s) of '" + r.path + "' are missing: their user data is kept; index again after reconnecting or moving them back.");
        }
        h.roots.push_back (std::move (x));
    }
    // quarantine (index)
    {
        std::vector<store::Row> q;
        h.quarantineTotal = discover_.scalarInt ("SELECT count(*) FROM quarantine", {}).value_or (0);
        if (discover_.query ("SELECT coalesce (location, ''), op, reason, coalesce (detail, ''), at FROM quarantine ORDER BY at DESC LIMIT ?", { cap }, q).ok)
            for (auto& r : q) h.quarantine.push_back ({ str (r[0]), str (r[1]), str (r[2]), str (r[3]), num (r[4]) });
        if (h.quarantineTotal) h.advice.push_back (std::to_string (h.quarantineTotal) + " file(s) are quarantined (they stopped a worker): they are retried when they change.");
    }
    // re-attach offers and invalid publications (user data)
    {
        std::vector<store::Row> o;
        h.offersTotal = ud_.db().scalarInt ("SELECT count(*) FROM reattach_offers", {}).value_or (0);
        if (ud_.db().query ("SELECT id, location, reason, created_at FROM reattach_offers ORDER BY id LIMIT ?", { cap }, o).ok)
            for (auto& r : o) h.offers.push_back ({ num (r[0]), str (r[1]), str (r[2]), num (r[3]) });
        if (h.offersTotal) h.advice.push_back (std::to_string (h.offersTotal) + " re-attach offer(s): user data of a replaced or moved file waits for your decision.");
        std::vector<store::Row> p;
        h.invalidTotal = ud_.db().scalarInt ("SELECT count(*) FROM invalid_publications", {}).value_or (0);
        if (ud_.db().query ("SELECT root_id, rel, abs_path, reason, at FROM invalid_publications ORDER BY at DESC LIMIT ?", { cap }, p).ok)
            for (auto& r : p) h.invalidPublications.push_back ({ str (r[0]), str (r[1]), str (r[2]), str (r[3]), num (r[4]) });
        if (h.invalidTotal) h.advice.push_back (std::to_string (h.invalidTotal) + " export(s) failed verification and are NOT usable: delete them yourself when convenient (the library never deletes your files).");
    }
    // duplicates and measured facts (index)
    h.duplicateAudio = discover_.scalarInt ("SELECT count(*) FROM dup_pcm", {}).value_or (0);
    h.duplicateFiles = discover_.scalarInt ("SELECT count(*) FROM files WHERE state = 'present' AND pcm_id IN (SELECT pcm_id FROM dup_pcm)", {}).value_or (0);
    const std::pair<const char*, int> flags[] = { { "digital_silence", store::kFactDigitalSilence }, { "identical_channels", store::kFactIdenticalChannels },
        { "inverted_copy", store::kFactInvertedCopy }, { "silent_channel", store::kFactSilentChannel }, { "flat_top", store::kFactFlatTop },
        { "float", store::kFactFloat }, { "grid_below_container", store::kFactGridBelowContainer } };
    for (auto& [name, bit] : flags)
        h.facts[name] = discover_.scalarInt ("SELECT count(*) FROM files WHERE state = 'present' AND (facts_flags & ?) != 0", { (std::int64_t) bit }).value_or (0);
    h.factsToUpgrade = discover_.scalarInt ("SELECT count(*) FROM container_facts WHERE facts_version < ?", { (std::int64_t) store::kFactsVersion }).value_or (0);
    if (h.factsToUpgrade) h.advice.push_back (std::to_string (h.factsToUpgrade) + " file(s) have older measurements: they are upgraded after the next indexing.");
    // backups
    for (auto& b : listBackups())
    {
        ++h.backups;
        if (b.automatic) h.lastAutoBackup = std::max (h.lastAutoBackup, b.modified); else h.lastBackup = std::max (h.lastBackup, b.modified);
    }
    if (h.backups == 0) h.advice.push_back ("No backup of your user data yet: make one (Backup).");
    return h;
}

store::DbResult AppModel::resolveOffer (std::int64_t offerId, bool accept)
{
    if (closed_.load()) return { false, 0, "closed" };
    return scan::reattach (ud_, idx_, offerId, accept);
}
} // namespace sld::app
