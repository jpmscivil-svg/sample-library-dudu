// Sample Library Dudu - L0b scanner (see Scanner.h)
#include "Scanner.h"
#include "util/Platform.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <thread>

namespace sld::scan
{
namespace
{
using store::Row;
using store::Value;
std::int64_t i64 (std::uint64_t v) { return (std::int64_t) v; }
std::uint64_t u64 (const Value& v) { return std::holds_alternative<std::int64_t> (v) ? (std::uint64_t) std::get<std::int64_t> (v) : 0; }
std::int64_t asInt (const Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : 0; }
std::string asText (const Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); }
bool isNull (const Value& v) { return std::holds_alternative<std::monostate> (v); }
Value textOrNull (const std::string& s) { return s.empty() ? Value {} : Value { s }; }
std::int64_t wallMs() { return (std::int64_t) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::system_clock::now().time_since_epoch()).count(); }

std::string lowerExt (const std::string& name)
{
    const auto dot = name.find_last_of ('.');
    if (dot == std::string::npos || dot == 0) return {};
    std::string e = name.substr (dot);
    for (auto& c : e) c = (char) std::tolower ((unsigned char) c);
    return e;
}
std::string join (const std::string& dir, const std::string& name) { return dir.empty() ? name : dir + "/" + name; }
bool addressable (const std::string& rel)
{
    std::vector<std::string> c;
#ifndef _WIN32
    if (rel.find ('\\') != std::string::npos) return false;   // would be read as a separator: never guess
#endif
    return fs::splitRelativePath (rel, c).ok;
}

struct Existing { std::int64_t rowId = 0; fs::FileIdentity id; std::uint64_t size = 0; std::int64_t mtime = 0, ctime = 0, generation = 0; std::string state, contentHash; };

struct Verdict { std::string state, detail; bool verified = false; };
Verdict judge (const IdentifyResult& r, const fs::DirEntry& listed)
{
    switch (r.status)
    {
        case IdentifyResult::Ok:
            if (! r.stable) return { "unstable", "changed while it was read" };
            if (r.id != listed.id || r.size != listed.size || r.mtimeNs != listed.mtimeNs) return { "unstable", "not the file that was listed (identity, size or LastWrite differs)" };
            if (r.contentHash.empty()) return { "failed", "no content identity" };
            return { "present", "", true };
        case IdentifyResult::Unstable:    return { "unstable", r.detail.empty() ? "changed while it was read" : r.detail };
        case IdentifyResult::Busy:        return { "busy", r.detail.empty() ? "held by a writer" : r.detail };
        case IdentifyResult::Unsupported: return { "unsupported", r.detail };
        case IdentifyResult::Quarantined: return { "quarantined", r.detail };
        case IdentifyResult::Missing:     return { "gone", r.detail };
        case IdentifyResult::Failed:      break;
    }
    return { "failed", r.detail };
}
} // namespace

