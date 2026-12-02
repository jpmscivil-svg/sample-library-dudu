// L0b WP6 with the PRODUCT identifier (real leased scan workers):
//  - Synthetic library: the scanner's PcmId partition equals the generator's audio-identity partition exactly - byte
//    copies, renamed copies and WAV<->AIFF copies join; one-LSB near neighbours never do (T-DUP-1a at scale).
//  - T-DEC-3 end to end: the hostile corpus is scanned to completion; every file ends in its declared outcome class,
//    workers stay within the cap and their peak memory stays within the per-worker budget.
#include "T.h"
#include "Corpus.h"
#include "scan/WorkerIdentifier.h"
#include <chrono>
#include <filesystem>
#include <map>
#include <set>
#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
struct World
{
    fsys::path base, src; fs::RootRegistry reg; store::Index idx;
    explicit World (const char* name) : base (sldt::tempDir (name)), src (base / "Src")
    {
        fsys::create_directories (base / "Data"); fsys::create_directories (src);
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    }
    scan::ScanReport scan (double* seconds = nullptr)
    {
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (idx.open (reg, "data").ok);
        fs::SafeWriter w (reg);
        worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data");
        scan::WorkerIdentifier id (pool);
        scan::Scanner sc (idx, reg, id);
        const auto t0 = std::chrono::steady_clock::now();
        auto r = sc.scanRoot ("src", { 2, 64 });
        if (seconds) *seconds = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
        sldt::note ("scan", "completed=" + std::to_string (r.completed) + " files=" + std::to_string (r.files) + " identified=" + std::to_string (r.identified)
                    + " unsupported=" + std::to_string (r.unsupported) + " failed=" + std::to_string (r.failed) + " quarantined=" + std::to_string (r.quarantined)
                    + " unstable=" + std::to_string (r.unstable) + " skipped_names=" + std::to_string (r.skippedNames) + " error=" + r.error);
        CHECK (pool.liveCount() <= 2);
        return r;
    }
};
using Partition = std::set<std::set<std::string>>;
Partition partition (const std::map<std::string, std::string>& relToKey)
{
    std::map<std::string, std::set<std::string>> g; for (auto& [rel, k] : relToKey) g[k].insert (rel);
    Partition p; for (auto& [k, m] : g) if (m.size() > 1) p.insert (m);
    return p;
}
#ifndef _WIN32
long childPeakKb() { rusage u {}; getrusage (RUSAGE_CHILDREN, &u); return u.ru_maxrss; }
#endif
} // namespace

TEST (ScanCorpus, SyntheticPcmIdPartitionEqualsTheManifest)
{
    World w ("corpus-real");
    sldc::Spec sp; sp.files = 1500; sp.seed = 99;
    sldc::Manifest m; std::string e;
    CHECK (sldc::synthetic (s8 (w.src), sp, m, e));
    double secs = 0;
    const auto r = w.scan (&secs);
    sldt::note ("seconds", std::to_string (secs));
    CHECK (r.completed); CHECK_EQ (r.identified, 1500); CHECK_EQ (r.failed + r.unsupported + r.quarantined + r.unstable, 0);
    {
        std::vector<store::Row> bad; w.idx.db().query ("SELECT rel_path, state, detail, size FROM files WHERE root_id = 'src' AND state <> 'present'", {}, bad);
        for (auto& b : bad) sldt::note ("not_present", std::get<std::string> (b[0]) + " " + std::get<std::string> (b[1]) + " size=" + std::to_string (std::get<std::int64_t> (b[3])) + " " + (std::holds_alternative<std::string> (b[2]) ? std::get<std::string> (b[2]) : std::string ()));
    }
    std::map<std::string, std::string> want, got;
    for (auto& x : m.entries) if (x.kind != "other") want[x.rel] = x.audioKey;
    std::vector<store::Row> rows;
    w.idx.db().query ("SELECT rel_path, pcm_id FROM files WHERE root_id = 'src' AND state = 'present' AND pcm_id IS NOT NULL", {}, rows);
    for (auto& row : rows) got[std::get<std::string> (row[0])] = std::get<std::string> (row[1]);
    CHECK_EQ (got.size(), want.size());
    const auto pw = partition (want), pg = partition (got);
    sldt::note ("pcm_groups", std::to_string (pg.size()) + " (manifest " + std::to_string (pw.size()) + ")");
    CHECK (! pw.empty());
    CHECK (pg == pw);
    // and no near neighbour shares a PcmId with anything
    int nearJoined = 0;
    std::map<std::string, int> count; for (auto& [rel, p] : got) ++count[p];
    std::map<std::string, int> keyCount; for (auto& y : m.entries) if (y.kind != "other") ++keyCount[y.audioKey];
    int nears = 0;
    for (auto& x : m.entries)
        if (x.kind == "near_neighbour") { ++nears; if (count[got[x.rel]] > 1 && keyCount[x.audioKey] == 1) ++nearJoined; }   // joined although its audio is unique
    sldt::note ("near_neighbours", std::to_string (nears));
    CHECK (nears > 0);
    CHECK_EQ (nearJoined, 0);
}

