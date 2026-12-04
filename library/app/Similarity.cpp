// L0d D1 similarity - see AppModel.h. Descriptors are computed by scan workers; this process only does arithmetic on
// the stored vectors.
#include "AppModel.h"
#include "organise/Roles.h"
#include "worker/Dispatcher.h"
#include <algorithm>
#include <chrono>
#include <set>

namespace sld::app
{
namespace
{
std::string str (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); }
std::int64_t i64 (const store::Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : 0; }
} // namespace

AppModel::DescribeReport AppModel::describe (int maxItems, std::function<void (int, int)> onProgress)
{
    DescribeReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (scanRunning_.load()) { rep.error = "busy: indexing is running (similarity analysis follows it)"; return rep; }
    return describeImpl (maxItems, std::move (onProgress));
}

AppModel::DescribeReport AppModel::describeImpl (int maxItems, std::function<void (int, int)> onProgress)
{
    DescribeReport rep;
    const std::int64_t ver = similarity::kDescriptorVersion;
    // B3-17: rows whose stored descriptor did not decode are dropped here, so they are analysed again
    std::vector<std::string> unreadable;
    { std::lock_guard<std::mutex> g (simMu_); unreadable.swap (simUnreadable_); }
    for (auto& p : unreadable) (void) idx_.db().run ("DELETE FROM audio_descriptors WHERE pcm_id = ? AND descriptor_version = ?", { p, ver });
    // B3-04: a run resumes AFTER the last PcmId the previous run looked at (and wraps around), so rows that fail every
    // time (offline drive, deleted file, refused audio) are passed over instead of heading every window
    const std::string sel = "SELECT f.pcm_id, f.root_id, f.rel_path, f.fs_volume, f.fs_id_hi, f.fs_id_lo, f.size, f.mtime_ns, f.ctime_ns FROM files f"
                            " WHERE f.state = 'present' AND f.pcm_id IS NOT NULL AND f.weak_id = 0"
                            " AND NOT EXISTS (SELECT 1 FROM audio_descriptors d WHERE d.pcm_id = f.pcm_id AND d.descriptor_version = ?)"
                            " AND f.root_id NOT IN (SELECT value FROM json_each (?))";   // B5-05: never a removed source
    bool removedOk = false; const auto removed = removedRootsJson (&removedOk);
    if (! removedOk) { rep.error = "user data: the removed sources could not be read"; return rep; }   // B6-05 / B7
    std::vector<store::Row> rows;
    std::string cursor; { std::lock_guard<std::mutex> g (cursorMu_); cursor = describeCursor_; }
    const auto limit = (std::int64_t) std::max (0, maxItems);
    if (auto q = discover_.query (sel + " AND f.pcm_id > ? GROUP BY f.pcm_id ORDER BY f.pcm_id LIMIT ?", { ver, removed, cursor, limit }, rows); ! q.ok)
    { rep.error = "index: " + q.message; return rep; }
    if ((std::int64_t) rows.size() < limit && ! cursor.empty())
    {
        std::vector<store::Row> more;
        if (auto q = discover_.query (sel + " AND f.pcm_id <= ? GROUP BY f.pcm_id ORDER BY f.pcm_id LIMIT ?", { ver, removed, cursor, limit - (std::int64_t) rows.size() }, more); ! q.ok)
        { rep.error = "index: " + q.message; return rep; }
        for (auto& m : more) rows.push_back (std::move (m));
    }
    int done = 0;
    for (auto& r : rows)
    {
        if (closed_.load() || cancelRequested_.load()) { rep.cancelled = true; break; }
        { std::lock_guard<std::mutex> g (cursorMu_); describeCursor_ = str (r[0]); }
        const auto root = reg_.find (str (r[1]));
        mj::Value req = mj::Value::object(); std::string err;
        if (! root || ! worker::sourceRef (reg_, root->path + "/" + str (r[2]), req, err)) { ++rep.failed; continue; }
        req.set ("op", mj::Value::string ("descriptor"));
        auto lease = pool_->lease ("scan", err, 30000);
        if (! lease) { ++rep.failed; continue; }
        const auto res = lease.get()->call (req, 0);
        if (res.fatal()) { lease.retire(); ++rep.failed; continue; }
        if (res.kind != worker::CallResult::Ok) { ++rep.failed; continue; }
        const auto& fs = res.result.get ("fs");
        const bool same = res.result.get ("stable").b && fs.get ("volume").i == i64 (r[3]) && fs.get ("id_hi").i == i64 (r[4]) && fs.get ("id_lo").i == i64 (r[5])
                          && fs.get ("size").i == i64 (r[6]) && fs.get ("mtime_ns").i == i64 (r[7]) && fs.get ("ctime_ns").i == i64 (r[8]);
        if (! same) { ++rep.skippedChanged; continue; }
        similarity::Vec v;
        if (! similarity::decode (res.result.get ("descriptor").s, v)) { ++rep.failed; continue; }   // a worker reply is untrusted too
        if (auto w = idx_.db().run ("INSERT OR IGNORE INTO audio_descriptors (pcm_id, descriptor_version, vec) VALUES (?, ?, unhex (?))",
                                    { str (r[0]), ver, similarity::toStoredHex (v, res.result.get ("partial").b) }); ! w.ok)
        { rep.error = "index: " + w.message; break; }
        ++rep.described;
        if (onProgress) onProgress (++done, (int) rows.size());
    }
    rep.remaining = (int) discover_.scalarInt ("SELECT count(DISTINCT pcm_id) FROM files f WHERE state = 'present' AND pcm_id IS NOT NULL AND weak_id = 0"
                                               " AND NOT EXISTS (SELECT 1 FROM audio_descriptors d WHERE d.pcm_id = f.pcm_id AND d.descriptor_version = ?)"
                                               " AND f.root_id NOT IN (SELECT value FROM json_each (?))", { ver, removed }).value_or (0);
    if (rep.described || ! unreadable.empty()) { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }
    return rep;
}