ScanReport Scanner::scanRoot (const std::string& rootId, const ScanOptions& opt)
{
    ScanReport rep;
    cancel_.store (false);
    auto& db = idx_.db();
    auto point = [&] (const char* p) { if (opt.testPoint) opt.testPoint (p); };
    auto storeFail = [&] (const store::DbResult& r, const std::string& what) { rep.error = what + ": " + r.message; return rep; };
    const auto* root = reg_.find (rootId);
    if (! root || root->kind != fs::RootKind::Source) { rep.error = "not_a_source_root: " + rootId; return rep; }

    // an offline or swapped root is not touched at all (N01 §5.4: offline stays offline, user metadata never expires)
    {
        auto probe = fs::listBeneath (root->path, root->identity, "", 1);
        if (! probe.status.ok && (probe.status.error == "root_unavailable" || probe.status.error == "root_swapped")) { rep.offline = true; rep.error = probe.status.error; return rep; }
    }

    // the open generation is resumed; otherwise a new one starts with the root directory pending
    {
        std::vector<Row> g;
        if (auto r = db.query ("SELECT generation FROM generations WHERE root_id = ? AND completed_at IS NULL ORDER BY generation DESC LIMIT 1", { rootId }, g); ! r.ok) return storeFail (r, "generation");
        if (! g.empty()) rep.generation = asInt (g[0][0]);
        else
        {
            store::Db::Tx tx (db);
            if (! tx.active()) return storeFail (tx.beginResult(), "begin");
            const auto mx = db.scalarInt ("SELECT coalesce(max(generation), 0) FROM generations WHERE root_id = ?", { rootId });
            rep.generation = mx.value_or (0) + 1;
            if (auto r = db.run ("INSERT INTO generations (root_id, generation, started_at, completed_at) VALUES (?, ?, ?, NULL)", { rootId, rep.generation, wallMs() }); ! r.ok) return storeFail (r, "generation");
            if (auto r = db.run ("INSERT INTO scan_dirs (root_id, generation, rel_dir, state) VALUES (?, ?, '', 'pending')", { rootId, rep.generation }); ! r.ok) return storeFail (r, "generation");
            if (auto r = tx.commit(); ! r.ok) return storeFail (r, "commit");
        }
    }
    const std::int64_t G = rep.generation;
    point ("generation_open");

    Progress prog;
    for (;;)
    {
        if (cancel_.load()) { rep.cancelled = true; return rep; }
        std::vector<Row> next;
        if (auto r = db.query ("SELECT rel_dir FROM scan_dirs WHERE root_id = ? AND generation = ? AND state = 'pending' ORDER BY rel_dir LIMIT 1", { rootId, G }, next); ! r.ok) return storeFail (r, "next");
        if (next.empty())
        {
            point ("before_complete");
            store::Db::Tx tx (db);
            if (! tx.active()) return storeFail (tx.beginResult(), "begin");
            // N01 §5.2 rename/move: a file at a NEW location with the same (strong) FsInstanceId and the same ContentHash
            // as a missing row, in any root, is that item moved: location-scoped user data follows it (applied to the
            // user-data authority by applyIndexEvents). Weak ids (FAT fallback) never match.
            std::vector<Row> pairs;
            if (auto r = db.query ("SELECT x.id, x.root_id, x.rel_path, y.id, y.root_id, y.rel_path, x.content_hash, x.pcm_id FROM files x JOIN files y"
                                   " ON y.fs_volume = x.fs_volume AND y.fs_id_hi = x.fs_id_hi AND y.fs_id_lo = x.fs_id_lo AND y.content_hash = x.content_hash"
                                   " WHERE x.new_location = 1 AND x.state = 'present' AND x.weak_id = 0 AND y.state = 'missing' AND y.weak_id = 0 AND y.id <> x.id"
                                   " ORDER BY x.id, y.id", {}, pairs); ! r.ok) return storeFail (r, "moves");
            std::set<std::int64_t> usedX, usedY;
            for (auto& p : pairs)
            {
                const auto xid = asInt (p[0]), yid = asInt (p[3]);
                if (usedX.count (xid) || usedY.count (yid)) continue;
                usedX.insert (xid); usedY.insert (yid);
                if (auto r = db.run ("INSERT INTO index_events (kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, new_content_hash, new_pcm_id, generation, at)"
                                     " VALUES ('moved', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", { p[1], p[2], p[4], p[5], p[6], p[7], p[6], p[7], G, wallMs() }); ! r.ok) return storeFail (r, "moves");
                if (auto r = db.run ("UPDATE files SET state = 'moved', detail = ? WHERE id = ?", { asText (p[1]) + ":" + asText (p[2]), yid }); ! r.ok) return storeFail (r, "moves");
                if (auto r = db.run ("UPDATE files SET new_location = 0 WHERE id = ?", { xid }); ! r.ok) return storeFail (r, "moves");
                ++rep.moved;
            }
            // W4: candidates of this root inserted before this generation stop being move targets (they had one full
            // generation of their own root in which a matching disappearance could be seen)
            if (auto r = db.run ("UPDATE files SET new_location = 0 WHERE root_id = ? AND new_location = 1 AND born_gen < ?", { rootId, G }); ! r.ok) return storeFail (r, "expire");
            if (auto r = db.run ("UPDATE generations SET completed_at = ? WHERE root_id = ? AND generation = ?", { wallMs(), rootId, G }); ! r.ok) return storeFail (r, "complete");
            if (auto r = tx.commit(); ! r.ok) return storeFail (r, "commit");
            rep.completed = true;
            point ("completed");
            return rep;
        }
        const std::string D = asText (next[0][0]);
        prog.currentDir = D;
        point ("before_list");
        auto L = fs::listBeneath (root->path, root->identity, D, opt.maxEntriesPerDir);
        point ("after_list");
        if (! L.status.ok)
        {
            if (L.status.error == "root_unavailable" || L.status.error == "root_swapped") { rep.offline = true; rep.error = L.status.error; return rep; }
            // unreadable (or vanished since its parent listed it): every previous row is KEPT
            const std::string st = (L.status.error == "missing" || L.status.error == "not_a_directory") ? "gone" : "unreadable";
            (st == "gone" ? rep.goneDirs : rep.unreadableDirs)++;
            if (auto r = db.run ("UPDATE scan_dirs SET state = ?, detail = ? WHERE root_id = ? AND generation = ? AND rel_dir = ?", { st, L.status.error + " " + L.status.detail, rootId, G, D }); ! r.ok) return storeFail (r, "dir");
            point ("after_dir_done");
            continue;
        }
        ++rep.dirs;

        std::vector<std::string> subdirs;
        std::vector<const fs::DirEntry*> files;
        for (const auto& e : L.entries)
        {
            const std::string rel = join (D, e.name);
            if (e.kind == fs::DirEntry::Link) { ++rep.links; continue; }
            if (e.kind == fs::DirEntry::Other) { ++rep.others; continue; }
            if (e.badName || ! addressable (rel)) { ++rep.skippedNames; continue; }
            if (e.kind == fs::DirEntry::Dir) subdirs.push_back (e.name);
            else if (opt.extensions.count (lowerExt (e.name))) files.push_back (&e);
        }
        std::sort (subdirs.begin(), subdirs.end());
        rep.files += (std::int64_t) files.size();

        // what the index already knows about this directory
        std::map<std::string, Existing> known;
        {
            std::vector<Row> rows;
            if (auto r = db.query ("SELECT id, rel_path, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, ctime_ns, generation, state, content_hash FROM files WHERE root_id = ? AND dir_rel = ?", { rootId, D }, rows); ! r.ok) return storeFail (r, "known");
            for (auto& r : rows)
            {
                Existing x; x.rowId = asInt (r[0]); x.id = { u64 (r[2]), u64 (r[3]), u64 (r[4]) }; x.size = u64 (r[5]); x.mtime = asInt (r[6]); x.ctime = asInt (r[7]);
                x.generation = asInt (r[8]); x.state = asText (r[9]); x.contentHash = isNull (r[10]) ? std::string() : asText (r[10]);
                known[asText (r[1])] = x;
            }
        }
        std::vector<std::int64_t> unchanged;
        std::vector<const fs::DirEntry*> todo, stillQuarantined;
        for (auto* e : files)
        {
            const auto it = known.find (join (D, e->name));
            const bool sameMeta = it != known.end() && it->second.id == e->id && it->second.size == e->size && it->second.mtime == e->mtimeNs && it->second.ctime == e->ctimeNs;
            if (sameMeta && it->second.generation == G) continue;                                   // committed in this generation (resume)
            if (sameMeta && ! opt.verify && it->second.state == "present" && ! it->second.contentHash.empty()) { unchanged.push_back (it->second.rowId); continue; }
            // N01 §3: a quarantined item is skipped while its key (FsInstanceId + size + LastWrite) is unchanged
            if (db.scalarInt ("SELECT count(*) FROM quarantine WHERE fs_volume = ? AND fs_id_hi = ? AND fs_id_lo = ? AND size = ? AND mtime_ns = ?",
                              { i64 (e->id.volume), i64 (e->id.idHigh), i64 (e->id.idLow), i64 (e->size), e->mtimeNs }).value_or (0) > 0)
            { stillQuarantined.push_back (e); continue; }
            todo.push_back (e);
        }

        // bounded identification: chunks of batchSize, at most `threads` at a time, one transaction per chunk
        for (size_t base = 0; base < todo.size(); base += opt.batchSize)
        {
            if (cancel_.load()) { rep.cancelled = true; return rep; }
            const size_t n = std::min (opt.batchSize, todo.size() - base);
            std::vector<IdentifyResult> res (n);
            std::atomic<size_t> nextItem { 0 };
            auto work = [&]
            {
                for (size_t k; (k = nextItem.fetch_add (1)) < n;)
                {
                    IdentifyRequest q { rootId, root->path, join (D, todo[base + k]->name), root->identity, *todo[base + k] };
                    try { res[k] = id_.identify (q); }
                    catch (...) { res[k].status = IdentifyResult::Failed; res[k].detail = "identifier exception"; }
                }
            };
            const int t = std::max (1, std::min (opt.threads, (int) n));
            std::vector<std::thread> pool;
            for (int i = 1; i < t; ++i) pool.emplace_back (work);
            work();
            for (auto& th : pool) th.join();

            store::Db::Tx tx (db);
            if (! tx.active()) return storeFail (tx.beginResult(), "begin");
            for (size_t k = 0; k < n; ++k)
            {
                const auto& e = *todo[base + k];
                const auto v = judge (res[k], e);
                if (v.state == "gone") { ++rep.failed; continue; }   // vanished between listing and open: absent, see "missing" below
                if (v.state == "present") ++rep.identified;
                else if (v.state == "unstable") ++rep.unstable;
                else if (v.state == "busy") ++rep.busy;
                else if (v.state == "unsupported") ++rep.unsupported;
                else if (v.state == "quarantined") ++rep.quarantined;
                else ++rep.failed;
                const bool keepContent = v.verified || (v.state == "unsupported" && res[k].stable && res[k].id == e.id && res[k].size == e.size && res[k].mtimeNs == e.mtimeNs && ! res[k].contentHash.empty());
                const auto prev = known.find (join (D, e.name));
                // N01 §5.2 replacement: a verified item at this Location is now a different file (FsInstanceId) or
                // different bytes (ContentHash). Recorded only once the new file is itself verified.
                if (v.verified && prev != known.end() && prev->second.state == "present" && ! prev->second.contentHash.empty()
                    && (prev->second.id != e.id || prev->second.contentHash != res[k].contentHash))
                    if (auto r = db.run ("INSERT INTO index_events (kind, root_id, rel_path, old_content_hash, old_pcm_id, new_content_hash, new_pcm_id, generation, at)"
                                         " SELECT 'replaced', ?, ?, content_hash, pcm_id, ?, ?, ?, ? FROM files WHERE id = ?",
                                         { rootId, join (D, e.name), res[k].contentHash, res[k].pcmId, G, wallMs(), prev->second.rowId }); ! r.ok) return storeFail (r, "event");
                const Row row { rootId, join (D, e.name), D, i64 (e.id.volume), i64 (e.id.idHigh), i64 (e.id.idLow), i64 (e.size), e.mtimeNs, e.ctimeNs,
                                (std::int64_t) (e.weakId ? 1 : 0), keepContent ? textOrNull (res[k].contentHash) : Value {}, v.verified ? textOrNull (res[k].pcmId) : Value {},
                                keepContent ? textOrNull (res[k].format) : Value {}, G, v.state, textOrNull (v.detail), (std::int64_t) (prev == known.end() && res[k].links <= 1 ? 1 : 0),
                                v.verified ? Value { (std::int64_t) store::factsFlags (res[k].factsJson) } : Value {}, G };
                if (auto r = db.run ("INSERT INTO files (root_id, rel_path, dir_rel, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, ctime_ns, weak_id, content_hash, pcm_id, format, generation, state, detail, new_location, facts_flags, born_gen)"
                                     " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"
                                     " ON CONFLICT (root_id, rel_path) DO UPDATE SET dir_rel = excluded.dir_rel, fs_volume = excluded.fs_volume, fs_id_hi = excluded.fs_id_hi,"
                                     " fs_id_lo = excluded.fs_id_lo, size = excluded.size, mtime_ns = excluded.mtime_ns, ctime_ns = excluded.ctime_ns, weak_id = excluded.weak_id,"
                                     " content_hash = excluded.content_hash, pcm_id = excluded.pcm_id, format = excluded.format, generation = excluded.generation,"
                                     " state = excluded.state, detail = excluded.detail, facts_flags = excluded.facts_flags", row); ! r.ok) return storeFail (r, "file");
                if (res[k].status == IdentifyResult::Quarantined)
                    if (auto r = db.run ("INSERT OR REPLACE INTO quarantine (fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, location, op, reason, detail, at) VALUES (?, ?, ?, ?, ?, ?, 'identify', ?, NULL, ?)",
                                         { i64 (e.id.volume), i64 (e.id.idHigh), i64 (e.id.idLow), i64 (e.size), e.mtimeNs, rootId + ":" + join (D, e.name), res[k].detail, wallMs() }); ! r.ok) return storeFail (r, "quarantine");
                if (v.verified && ! res[k].factsJson.empty())
                    if (auto r = db.run ("INSERT OR IGNORE INTO container_facts (content_hash, format, json, facts_version) VALUES (?, ?, ?, 1)", { res[k].contentHash, res[k].format, res[k].factsJson }); ! r.ok) return storeFail (r, "facts");
            }
            point ("before_batch_commit");
            if (auto r = tx.commit(); ! r.ok) return storeFail (r, "commit");
            prog.filesDone += (std::int64_t) n;
            point ("after_batch");
        }

        // the directory is complete: its subdirectories become pending, unchanged files join the generation, files that
        // were not listed (and subtrees of subdirectories that are no longer there) are missing
        point ("before_dir_done");
        {
            store::Db::Tx tx (db);
            if (! tx.active()) return storeFail (tx.beginResult(), "begin");
            for (const auto& s : subdirs)
                if (auto r = db.run ("INSERT OR IGNORE INTO scan_dirs (root_id, generation, rel_dir, state) VALUES (?, ?, ?, 'pending')", { rootId, G, join (D, s) }); ! r.ok) return storeFail (r, "subdir");
            for (auto rowId : unchanged)
                if (auto r = db.run ("UPDATE files SET generation = ? WHERE id = ?", { G, rowId }); ! r.ok) return storeFail (r, "unchanged");
            for (auto* e : stillQuarantined)
            {
                ++rep.quarantined;
                if (auto r = db.run ("INSERT INTO files (root_id, rel_path, dir_rel, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, ctime_ns, weak_id, generation, state, detail)"
                                     " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'quarantined', 'unchanged since it was quarantined')"
                                     " ON CONFLICT (root_id, rel_path) DO UPDATE SET fs_volume = excluded.fs_volume, fs_id_hi = excluded.fs_id_hi, fs_id_lo = excluded.fs_id_lo,"
                                     " size = excluded.size, mtime_ns = excluded.mtime_ns, ctime_ns = excluded.ctime_ns, content_hash = NULL, pcm_id = NULL, format = NULL,"
                                     " generation = excluded.generation, state = excluded.state, detail = excluded.detail",
                                     { rootId, join (D, e->name), D, i64 (e->id.volume), i64 (e->id.idHigh), i64 (e->id.idLow), i64 (e->size), e->mtimeNs, e->ctimeNs, (std::int64_t) (e->weakId ? 1 : 0), G }); ! r.ok) return storeFail (r, "quarantined");
            }
            rep.unchanged += (std::int64_t) unchanged.size();
            const auto before = db.scalarInt ("SELECT count(*) FROM files WHERE root_id = ? AND state = 'missing'", { rootId }).value_or (0);
            if (auto r = db.run ("UPDATE files SET state = 'missing', detail = NULL WHERE root_id = ? AND dir_rel = ? AND generation < ? AND state NOT IN ('missing','moved')", { rootId, D, G }); ! r.ok) return storeFail (r, "missing");
            std::vector<Row> dirs;
            if (auto r = db.query ("SELECT DISTINCT dir_rel FROM files WHERE root_id = ? AND state NOT IN ('missing','moved') AND dir_rel <> ?", { rootId, D }, dirs); ! r.ok) return storeFail (r, "subtrees");
            const std::string prefix = D.empty() ? std::string() : D + "/";
            for (auto& dr : dirs)
            {
                const auto d = asText (dr[0]);
                if (d.compare (0, prefix.size(), prefix) != 0 || d.size() == prefix.size()) continue;
                const auto child = d.substr (prefix.size(), d.find ('/', prefix.size()) == std::string::npos ? std::string::npos : d.find ('/', prefix.size()) - prefix.size());
                if (std::binary_search (subdirs.begin(), subdirs.end(), child)) continue;
                if (auto r = db.run ("UPDATE files SET state = 'missing', detail = NULL WHERE root_id = ? AND dir_rel = ? AND state NOT IN ('missing','moved')", { rootId, d }); ! r.ok) return storeFail (r, "missing");
            }
            rep.missing += db.scalarInt ("SELECT count(*) FROM files WHERE root_id = ? AND state = 'missing'", { rootId }).value_or (0) - before;
            if (auto r = db.run ("UPDATE scan_dirs SET state = 'done' WHERE root_id = ? AND generation = ? AND rel_dir = ?", { rootId, G, D }); ! r.ok) return storeFail (r, "dir");
            point ("before_dir_commit");
            if (auto r = tx.commit(); ! r.ok) return storeFail (r, "commit");
        }
        point ("after_dir_done");
        ++prog.dirsDone;
        prog.dirsPending = db.scalarInt ("SELECT count(*) FROM scan_dirs WHERE root_id = ? AND generation = ? AND state = 'pending'", { rootId, G }).value_or (0);
        if (onProgress) onProgress (prog);
    }
}