TEST (ScanCorpus, TDec3_HostileCorpusEndToEnd)
{
    World w ("hostile");
    std::vector<sldc::Hostile> h; std::string e;
    CHECK (sldc::hostile (s8 (w.src), h, e)); CHECK_EQ (e, std::string());
    double secs = 0;
    const auto r = w.scan (&secs);
    sldt::note ("seconds", std::to_string (secs));
    CHECK (r.completed); CHECK_EQ (r.error, std::string());
    CHECK (secs < 300);
    std::map<std::string, std::pair<std::string, bool>> rows;   // rel -> (state, has pcm)
    std::vector<store::Row> q;
    w.idx.db().query ("SELECT rel_path, state, pcm_id IS NOT NULL FROM files WHERE root_id = 'src'", {}, q);
    for (auto& x : q) rows[std::get<std::string> (x[0])] = { std::get<std::string> (x[1]), std::get<std::int64_t> (x[2]) != 0 };
    int wrong = 0, identified = 0, rejected = 0, any = 0;
    std::map<std::string, int> anyStates;
    for (auto& x : h)
    {
        const auto it = rows.find (x.rel);
        bool ok = false;
        if (x.expect == "ignored" || x.expect == "skipped_name") ok = it == rows.end();
        else if (it == rows.end()) ok = false;
        else if (x.expect == "identified") { ok = it->second.first == "present" && it->second.second; identified += ok; }
        else if (x.expect == "rejected") { ok = ! it->second.second && (it->second.first == "unsupported" || it->second.first == "failed" || it->second.first == "quarantined"); rejected += ok; }
        else { const auto& s = it->second.first; ok = s == "present" || s == "unsupported" || s == "failed" || s == "quarantined"; ++anyStates[s]; any += ok; }
        if (! ok) { ++wrong; sldt::note ("unexpected", x.rel.substr (0, 60) + " (" + x.what + ") expected " + x.expect + ", got " + (it == rows.end() ? std::string ("no row") : it->second.first)); }
    }
    std::string s; for (auto& [k, n] : anyStates) s += k + "=" + std::to_string (n) + " ";
    sldt::note ("outcomes", "identified=" + std::to_string (identified) + " rejected=" + std::to_string (rejected) + " any(" + std::to_string (any) + "): " + s);
    CHECK_EQ (wrong, 0);
#ifndef _WIN32
    CHECK (r.skippedNames >= 1);
    const long kb = childPeakKb();                               // all workers have exited (pool destroyed in scan())
    sldt::note ("worker_peak_rss_mb", std::to_string (kb / 1024));
    CHECK (kb < 512L * 1024);
#endif
}
