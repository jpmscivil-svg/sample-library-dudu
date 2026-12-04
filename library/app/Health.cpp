// L0c C7 Health (design D1 C7, D2 4 C7): a read-only overview of what needs the owner's attention. Nothing here writes
// except resolveOffer (an explicit owner action through the reviewed reattach path).
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include "AppModel.h"
#include "scan/Follow.h"
#include <chrono>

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
    // B7-02: rows a stopped removal left behind are not files of the library
    h.duplicateFiles = discover_.scalarInt ("SELECT count(*) FROM files WHERE state = 'present' AND pcm_id IN (SELECT pcm_id FROM dup_pcm)"
                                            " AND root_id NOT IN (SELECT value FROM json_each (?))", { removedRootsJson() }).value_or (0);
    const std::pair<const char*, int> flags[] = { { "digital_silence", store::kFactDigitalSilence }, { "identical_channels", store::kFactIdenticalChannels },
        { "inverted_copy", store::kFactInvertedCopy }, { "silent_channel", store::kFactSilentChannel }, { "flat_top", store::kFactFlatTop },
        { "float", store::kFactFloat }, { "grid_below_container", store::kFactGridBelowContainer } };
    for (auto& [name, bit] : flags)
        h.facts[name] = discover_.scalarInt ("SELECT count(*) FROM files WHERE state = 'present' AND (facts_flags & ?) != 0", { (std::int64_t) bit }).value_or (0);
    h.factsToUpgrade = discover_.scalarInt ("SELECT count(*) FROM container_facts WHERE facts_version < ?", { (std::int64_t) store::kFactsVersion }).value_or (0);
    if (h.factsToUpgrade) h.advice.push_back (std::to_string (h.factsToUpgrade) + " file(s) have older measurements: they are upgraded after the next indexing.");
    // backups
    const auto list = listBackups();                              // newest first
    for (auto& b : list)
    {
        ++h.backups;
        if (b.automatic) h.lastAutoBackup = std::max (h.lastAutoBackup, b.modified); else h.lastBackup = std::max (h.lastBackup, b.modified);
    }
    if (h.backups == 0) h.advice.push_back ("No backup of your user data yet: make one (Backup).");
    else if (std::string d; ! verifyBackup (list.front().rel, d))    // B2-20: the newest backup is read back (data root only)
    { h.newestBackupInvalid = true; h.advice.push_back ("Your newest backup (" + list.front().rel + ") does not verify (" + d + "): make a new one (Backup)."); }
    return h;
}

namespace
{
// B3-08: per-key validation - a restored backup is untrusted, so a value is re-checked on every read, not only its size
bool settingValueValid (const std::string& key, const std::string& v)
{
    if (v.size() > 1024) return false;
    if (key == "ui.gain")
    {
        if (v.empty() || v.size() > 32) return false;
        char* end = nullptr; errno = 0;
        const double d = std::strtod (v.c_str(), &end);
        return errno == 0 && end == v.c_str() + v.size() && std::isfinite (d) && d >= 0.0 && d <= 1.0;
    }
    if (key == "ui.studio") return v == "0" || v == "1";
    return true;
}
}

double AppModel::gainSetting()
{
    const auto v = setting ("ui.gain", "0.7");
    const double d = std::strtod (v.c_str(), nullptr);
    return std::isfinite (d) ? std::clamp (d, 0.0, 1.0) : 0.7;
}

std::string AppModel::setting (const std::string& key, const std::string& fallback)
{
    if (closed_.load() || key.rfind ("ui.", 0) != 0) return fallback;
    std::vector<store::Row> r;
    if (! ud_.db().query ("SELECT value FROM settings WHERE key = ?", { key }, r).ok || r.empty()) return fallback;
    const auto v = str (r[0][0]);
    return settingValueValid (key, v) ? v : fallback;            // restored backups are untrusted (B3-08: per key)
}

bool AppModel::setSetting (const std::string& key, const std::string& value, std::string& error)
{
    if (closed_.load()) { error = "closed"; return false; }
    if (key.rfind ("ui.", 0) != 0 || key.size() > 64 || ! settingValueValid (key, value)) { error = "bad setting"; return false; }
    if (auto r = ud_.db().run ("INSERT INTO settings (key, value) VALUES (?, ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value", { key, value }); ! r.ok)
    { error = r.message; return false; }
    return true;
}

std::string AppModel::writeErrorReport (const std::vector<std::string>& recent, std::string& error)
{
    if (closed_.load()) { error = "closed"; return {}; }
    std::string t = "Sample Library Dudu - problem report\n";
    t += "worker: " + workerStatus() + "\n";
    const auto h = health();
    t += "sources: " + std::to_string (h.roots.size()) + " roots; quarantine " + std::to_string (h.quarantineTotal) + "; offers " + std::to_string (h.offersTotal)
         + "; invalid exports " + std::to_string (h.invalidTotal) + "; backups " + std::to_string (h.backups) + "\n";
    t += "advice:\n"; for (auto& a : h.advice) t += "  - " + a + "\n";
    t += "recent messages (newest last):\n";
    const std::size_t from = recent.size() > 200 ? recent.size() - 200 : 0;
    for (auto i = from; i < recent.size(); ++i) t += "  " + recent[i].substr (0, 1000) + "\n";
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::system_clock::now().time_since_epoch()).count();
    const auto rel = "reports/report-" + std::to_string ((long long) now) + ".txt";
    const auto wr = writer_->createNew ("data", rel, std::vector<std::uint8_t> (t.begin(), t.end()));
    if (! wr.status.ok) { error = wr.status.error + " " + wr.status.detail; return {}; }
    return dataDir_ + "/" + rel;
}

store::DbResult AppModel::resolveOffer (std::int64_t offerId, bool accept)
{
    if (closed_.load()) return { false, 0, "closed" };
    return scan::reattach (ud_, idx_, offerId, accept);
}
} // namespace sld::app