std::string stateDigest (store::Index& index, const std::string& rootId, bool fsMeta)
{
    auto& db = index.db();
    std::string out;
    std::vector<Row> rows;
    db.query (std::string ("SELECT rel_path, dir_rel, ") + (fsMeta ? "fs_volume, fs_id_hi, fs_id_lo, mtime_ns, ctime_ns, " : "")
              + "size, content_hash, pcm_id, format, generation, state, detail FROM files WHERE root_id = ? ORDER BY rel_path", { rootId }, rows);
    auto txt = [] (const Value& v) { return isNull (v) ? std::string ("NULL") : std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::to_string (asInt (v)); };
    for (auto& r : rows) { for (auto& v : r) out += txt (v) + "|"; out += "\n"; }
    rows.clear();
    db.query ("SELECT generation, rel_dir, state FROM scan_dirs WHERE root_id = ? ORDER BY generation, rel_dir", { rootId }, rows);
    for (auto& r : rows) { for (auto& v : r) out += txt (v) + "|"; out += "\n"; }
    rows.clear();
    db.query ("SELECT generation, completed_at IS NOT NULL FROM generations WHERE root_id = ? ORDER BY generation", { rootId }, rows);
    for (auto& r : rows) { for (auto& v : r) out += txt (v) + "|"; out += "\n"; }
    rows.clear();
    db.query ("SELECT content_hash, format, json FROM container_facts ORDER BY content_hash", {}, rows);
    for (auto& r : rows) { for (auto& v : r) out += txt (v) + "|"; out += "\n"; }
    return out;
}
} // namespace sld::scan