bool AppModel::ensureSimilarityIndex (std::string& error)
{
    // simMu_ held by the caller
    if (! simDirty_) return true;
    simIndex_.clear(); simPcm_.clear(); simFamilies_.clear(); simUnreadable_.clear();
    std::vector<store::Row> rows;
    // B3-03: the family of an audio is its EFFECTIVE label - your label (user data) first, else the label of its first
    // present file (the same file a hit shows), computed exactly as labelOf does
    std::map<std::string, std::string> overrides;
    {
        std::vector<store::Row> o;
        if (auto q = ud_.db().query ("SELECT pcm_id, family FROM label_override", {}, o); ! q.ok) { error = "user data: " + q.message; return false; }
        for (auto& r : o) overrides[str (r[0])] = str (r[1]);
    }
    bool removedOk = true; const auto removedJson = removedRootsJson (&removedOk);
    if (! removedOk) { error = "user data: the removed sources could not be read"; return false; }   // B6-05: the cache stays dirty
    // B4-04: one row per present FILE of each analysed audio (ordered), so an audio copied into folders of different
    // families belongs to each of them; your label, when set, is its only family
    if (auto q = discover_.query ("SELECT d.pcm_id, hex (d.vec), f.label_family, f.label_ver, f.rel_path FROM audio_descriptors d"
                                  " JOIN files f ON f.pcm_id = d.pcm_id AND f.state = 'present' AND f.root_id NOT IN (SELECT value FROM json_each (?))"   // B5-05
                                  " WHERE d.descriptor_version = ? ORDER BY d.pcm_id, f.id",
                                  { removedJson, (std::int64_t) similarity::kDescriptorVersion }, rows); ! q.ok) { error = "index: " + q.message; return false; }
    simFamOf_.clear();
    auto famId = [this] (const std::string& fam) { return simFamilies_.emplace (fam, (int) simFamilies_.size()).first->second; };
    std::string lastPcm; bool lastAdded = false, lastOverridden = false;
    for (auto& r : rows)
    {
        const auto pcm = str (r[0]);
        if (pcm != lastPcm)
        {   // the first file of a new audio: its vector
            lastPcm = pcm; lastAdded = false; lastOverridden = false;
            similarity::Vec v;
            if (! similarity::fromStoredHex (str (r[1]), v)) { simUnreadable_.push_back (pcm); continue; }   // B3-17: re-analysed next pass
            int fam;
            if (auto o = overrides.find (pcm); o != overrides.end()) { fam = famId (o->second); lastOverridden = true; }
            else fam = famId (std::holds_alternative<std::int64_t> (r[3]) && std::get<std::int64_t> (r[3]) == organise::kLexiconVersion ? str (r[2]) : organise::labelFromPath (str (r[4])).family);
            simIndex_.add ((std::int64_t) simPcm_.size(), v, fam);
            simPcm_.push_back (pcm); simFamOf_.push_back (fam);
            lastAdded = true;
            continue;
        }
        if (! lastAdded || lastOverridden) continue;
        simIndex_.addFamily (famId (std::holds_alternative<std::int64_t> (r[3]) && std::get<std::int64_t> (r[3]) == organise::kLexiconVersion ? str (r[2]) : organise::labelFromPath (str (r[4])).family));
    }
    simIndex_.finalise();
    simDirty_ = false;
    return true;
}

