// L0d D1 similarity - see AppModel.h. Descriptors are computed by scan workers; this process only does arithmetic on
// the stored vectors.
#include "AppModel.h"
#include "organise/Roles.h"
#include "worker/Dispatcher.h"
#include <algorithm>
#include <chrono>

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
                            " AND NOT EXISTS (SELECT 1 FROM audio_descriptors d WHERE d.pcm_id = f.pcm_id AND d.descriptor_version = ?)";
    std::vector<store::Row> rows;
    std::string cursor; { std::lock_guard<std::mutex> g (cursorMu_); cursor = describeCursor_; }
    const auto limit = (std::int64_t) std::max (0, maxItems);
    if (auto q = discover_.query (sel + " AND f.pcm_id > ? GROUP BY f.pcm_id ORDER BY f.pcm_id LIMIT ?", { ver, cursor, limit }, rows); ! q.ok)
    { rep.error = "index: " + q.message; return rep; }
    if ((std::int64_t) rows.size() < limit && ! cursor.empty())
    {
        std::vector<store::Row> more;
        if (auto q = discover_.query (sel + " AND f.pcm_id <= ? GROUP BY f.pcm_id ORDER BY f.pcm_id LIMIT ?", { ver, cursor, limit - (std::int64_t) rows.size() }, more); ! q.ok)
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
                                               " AND NOT EXISTS (SELECT 1 FROM audio_descriptors d WHERE d.pcm_id = f.pcm_id AND d.descriptor_version = ?)", { ver }).value_or (0);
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
    if (auto q = discover_.query ("SELECT d.pcm_id, hex (d.vec), f.label_family, f.label_ver, f.rel_path FROM audio_descriptors d"
                                  " JOIN files f ON f.id = (SELECT min (g.id) FROM files g WHERE g.pcm_id = d.pcm_id AND g.state = 'present')"
                                  " WHERE d.descriptor_version = ? ORDER BY d.pcm_id",
                                  { (std::int64_t) similarity::kDescriptorVersion }, rows); ! q.ok) { error = "index: " + q.message; return false; }
    simFamOf_.clear();
    for (auto& r : rows)
    {
        similarity::Vec v;
        if (! similarity::fromStoredHex (str (r[1]), v)) { simUnreadable_.push_back (str (r[0])); continue; }   // B3-17: re-analysed next pass
        std::string fam;
        if (auto o = overrides.find (str (r[0])); o != overrides.end()) fam = o->second;
        else if (std::holds_alternative<std::int64_t> (r[3]) && std::get<std::int64_t> (r[3]) == organise::kLexiconVersion) fam = str (r[2]);
        else fam = organise::labelFromPath (str (r[4])).family;
        auto it = simFamilies_.emplace (fam, (int) simFamilies_.size()).first;
        simIndex_.add ((std::int64_t) simPcm_.size(), v, it->second);
        simPcm_.push_back (str (r[0])); simFamOf_.push_back (it->second);
    }
    simIndex_.finalise();
    simDirty_ = false;
    return true;
}

std::vector<AppModel::SimilarHit> AppModel::similarHits (const similarity::Vec& v, std::int64_t excludeKey, int familyId, const SimilarQuery& q)
{
    std::vector<SimilarHit> out;
    const int fam = q.sameFamily ? familyId : -1;               // the query's family is the same partition as the index's (B3-03)
    for (auto& h : simIndex_.query (v, std::clamp (q.k, 1, 500), { q.timbre, q.envelope, q.pitch }, excludeKey, fam))
    {
        std::vector<store::Row> f;
        if (! discover_.query ("SELECT id, root_id, rel_path, format, content_hash, pcm_id, size FROM files WHERE pcm_id = ? AND state = 'present' ORDER BY id LIMIT 1",
                               { simPcm_[(size_t) h.key] }, f).ok || f.empty()) continue;
        SimilarHit s;
        s.row.id = i64 (f[0][0]); s.row.rootId = str (f[0][1]); s.row.rel = str (f[0][2]); s.row.format = str (f[0][3]);
        s.row.contentHash = str (f[0][4]); s.row.pcmId = str (f[0][5]); s.row.size = i64 (f[0][6]);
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
    return similarHits (v, key, simFamOf_[(size_t) key], q);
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