std::vector<AppModel::SimilarHit> AppModel::similarHits (const similarity::Vec& v, std::int64_t excludeKey, int familyId, const SimilarQuery& q)
{
    std::vector<SimilarHit> out;
    const int fam = q.sameFamily ? familyId : -1;               // the query's family is the same partition as the index's (B3-03)
    std::set<std::string> removed;                               // a source being removed (or cut short by a quit) is never shown
    { std::vector<store::Row> rr; if (ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL", {}, rr).ok) for (auto& x : rr) removed.insert (str (x[0])); }
    std::string famName; for (auto& [n, id] : simFamilies_) if (id == fam) famName = n;
    for (auto& h : simIndex_.query (v, std::clamp (q.k, 1, 500), { q.timbre, q.envelope, q.pitch }, excludeKey, fam))
    {
        std::vector<store::Row> f;
        if (! discover_.query ("SELECT id, root_id, rel_path, format, content_hash, pcm_id, size FROM files WHERE pcm_id = ? AND state = 'present' ORDER BY id LIMIT 32",
                               { simPcm_[(size_t) h.key] }, f).ok || f.empty()) continue;
        // B4-04: the file shown is the first one of the asked family (a copy elsewhere may carry another label)
        const store::Row* pick = nullptr;
        for (auto& x : f)
        {
            if (removed.count (str (x[1]))) continue;
            if (fam >= 0)
            {
                DiscoverRow dr; dr.id = i64 (x[0]); dr.rel = str (x[2]); dr.pcmId = str (x[5]);
                if (labelOf (dr).family != famName) continue;
            }
            pick = &x; break;
        }
        if (pick == nullptr) continue;
        const auto& F = *pick;
        SimilarHit s;
        s.row.id = i64 (F[0]); s.row.rootId = str (F[1]); s.row.rel = str (F[2]); s.row.format = str (F[3]);
        s.row.contentHash = str (F[4]); s.row.pcmId = str (F[5]); s.row.size = i64 (F[6]);
        s.distance = h.distance; s.share = h.share; s.identical = h.identical;
        out.push_back (std::move (s));
    }
    return out;
}

std::vector<AppModel::SimilarHit> AppModel::similarTo (const DiscoverRow& row, const SimilarQuery& q, std::string* error)
{
    std::string e;
    if (closed_.load()) { if (error) *error = "closed"; return {}; }
    std::lock_guard<std::mutex> g (simMu_);
    if (! ensureSimilarityIndex (e)) { if (error) *error = e; return {}; }
    std::int64_t key = -1;
    for (std::size_t i = 0; i < simPcm_.size(); ++i) if (simPcm_[i] == row.pcmId) { key = (std::int64_t) i; break; }
    if (key < 0)
    {
        const bool bad = std::find (simUnreadable_.begin(), simUnreadable_.end(), row.pcmId) != simUnreadable_.end();
        if (error) *error = bad ? "descriptor_unreadable: its stored analysis is damaged; it is analysed again after the next indexing"
                                : "not_analysed: this sound has no similarity analysis yet (it follows indexing)";
        return {};
    }
    std::vector<store::Row> r;
    if (! discover_.query ("SELECT hex (vec) FROM audio_descriptors WHERE pcm_id = ? AND descriptor_version = ?", { row.pcmId, (std::int64_t) similarity::kDescriptorVersion }, r).ok || r.empty())
    { if (error) *error = "not_analysed"; return {}; }
    similarity::Vec v;
    if (! similarity::fromStoredHex (str (r[0][0]), v)) { if (error) *error = "descriptor_unreadable"; return {}; }
    // B4-04: "same family" means the family shown for the row you selected (labelOf), not another copy's
    int fam = -1;
    if (q.sameFamily)
    {
        const auto it = simFamilies_.find (labelOf (row).family);
        if (it == simFamilies_.end()) return {};                         // no other analysed audio of that family
        fam = it->second;
    }
    return similarHits (v, key, fam, q);
}

std::vector<AppModel::SimilarHit> AppModel::similarToFile (const std::string& absPath, const SimilarQuery& q, std::string* error,
                                                          const std::atomic<bool>* cancel, int leaseWaitMs)
{
    if (closed_.load()) { if (error) *error = "closed"; return {}; }
    // the reference may be anywhere (outside every root): opened read-only beneath its own folder, by a worker
    const auto slash = absPath.find_last_of ("/\\");
    if (slash == std::string::npos || slash + 1 >= absPath.size()) { if (error) *error = "not a file path"; return {}; }
    auto req = worker::sourceRefIn (absPath.substr (0, slash), absPath.substr (slash + 1));
    req.set ("op", mj::Value::string ("descriptor"));
    std::string err;
    // B3-05: a bounded, cancellable wait for a worker (200 ms slices); the default is short because a caller may be the
    // message thread - the shell runs it on a job thread with a longer wait and a cancel
    worker::WorkerPool::Lease lease;
    const int wait = std::clamp (leaseWaitMs, 0, 30000);
    for (int waited = 0; ! lease; waited += 200)
    {
        if (cancel && cancel->load()) { if (error) *error = "cancelled"; return {}; }
        lease = pool_->lease ("scan", err, std::min (200, std::max (1, wait - waited)));
        if (! lease && waited + 200 >= wait) break;
    }
    if (! lease) { if (error) *error = "busy: both workers are in use (indexing or a kit job) - try again in a moment"; return {}; }
    const auto res = lease.get()->call (req, 0, cancel);
    if (res.fatal()) lease.retire();
    if (cancel && cancel->load()) { if (error) *error = "cancelled"; return {}; }
    if (res.kind != worker::CallResult::Ok) { if (error) *error = res.detail.empty() ? "worker" : res.detail; return {}; }
    similarity::Vec v;
    if (! similarity::decode (res.result.get ("descriptor").s, v)) { if (error) *error = "descriptor_unreadable"; return {}; }
    std::lock_guard<std::mutex> g (simMu_);
    if (! ensureSimilarityIndex (err)) { if (error) *error = err; return {}; }
    auto q2 = q; q2.sameFamily = false;                                  // an outside file has no label partition
    return similarHits (v, -1, -1, q2);
}
} // namespace sld::app
