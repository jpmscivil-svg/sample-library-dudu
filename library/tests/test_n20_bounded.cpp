// N20 bounded saves and background apply (design v2, evidence/design-review-1): acceptance tests. Synthetic data only.
//  * the commit-intent record (encode/parse; the bootstrap's acceptance rules a/b/c, and their negative controls)
//  * a kill at EVERY write to the user-data WAL during a bounded apply (whole and torn writes) and at every named
//    processing / commit boundary; then the app starts, resumes and ends in exactly the uninterrupted result
//  * a kill while a WAL generation restarts; disk full; cancellation, resume and repeated execution; concurrent edits
//    during a background apply; a failing runner; the R20 scale (100 000 files x 10 tags, full audition cache), measured
#include "ScanFixtures.h"
#include "FaultVfs.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "audition/Audition.h"
#include "sqlite3.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <set>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <dirent.h>
#include <malloc.h>
#include <unistd.h>
#include <sys/wait.h>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string q (const fsys::path& p) { return "\"" + s8 (p) + "\""; }
// a scenario: `files` samples under Pack/, `tags` location tags + a favourite + a collection on each, then the owner's
// next indexing pass sees: the top folder renamed (one move per file), two files swapped (a closed component of two
// moves), a chain a->b->c->(new) and one file replaced in place (a replaced offer)
struct Scenario
{
    fsys::path base;
    std::string rel (int i) const { return "Pack/d" + std::to_string (i / 50) + "/f" + std::to_string (i) + ".wav"; }
    void build (const std::string& tag, int files, int tags)
    {
        base = fsys::path (sldt::tempDir (tag));
        for (int i = 0; i < files; ++i) writeFile (base / "Src" / rel (i), "SAMPLE-" + std::to_string (i));
        writeFile (base / "Src" / "Swap" / "a.wav", "SWAP-A"); writeFile (base / "Src" / "Swap" / "b.wav", "SWAP-B");
        writeFile (base / "Src" / "Chain" / "a.wav", "CHAIN-A"); writeFile (base / "Src" / "Chain" / "b.wav", "CHAIN-B");
        writeFile (base / "Src" / "Repl" / "r.wav", "REPLACED-OLD");
        World W ("unused", base);
        store::UserData ud; CHECK (ud.open (W.reg, "data").ok);
        FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        scan::ScanOptions o; o.threads = 2; o.batchSize = 64;
        CHECK (sc.scanRoot ("src", o).completed);
        { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, W.idx, f).ok); }
        auto& u = ud.db();
        CHECK (u.exec ("BEGIN").ok);
        for (int t = 1; t <= tags; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
        u.run ("INSERT INTO collections (id, name, created_at) VALUES (1, 'Kit', 1)", {});
        std::vector<std::string> locs;
        for (int i = 0; i < files; ++i) locs.push_back ("src:" + rel (i));
        for (const char* x : { "Swap/a.wav", "Swap/b.wav", "Chain/a.wav", "Chain/b.wav", "Repl/r.wav" }) locs.push_back (std::string ("src:") + x);
        for (size_t i = 0; i < locs.size(); ++i)
        {
            u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, ?, 0, 1)", { locs[i], (std::int64_t) (i % 2) });
            for (int t = 1; t <= tags; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, locs[i] });
            if (i % 3 == 0) u.run ("INSERT INTO collection_items (collection_id, scope, key, added_at) VALUES (1, 'location', ?, 1)", { locs[i] });
        }
        CHECK (u.exec ("COMMIT").ok);
        // the owner's changes on disk, then the indexing pass (its events are what the apply below carries over)
        std::error_code ec;
        fsys::rename (base / "Src" / "Pack", base / "Src" / "Pack (2026)", ec); CHECK (! ec);
        fsys::rename (base / "Src" / "Swap" / "a.wav", base / "Src" / "Swap" / "t.wav", ec);
        fsys::rename (base / "Src" / "Swap" / "b.wav", base / "Src" / "Swap" / "a.wav", ec);
        fsys::rename (base / "Src" / "Swap" / "t.wav", base / "Src" / "Swap" / "b.wav", ec);
        fsys::rename (base / "Src" / "Chain" / "b.wav", base / "Src" / "Chain" / "c.wav", ec);
        fsys::rename (base / "Src" / "Chain" / "a.wav", base / "Src" / "Chain" / "b.wav", ec);
        fsys::remove (base / "Src" / "Repl" / "r.wav", ec); writeFile (base / "Src" / "Repl" / "r.wav", "REPLACED-NEW-CONTENT");
        CHECK (sc.scanRoot ("src", o).completed);
        u.checkpoint(); W.idx.db().checkpoint();
    }
    // a copy of the data folder in the state before the apply
    fsys::path copyTo (const std::string& name) const
    {
        std::error_code ec; const auto d = base / name;
        fsys::remove_all (d, ec); fsys::copy (base / "Data", d, fsys::copy_options::recursive, ec);
        return d;
    }
};

// everything the apply may change, canonical (no row ids, no wall-clock times), read through the BOOTSTRAP snapshot of
// the data folder (read only: the same check the app makes before it opens anything for writing)
std::string dumpUserData (const fsys::path& dataDir, std::string* walInfo = nullptr, std::string* error = nullptr, bool streamed = false)
{
    fs::RootRegistry reg;
    if (! reg.add ("data", s8 (dataDir), fs::RootKind::Data).ok) { if (error) *error = "registry"; return {}; }
    store::Db db; std::string wi;
    store::Db::testForceStreamedSnapshot = streamed;               // N20 R25-05: the streamed snapshot, same pages
    const auto r = db.openSnapshot (reg, "data", "userdata.sqlite", &wi);
    store::Db::testForceStreamedSnapshot = false;
    if (walInfo) *walInfo = wi;
    if (! r.ok) { if (error) *error = r.message; return {}; }
    std::vector<std::string> lines;
    auto rows = [&] (const std::string& tag, const std::string& sql)
    {
        std::vector<store::Row> x; db.query (sql, {}, x);
        for (auto& row : x)
        {
            std::string l = tag;
            for (auto& v : row) l += "|" + (std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::holds_alternative<std::int64_t> (v) ? std::to_string (std::get<std::int64_t> (v)) : std::string ("null"));
            lines.push_back (l);
        }
    };
    rows ("lu", "SELECT location, favourite, protected, updated_at FROM location_user");
    rows ("tag", "SELECT key, tag_id FROM item_tags WHERE scope = 'location'");
    rows ("col", "SELECT key, collection_id, added_at FROM collection_items WHERE scope = 'location'");
    rows ("offer", "SELECT location, reason, payload FROM reattach_offers");
    rows ("set", "SELECT key, value FROM settings WHERE key IN ('index_events_applied', 'index_events_progress', 'system_write')");
    std::sort (lines.begin(), lines.end());
    std::string out; for (auto& l : lines) out += l + "\n";
    return out;
}
std::int64_t countLines (const std::string& d, const std::string& prefix) { std::int64_t n = 0; size_t at = 0; while ((at = d.find ("\n" + prefix, at)) != std::string::npos) { ++n; ++at; } return n + (d.rfind (prefix, 0) == 0); }

// applies in-process (the parent's resume after a kill) - exactly what the app's start-up does
std::string resumeInProcess (const fsys::path& dataDir, const fsys::path& src, int batch)
{
    fs::RootRegistry reg;
    if (! reg.add ("data", s8 (dataDir), fs::RootKind::Data).ok || ! reg.add ("src", s8 (src), fs::RootKind::Source).ok) return "registry";
    store::Index idx; store::UserData ud;
    if (auto r = idx.open (reg, "data"); ! r.ok) return "index: " + r.message;
    if (auto r = ud.open (reg, "data"); ! r.ok) return "userdata: " + r.message;
    if (auto r = scan::ensureIndexInstance (idx); ! r.ok) return r.message;
    scan::ApplyControl ctl; ctl.fixedBatch = batch;
    scan::FollowReport f;
    if (auto r = scan::applyIndexEvents (ud, idx.db(), f, ctl); ! r.ok) return "apply: " + r.message;
    return {};
}

// ---- the child: one apply (or one generation-restart commit) with a fault -------------------------------------------
int (*prevN20bChild) (int, char**) = nullptr;
int n20bChild (int argc, char** argv)
{
    // n20b-apply <data> <src> <batch> <exitAtWal> <tornBytes> <point> <pointN> <fullAt>
    if (argc >= 11 && std::string (argv[2]) == "n20b-apply")
    {
        const std::string data = argv[3], src = argv[4];
        const int batch = std::atoi (argv[5]);
        const long long exitAt = std::atoll (argv[6]), torn = std::atoll (argv[7]), fullAt = std::atoll (argv[10]);
        const std::string point = argv[8]; const int pointN = std::atoi (argv[9]);
        auto& c = sldt::faultvfs::config();
        if (! sldt::faultvfs::install()) return 70;
        c.exitAtWalWrite.store (exitAt); c.exitAfterBytes.store (torn); c.fullAtWalWrite.store (fullAt); c.fullSticky.store (true); c.exitCode = 9;
        fs::RootRegistry reg;
        if (! reg.add ("data", data, fs::RootKind::Data).ok || ! reg.add ("src", src, fs::RootKind::Source).ok) return 71;
        store::Index idx; store::UserData ud;
        if (! idx.open (reg, "data").ok) return 72;
        if (auto r = ud.open (reg, "data"); ! r.ok) { std::fprintf (stderr, "N20B: open %s\n", r.message.c_str()); return 73; }
        if (! scan::ensureIndexInstance (idx).ok) return 74;
        scan::ApplyControl ctl; ctl.fixedBatch = batch;
        int seen = 0;
        if (! point.empty() && point != "-") ctl.at = [&] (const char* p) { if (point == p && ++seen == pointN) _exit (9); };
        scan::FollowReport f;
        auto r = scan::applyIndexEvents (ud, idx.db(), f, ctl);
        if (fullAt > 0)
        {   // disk full: the apply stops with an error (nothing half-applied is visible); space comes back; it completes
            std::fprintf (stderr, "N20B: full_result=%s applied=%lld\n", r.ok ? "ok" : r.message.c_str(), (long long) f.applied);
            c.fullAtWalWrite.store (0);
            scan::FollowReport g; r = scan::applyIndexEvents (ud, idx.db(), g, ctl);
            if (! r.ok) std::fprintf (stderr, "N20B: after_space_back=%s\n", r.message.c_str());
            std::fprintf (stderr, "N20B: wal_writes=%lld\n", (long long) c.walWrites.load());
            return r.ok ? 0 : 5;
        }
        std::fprintf (stderr, "N20B: wal_writes=%lld batches=%d applied=%lld\n", (long long) c.walWrites.load(), f.batches, (long long) f.applied);
        return r.ok ? 0 : 5;
    }
    // n20b-restart <data> <k> <torn>: a large commit (it auto-checkpoints, so the NEXT commit restarts the WAL), then the
    // next commit is killed at its k-th WAL write
    if (argc >= 6 && std::string (argv[2]) == "n20b-restart")
    {
        auto& c = sldt::faultvfs::config();
        if (! sldt::faultvfs::install()) return 70;
        fs::RootRegistry reg; if (! reg.add ("data", argv[3], fs::RootKind::Data).ok) return 71;
        store::UserData ud; if (! ud.open (reg, "data").ok) return 73;
        auto& u = ud.db();
        const std::string pad (1500, 'x');
        if (! u.exec ("BEGIN").ok) return 74;
        for (int i = 0; i < 3000; ++i) u.run ("INSERT INTO tags (name) VALUES (?)", { "big-" + std::to_string (i) + pad });
        if (! u.exec ("COMMIT").ok) return 75;
        const long long k = std::atoll (argv[4]);
        c.exitAtWalWrite.store (c.walWrites.load() + k); c.exitAfterBytes.store (std::atoll (argv[5]));
        if (! u.exec ("BEGIN").ok) return 76;
        for (int i = 0; i < 40; ++i) u.run ("INSERT INTO tags (name) VALUES (?)", { "second-" + std::to_string (i) + pad });
        if (! u.exec ("COMMIT").ok) return 77;
        if (std::atoll (argv[5]) == -2) _exit (0);                             // completed; ends before any close/checkpoint
        return 0;
    }
    // n20b-index-kill <data> <k>: a large index transaction killed at its k-th WAL write (an interrupted index save)
    if (argc >= 5 && std::string (argv[2]) == "n20b-index-kill")
    {
        auto& c = sldt::faultvfs::config();
        if (! sldt::faultvfs::install()) return 70;
        fs::RootRegistry reg; if (! reg.add ("data", argv[3], fs::RootKind::Data).ok) return 71;
        store::Index idx; if (! idx.open (reg, "data").ok) return 72;
        c.exitAtWalWrite.store (c.walWrites.load() + std::atoll (argv[4]));
        auto& d = idx.db();
        if (! d.exec ("BEGIN").ok) return 73;
        const std::string pad (900, 'y');
        for (int i = 0; i < 20000; ++i) d.run ("INSERT INTO meta (key, value) VALUES (?, ?)", { "n20b-" + std::to_string (i), pad });
        if (! d.exec ("COMMIT").ok) return 74;
        return 0;
    }
    return prevN20bChild ? prevN20bChild (argc, argv) : 64;
}
struct InstallN20bChild { InstallN20bChild() { prevN20bChild = sldt::childEntry; sldt::childEntry = &n20bChild; } } installN20bChild;

int runChild (const std::string& args, const fsys::path& log)
{
    std::string cmd = "\"" + sldt::selfExe + "\" --child " + args + " 2> " + q (log);
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";            // cmd.exe /c strips one outer pair of quotes from a line that has several
#endif
    const int rc = std::system (cmd.c_str());
#ifdef _WIN32
    return rc;
#else
    return WIFEXITED (rc) ? WEXITSTATUS (rc) : 128 + (WIFSIGNALED (rc) ? WTERMSIG (rc) : 0);
#endif
}
std::string childLine (const fsys::path& log, const std::string& key)
{
    std::ifstream f (log); std::string l, out;
    while (std::getline (f, l)) if (l.find (key) != std::string::npos) out += l + " ";
    return out;
}
std::string applyArgs (const fsys::path& data, const fsys::path& src, int batch, long long exitAt, long long torn, const std::string& point, int pointN, long long fullAt)
{
    return "n20b-apply " + q (data) + " " + q (src) + " " + std::to_string (batch) + " " + std::to_string (exitAt) + " " + std::to_string (torn) + " "
         + (point.empty() ? std::string ("-") : point) + " " + std::to_string (pointN) + " " + std::to_string (fullAt);
}
} // namespace

// ---------------------------------------------------------------------------------------------------------------------
TEST (N20B, IntentRecordEncodesParsesAndRejectsDamage)
{
    store::Db::IntentRecord r; r.valid = true; r.headerPresent = true; r.walEnd = 4152 + 4120ull * 1000; r.salt1 = 0x81234567u; r.salt2 = 7; r.seq = 99;
    std::uint8_t b[64]; store::Db::encodeIntent (r, b);
    store::Db::IntentRecord p; CHECK (store::Db::parseIntent (b, 64, p));
    CHECK (p.valid && p.headerPresent && p.walEnd == r.walEnd && p.salt1 == r.salt1 && p.salt2 == r.salt2 && p.seq == 99);
    for (int i : { 0, 9, 13, 17, 25, 29, 33, 57 }) { std::uint8_t d[64]; std::memcpy (d, b, 64); d[i] ^= 0x10; store::Db::IntentRecord x; CHECK (! store::Db::parseIntent (d, 64, x)); CHECK (! x.valid); }
    store::Db::IntentRecord cleared; std::uint8_t z[64]; store::Db::encodeIntent (cleared, z);
    CHECK (std::all_of (z, z + 64, [] (std::uint8_t v) { return v == 0; }));
    store::Db::IntentRecord x; CHECK (! store::Db::parseIntent (z, 64, x));
    CHECK (! store::Db::parseIntent (b, 63, x));
}

// the bounded apply ends in exactly what one unbounded transaction makes (batch sizes 1, 3, 7 and "everything")
TEST (N20B, BatchedApplyEqualsTheUnbatchedApply)
{
    Scenario S; S.build ("n20b-eq", 40, 3);
    std::string ref;
    for (int batch : { 1000000, 1, 3, 7 })
    {
        const auto d = S.copyTo ("Eq" + std::to_string (batch));
        CHECK_EQ (resumeInProcess (d, S.base / "Src", batch), std::string());
        std::string err; const auto dump = dumpUserData (d, nullptr, &err);
        CHECK (err.empty());
        if (ref.empty()) ref = dump; else CHECK (dump == ref);
    }
    sldt::note ("reference", std::to_string (countLines (ref, "tag|src:Pack (2026)/")) + " moved tags, " + std::to_string (countLines (ref, "offer|")) + " offers, "
                             + std::to_string (countLines (ref, "lu|src:Pack/")) + " left at the old names");
    CHECK (countLines (ref, "tag|src:Pack (2026)/") == 40 * 3);
    CHECK (countLines (ref, "lu|src:Pack/") == 0);
    CHECK (ref.find ("set|index_events_progress") == std::string::npos);
    CHECK (ref.find ("set|system_write") == std::string::npos);
    CHECK (countLines (ref, "offer|src:Repl/r.wav|replaced") == 1);                 // the replaced file's data is offered
    { std::string other; std::istringstream in (ref); std::string l; while (std::getline (in, l)) if (l.find ("Pack") == std::string::npos) other += l + " || "; sldt::note ("non_pack_rows", other); }
    // the swap and the chain went through replaced offers continued by moves (R3-02/R4-01; the fixture's rows count as
    // owner edits since the last check, so they are offered to both candidates - R6/R9-04): nothing is lost
    CHECK (countLines (ref, "offer|src:Swap/a.wav|") == 2 && countLines (ref, "offer|src:Swap/b.wav|") == 2);
    CHECK (countLines (ref, "offer|src:Chain/c.wav|") == 1);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// a kill at EVERY write to the user-data WAL during the apply (whole writes and torn writes), and at every named boundary
// (batch begin, before commit, after commit): the app starts (the strict bootstrap accepts the data), the apply resumes
// where it stopped, and the result is exactly the uninterrupted one - nothing applied twice, nothing lost
TEST (N20B, KillAtEveryWalWriteAndBoundaryOfABoundedApplyRecoversExactly)
{
    Scenario S; S.build ("n20b-kill", 24, 2);
    const int batch = 4;
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", batch), std::string());
    const auto ref = dumpUserData (refDir);
    CHECK (! ref.empty());
    int kills = 0, torn = 0, points = 0, appOpens = 0, failures = 0; long long writes = 0;
    std::string firstFailure;
    auto verify = [&] (const fsys::path& d, const std::string& what, bool viaApp)
    {
        std::string wi, err, wiS, errS;
        const auto img = dumpUserData (d, &wi, &err);                             // the bootstrap after the kill
        const auto str = dumpUserData (d, &wiS, &errS, true);                     // and its streamed form (R25-05)
        std::string res;
        if (! err.empty()) res = "bootstrap refused: " + err;
        else if (! errS.empty() || str != img) res = "streamed snapshot differs from the image: " + errS;
        else if (viaApp)
        {   // the app's own start-up (bootstrap, protection checks, writable open, the resumed apply)
            app::AppModel m; std::string e;
            if (! m.open (s8 (d), SLD_TEST_WORKER_EXE, e)) res = "app refused: " + e;
            ++appOpens;
        }
        if (res.empty() && ! viaApp) res = resumeInProcess (d, S.base / "Src", batch);
        if (res.empty() && viaApp)
        {   // AppModel's registry names the source by its saved id; this scenario's source is not a saved root, so its
            // events were applied by the app all the same (location strings) - finish with the same batches to compare
            res = resumeInProcess (d, S.base / "Src", batch);
        }
        if (res.empty() && dumpUserData (d) != ref) res = "result differs from the uninterrupted apply";
        if (! res.empty()) { ++failures; if (firstFailure.empty()) firstFailure = what + ": " + res + " (bootstrap: " + wi + ")"; }
    };
    const auto log = S.base / "child.txt";
    for (long long k = 1; k < 100000; ++k)
    {
        bool finished = false;
        for (long long tb : { -1LL, 13LL })
        {
            const auto d = S.copyTo ("Run");
            const int rc = runChild (applyArgs (d, S.base / "Src", batch, k, tb, "", 0, 0), log);
            if (rc == 0) { finished = true; writes = k - 1; break; }
            if (rc != 9) { ++failures; if (firstFailure.empty()) firstFailure = "child rc " + std::to_string (rc) + " at k=" + std::to_string (k) + " " + childLine (log, "N20B"); finished = true; break; }
            ++kills; torn += tb >= 0;
            verify (d, "kill at wal write " + std::to_string (k) + (tb >= 0 ? " (torn)" : ""), k % 25 == 1 && tb < 0);
        }
        if (finished) break;
    }
    for (const char* p : { "batch_begin", "before_commit", "after_commit" })
        for (int n = 1; n < 1000; ++n)
        {
            const auto d = S.copyTo ("Run");
            const int rc = runChild (applyArgs (d, S.base / "Src", batch, 0, -1, p, n, 0), log);
            if (rc == 0) break;
            if (rc != 9) { ++failures; if (firstFailure.empty()) firstFailure = std::string ("child rc at ") + p; break; }
            ++points; verify (d, std::string ("kill at ") + p + " #" + std::to_string (n), false);
        }
    {   // interrupted twice: a kill, then a kill during the resume, then the start
        for (long long k1 : { 5LL, 23LL, 61LL })
            for (long long k2 : { 3LL, 17LL })
            {
                const auto d = S.copyTo ("Run");
                if (runChild (applyArgs (d, S.base / "Src", batch, k1, -1, "", 0, 0), log) != 9) continue;
                const int rc2 = runChild (applyArgs (d, S.base / "Src", batch, k2, 7, "", 0, 0), log);
                if (rc2 != 9 && rc2 != 0) { ++failures; continue; }
                ++kills; verify (d, "kill " + std::to_string (k1) + " then " + std::to_string (k2), false);
            }
    }
    sldt::note ("wal_writes_of_the_apply", std::to_string (writes));
    sldt::note ("kills", std::to_string (kills) + " (" + std::to_string (torn) + " torn), named boundaries " + std::to_string (points) + ", via the app " + std::to_string (appOpens));
    sldt::note ("failures", std::to_string (failures) + (firstFailure.empty() ? std::string() : " first: " + firstFailure));
    CHECK (writes > 50);
    CHECK (points >= 9);
    CHECK (failures == 0);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// a kill in a commit that RESTARTS the WAL (a new generation, written over the old frames; rules b and c) and in a commit
// on an empty (truncated) WAL; plus the negative controls: without the record, or with a damaged completed commit, the
// strict rule still refuses (the record is what proves an interrupted save, and only that)
TEST (N20B, KillWhileTheWalRestartsIsAcceptedAndOnlyWithItsRecord)
{
    const auto base = fsys::path (sldt::tempDir ("n20b-restart"));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    std::error_code ec;
    fsys::copy (base / "Data", base / "Pristine", fsys::copy_options::recursive, ec);
    const auto log = base / "child.txt";
    int kills = 0, accepted = 0, atomicOk = 0, refusedWithoutRecord = 0, killsWithTail = 0; long long last = 0;
    std::string firstFailure;
    for (long long k = 1; k < 400; ++k)
    {
        bool done = false;
        for (long long tb : { -1LL, 9LL })
        {
            fsys::remove_all (base / "Run", ec); fsys::copy (base / "Pristine", base / "Run", fsys::copy_options::recursive, ec);
            const int rc = runChild ("n20b-restart " + q (base / "Run") + " " + std::to_string (k) + " " + std::to_string (tb), log);
            if (rc == 0) { done = true; last = k - 1; break; }
            if (rc != 9) { if (firstFailure.empty()) firstFailure = "child rc " + std::to_string (rc); done = true; break; }
            ++kills;
            std::string wi, err; const auto dump = dumpUserData (base / "Run", &wi, &err);
            if (err.empty())
            {
                ++accepted;
                // atomic: the second commit is all there or not at all (40 rows), the first is always there (3000)
                fs::RootRegistry reg; reg.add ("data", s8 (base / "Run"), fs::RootKind::Data);
                store::Db db; db.openSnapshot (reg, "data", "userdata.sqlite");
                const auto big = db.scalarInt ("SELECT count(*) FROM tags WHERE name LIKE 'big-%'").value_or (-1), second = db.scalarInt ("SELECT count(*) FROM tags WHERE name LIKE 'second-%'").value_or (-1);
                if (big == 3000 && (second == 0 || second == 40)) ++atomicOk; else if (firstFailure.empty()) firstFailure = "not atomic at k=" + std::to_string (k);
            }
            else if (firstFailure.empty()) firstFailure = "refused at k=" + std::to_string (k) + (tb >= 0 ? " torn" : "") + ": " + err;
            // negative control: the same files without the record are refused whenever the kill left a tail
            if (wi.find ("interrupted") != std::string::npos)
            {
                ++killsWithTail;
                fsys::remove_all (base / "NoRec", ec); fsys::copy (base / "Run", base / "NoRec", fsys::copy_options::recursive, ec);
                { std::ofstream (base / "NoRec" / "userdata.sqlite-intent", std::ios::binary | std::ios::trunc) << std::string (64, '\0'); }
                std::string e2; dumpUserData (base / "NoRec", nullptr, &e2);
                if (e2.find ("wal_unverifiable") != std::string::npos) ++refusedWithoutRecord;
            }
        }
        if (done) break;
    }
    {   // a damaged COMPLETED commit (bit flip inside the last frame) carries no matching record: refused, as before
        fsys::remove_all (base / "Dmg", ec); fsys::copy (base / "Pristine", base / "Dmg", fsys::copy_options::recursive, ec);
        runChild ("n20b-restart " + q (base / "Dmg") + " 1000000 -2", log);
        const auto wal = base / "Dmg" / "userdata.sqlite-wal";
        const auto size = fsys::file_size (wal, ec);
        if (size > 200) { std::fstream f (wal, std::ios::binary | std::ios::in | std::ios::out); f.seekp ((std::streamoff) size - 100); char c = 0; f.read (&c, 1); f.seekp ((std::streamoff) size - 100); c ^= 0x40; f.write (&c, 1); }
        std::string e3; dumpUserData (base / "Dmg", nullptr, &e3);
        sldt::note ("damaged_completed_commit", e3.empty() ? std::string ("ACCEPTED") : e3);
        CHECK (size > 200);
        CHECK (e3.find ("wal_unverifiable") != std::string::npos);
    }
    sldt::note ("restart_commit_wal_writes", std::to_string (last));
    sldt::note ("kills", std::to_string (kills) + ", accepted " + std::to_string (accepted) + ", atomic " + std::to_string (atomicOk) + ", left a tail " + std::to_string (killsWithTail)
                         + ", refused without the record " + std::to_string (refusedWithoutRecord));
    sldt::note ("first_failure", firstFailure.empty() ? std::string ("(none)") : firstFailure);
    CHECK (last > 20);
    CHECK (kills > 0 && accepted == kills && atomicOk == kills);
    CHECK (killsWithTail > 0 && refusedWithoutRecord == killsWithTail);
    fsys::remove_all (base, ec);
}

// disk full at every 9th WAL write of the apply: the apply stops with an error (nothing partial is shown as done), the
// app stays usable, and when space comes back the same apply completes with exactly the uninterrupted result
TEST (N20B, DiskFullDuringTheApplyStopsCleanlyAndCompletesLater)
{
    Scenario S; S.build ("n20b-full", 24, 2);
    const int batch = 4;
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", batch), std::string());
    const auto ref = dumpUserData (refDir);
    const auto log = S.base / "child.txt";
    int runs = 0, stopped = 0, bad = 0; std::string first;
    for (long long k = 1; k < 2000; k += 9)
    {
        const auto d = S.copyTo ("Run");
        const int rc = runChild (applyArgs (d, S.base / "Src", batch, 0, -1, "", 0, k), log);
        const auto line = childLine (log, "N20B:");
        if (line.find ("full_result=ok") != std::string::npos && rc == 0) break;   // k beyond the apply's writes
        ++runs; stopped += line.find ("full_result=ok") == std::string::npos;
        std::string err; const auto dump = dumpUserData (d, nullptr, &err);
        if (rc != 0 || ! err.empty() || dump != ref) { ++bad; if (first.empty()) first = "k=" + std::to_string (k) + " rc=" + std::to_string (rc) + " " + line + err; if (rc != 0 && line.empty()) break; }
    }
    sldt::note ("disk_full_runs", std::to_string (runs) + ", stopped with an error " + std::to_string (stopped) + ", wrong " + std::to_string (bad) + (first.empty() ? std::string() : " first: " + first));
    CHECK (runs > 5 && stopped == runs);
    CHECK (bad == 0);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// cancel between batches, resume, repeat: the same result; while a scan's events are half applied, its offers are on
// hold (accept/dismiss refused) and the progress is visible; a repeated apply changes nothing
TEST (N20B, CancelResumeAndRepeatEqualTheUninterruptedApply)
{
    Scenario S; S.build ("n20b-cancel", 30, 2);
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 5), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    std::string afterCancel, progressSeen, pendingRefusal;
    {
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (d), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (S.base / "Src"), fs::RootKind::Source).ok);
        store::Index idx; store::UserData ud; CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok); CHECK (scan::ensureIndexInstance (idx).ok);
        int batches = 0;
        scan::ApplyControl ctl; ctl.fixedBatch = 5;
        ctl.at = [&] (const char* p) { if (std::strcmp (p, "after_commit") == 0) ++batches; };   // committed batches (progress also reports 0 of N at the start)
        ctl.cancelled = [&] { return batches >= 1; };
        scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, idx.db(), f, ctl).ok);
        CHECK (f.cancelled); CHECK (f.batches == 1);
        scan::ApplyProgress pr; CHECK (scan::applyProgress (ud, pr).ok);
        progressSeen = pr.inProgress ? "in progress " + std::to_string (pr.lo) + ".." + std::to_string (pr.hi) + " phase " + pr.phase : "none";
        CHECK (pr.inProgress);
        // the replaced file's offer (made by this pass, whose moves are not applied yet) is on hold
        auto oid = ud.db().scalarInt ("SELECT id FROM reattach_offers WHERE reason = 'replaced'");
        CHECK (oid.has_value());
        if (oid) { const auto r = scan::reattach (ud, idx, *oid, false); pendingRefusal = r.ok ? "DISMISSED" : r.message; CHECK (! r.ok); }
        // resume (no cancel), then repeat
        scan::FollowReport g; scan::ApplyControl c2; c2.fixedBatch = 5;
        CHECK (scan::applyIndexEvents (ud, idx.db(), g, c2).ok); CHECK (! g.cancelled); CHECK (g.applied > 0);
        scan::FollowReport h; CHECK (scan::applyIndexEvents (ud, idx.db(), h, c2).ok); CHECK (h.applied == 0);
        CHECK (scan::applyProgress (ud, pr).ok); CHECK (! pr.inProgress);
        afterCancel = "first run " + std::to_string (f.applied) + " events, resume " + std::to_string (g.applied) + ", repeat " + std::to_string (h.applied);
    }
    sldt::note ("progress_after_cancel", progressSeen);
    sldt::note ("offer_on_hold", pendingRefusal);
    sldt::note ("runs", afterCancel);
    CHECK (pendingRefusal.find ("offer_pending") != std::string::npos);
    CHECK (dumpUserData (d) == ref);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// the background runner (the GUI's path): owner edits on the UI thread while it applies - each edit is acknowledged and
// kept; UI calls wait at most about one batch; shutdown in the middle stops between batches and the next start resumes
TEST (N20B, BackgroundApplyKeepsConcurrentEditsAndResumesAfterShutdown)
{
    Scenario S; S.build ("n20b-bg", 400, 3);
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 25), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (d), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (S.base / "Src"), fs::RootKind::Source).ok);
    std::vector<double> waitMs; int edits = 0; std::string stoppedAt;
    {
        store::Index idx; store::UserData ud; CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok); CHECK (scan::ensureIndexInstance (idx).ok);
        CHECK (ud.db().exec ("INSERT INTO tags (id, name) VALUES (900, 'owner-new')").ok);
        auto factory = [&] (std::string& e) -> std::unique_ptr<store::Index> { auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } x->db().exec ("PRAGMA query_only = 1"); return x; };
        {
            scan::ApplyRunner run (ud, factory);
            run.control.fixedBatch = 25;
            std::atomic<int> batches { 0 };
            run.control.at = [&] (const char* p) { if (std::strcmp (p, "after_commit") == 0) ++batches; std::this_thread::sleep_for (std::chrono::milliseconds (2)); };
            run.request();
            while (batches.load() < 6)
            {   // the owner tags files that no move touches (an unrelated location) and creates collections
                const auto t0 = std::chrono::steady_clock::now();
                const std::string loc = "src:Other/n" + std::to_string (edits) + ".wav";
                CHECK (ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 2)", { loc }).ok);
                CHECK (ud.db().run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (900, 'location', ?)", { loc }).ok);
                waitMs.push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count());
                ++edits;
                std::this_thread::sleep_for (std::chrono::milliseconds (1));
            }
            run.stop();                                                    // the app closes in the middle of the apply
            const auto st = run.status();
            stoppedAt = "after " + std::to_string (batches.load()) + " batches; last run: applied " + std::to_string (st.last.applied) + (st.last.cancelled ? " (stopped between batches)" : "");
            CHECK (st.last.cancelled);
        }
        scan::ApplyProgress pr; CHECK (scan::applyProgress (ud, pr).ok); CHECK (pr.inProgress);
    }
    {   // the next start: the apply resumes and finishes
        CHECK_EQ (resumeInProcess (d, S.base / "Src", 25), std::string());
    }
    std::sort (waitMs.begin(), waitMs.end());
    const auto pct = [&] (double p) { return waitMs.empty() ? 0.0 : waitMs[(size_t) std::min<double> ((double) waitMs.size() - 1, p * (double) waitMs.size())]; };
    sldt::note ("edits_during_apply", std::to_string (edits) + ", wait p50 " + std::to_string (pct (0.5)) + " ms, p95 " + std::to_string (pct (0.95)) + " ms, max " + std::to_string (waitMs.empty() ? 0.0 : waitMs.back()) + " ms");
    sldt::note ("shutdown", stoppedAt);
    // the result = the uninterrupted apply + exactly the owner's edits
    std::string dump = dumpUserData (d), owner;
    for (int i = 0; i < edits; ++i) { const std::string loc = "src:Other/n" + std::to_string (i) + ".wav"; owner += "lu|" + loc + "|1|0|2\n" + "tag|" + loc + "|900\n"; }
    std::vector<std::string> lines; { std::istringstream in (ref + owner); std::string l; while (std::getline (in, l)) lines.push_back (l); }
    std::sort (lines.begin(), lines.end()); std::string expect; for (auto& l : lines) expect += l + "\n";
    CHECK (edits > 0);
    CHECK (dump == expect);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// the runner's failures are reported, never fatal: no index connection -> an error in the status, nothing changed; the
// next request (connection available) applies everything
TEST (N20B, RunnerFailureIsReportedAndTheNextRequestRecovers)
{
    Scenario S; S.build ("n20b-fail", 20, 2);
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 1000000), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    const auto before = dumpUserData (d);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (d), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (S.base / "Src"), fs::RootKind::Source).ok);
    std::string firstError;
    {
        store::Index idx; store::UserData ud; CHECK (idx.open (reg, "data").ok); CHECK (ud.open (reg, "data").ok); CHECK (scan::ensureIndexInstance (idx).ok);
        std::atomic<int> attempt { 0 };
        scan::ApplyRunner run (ud, [&] (std::string& e) -> std::unique_ptr<store::Index>
        {
            if (attempt++ == 0) { e = "simulated: index connection unavailable"; return nullptr; }
            auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } return x;
        });
        run.request();
        for (int i = 0; i < 500 && run.status().runs < 1; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (10));
        firstError = run.status().error;
        CHECK (! firstError.empty());
        run.request();
        for (int i = 0; i < 1000 && run.status().runs < 2; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (10));
        CHECK (run.status().error.empty());
        CHECK (run.status().last.applied > 0);
    }
    sldt::note ("first_error", firstError);
    CHECK (before != ref);
    CHECK (dumpUserData (d) == ref);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// the GUI path end to end: AppModel in background mode applies at start-up without blocking open(); the status text
// names the progress; closing in the middle and opening again finishes the apply
TEST (N20B, AppModelBackgroundModeOpensAtOnceAndFinishesTheApply)
{
    Scenario S; S.build ("n20b-app", 300, 2);
    // the scenario's source is not a saved root of this data folder: AppModel applies the events all the same (they
    // name locations); what is compared is the user data
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 1000000), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    std::string seen; double openMs = 0;
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        const auto t0 = std::chrono::steady_clock::now();
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        openMs = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        for (int i = 0; i < 3000; ++i)
        {
            const auto t = m.applyStatusText(); if (! t.empty() && seen.empty()) seen = t;
            const auto st = m.applyStatus(); if (st.runs >= 1 && ! st.running) break;
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        CHECK (m.applyStatus().runs >= 1);
        CHECK (m.applyStatus().error.empty());
    }
    sldt::note ("open_ms", std::to_string (openMs));
    sldt::note ("status_seen", seen.empty() ? std::string ("(finished before the first look)") : seen);
    CHECK (dumpUserData (d) == ref);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// N23 conditions (before owner use), T-LIFE-5: the background apply runner stops and is JOINED before any database of
// the session closes. Every deferred sync of the apply is delayed 400 ms (Db::testUnlockedHook, which runs while the
// connection is released); close() is called while the runner is inside such a delayed sync. Required: close() returns
// only after the runner's last sync has ended, no sync of this session starts after close() returned, and a new
// session finishes the apply to exactly the reference user data.
TEST (N23Life, TheApplyRunnerIsJoinedBeforeTheDatabasesCloseEvenInsideADelayedSync)
{
    Scenario S; S.build ("n23-join", 300, 2);
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 1000000), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    std::atomic<int> syncs { 0 }, inSync { 0 }, afterClose { 0 }; std::atomic<bool> closed { false };
    std::atomic<long long> lastSyncEnd { 0 };
    auto nowUs = [] { return (long long) std::chrono::duration_cast<std::chrono::microseconds> (std::chrono::steady_clock::now().time_since_epoch()).count(); };
    struct Guard { ~Guard() { store::Db::testUnlockedHook = nullptr; } } guard;
    store::Db::testUnlockedHook = [&] (const char* site)
    {
        if (std::strncmp (site, "syncDeferred", 12) != 0) return;
        if (closed.load()) ++afterClose;
        ++syncs; ++inSync;
        std::this_thread::sleep_for (std::chrono::milliseconds (400));
        lastSyncEnd.store (nowUs()); --inSync;
    };
    long long closeReturned = 0; bool closedOk = false;
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 2000 && inSync.load() == 0; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (2));
        CHECK (inSync.load() > 0);                                            // close() starts INSIDE a delayed sync
        closedOk = m.close (-1);
        closeReturned = nowUs(); closed.store (true);
        CHECK (! m.applyStatus().running);
    }
    store::Db::testUnlockedHook = nullptr;
    sldt::note ("delayed_syncs", std::to_string (syncs.load()));
    sldt::note ("close_returned_after_last_sync_end_us", std::to_string (closeReturned - lastSyncEnd.load()));
    CHECK (closedOk);
    CHECK (syncs.load() >= 1);
    CHECK (inSync.load() == 0);
    CHECK (closeReturned >= lastSyncEnd.load());                              // joined: the runner's sync ended first
    CHECK (afterClose.load() == 0);                                           // nothing of the session ran after close()
    {   // a new session finishes the apply
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 4000; ++i) { const auto st = m.applyStatus(); if (st.runs >= 1 && ! st.running) break; std::this_thread::sleep_for (std::chrono::milliseconds (5)); }
        CHECK (m.applyStatus().error.empty());
    }
    CHECK (dumpUserData (d) == ref);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// N23 conditions, T-LIFE-6: cancel, close and reopen with a delayed sync. The apply is cancelled while a batch's deferred
// sync is delayed (800 ms), the session is closed right away, and the data folder is reopened. Required: the cancel
// does not lose or duplicate the batch in flight, close waits for it, the reopened session resumes, and the result is
// exactly the uninterrupted apply. Repeated three times on the same folder (cancel at successive batches).
TEST (N23Life, CancelCloseReopenWithADelayedSyncEqualsTheUninterruptedApply)
{
    Scenario S; S.build ("n23-ccr", 300, 2);
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 1000000), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    std::atomic<int> inSync { 0 }, syncs { 0 };
    struct Guard { ~Guard() { store::Db::testUnlockedHook = nullptr; } } guard;
    store::Db::testUnlockedHook = [&] (const char* site)
    {
        if (std::strncmp (site, "syncDeferred", 12) != 0) return;
        ++syncs; ++inSync; std::this_thread::sleep_for (std::chrono::milliseconds (800)); --inSync;
    };
    int cancelledInsideSync = 0;
    for (int round = 0; round < 3; ++round)
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        bool sawSync = false;
        for (int i = 0; i < 3000; ++i)
        {
            if (inSync.load() > 0) { sawSync = true; break; }
            const auto st = m.applyStatus(); if (st.runs >= 1 && ! st.running) break;   // already finished
            std::this_thread::sleep_for (std::chrono::milliseconds (2));
        }
        if (sawSync) { m.cancelApply(); ++cancelledInsideSync; }
        CHECK (m.close (-1));
        CHECK (inSync.load() == 0);
    }
    store::Db::testUnlockedHook = nullptr;
    {   // the final session completes whatever is left
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 4000; ++i) { const auto st = m.applyStatus(); if (st.runs >= 1 && ! st.running) break; std::this_thread::sleep_for (std::chrono::milliseconds (5)); }
        CHECK (m.applyStatus().error.empty());
    }
    sldt::note ("delayed_syncs", std::to_string (syncs.load()));
    sldt::note ("rounds_cancelled_inside_a_delayed_sync", std::to_string (cancelledInsideSync));
    CHECK (cancelledInsideSync >= 1);
    CHECK (dumpUserData (d) == ref);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// SLD-G2a-001 (N25 §3), slow storage: every deferred sync of the background apply stalls 1.5 s and close(1000) starts
// inside one. Required: the returned result is the truth about the deadline (complete only within deadline + 250 ms);
// when it is not complete the phase is named and nothing was destroyed (a later close finishes); and a new session ends
// with exactly the uninterrupted result - no acknowledged edit lost. (A wait is bounded by the deadline; the stores'
// own closing, which SQLite cannot interrupt, is reported as "closed, past the deadline" when it runs late.)
TEST (N25G2a001, SlowStorageCloseIsTruthfulAndLosesNothing)
{
    Scenario S; S.build ("g2a-slow", 300, 2);
    const auto refDir = S.copyTo ("Ref");
    CHECK_EQ (resumeInProcess (refDir, S.base / "Src", 1000000), std::string());
    const auto ref = dumpUserData (refDir);
    const auto d = S.copyTo ("Run");
    std::atomic<int> inSync { 0 }, stalls { 0 };
    struct Guard { ~Guard() { store::Db::testUnlockedHook = nullptr; } } guard;
    store::Db::testUnlockedHook = [&] (const char* site)
    {
        if (std::strncmp (site, "syncDeferred", 12) != 0) return;
        ++stalls; ++inSync; std::this_thread::sleep_for (std::chrono::milliseconds (1500)); --inSync;
    };
    bool ok = false; long long ms = 0; app::AppModel::CloseOutcome o;
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 2000 && inSync.load() == 0; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (2));
        CHECK (inSync.load() > 0);
        const auto t0 = std::chrono::steady_clock::now();
        ok = m.close (1000);
        ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
        o = m.lastClose();
        if (! ok && o.phase.find ("closed") == std::string::npos) CHECK (m.close (-1));   // a wait that did not end: finish it
    }
    store::Db::testUnlockedHook = nullptr;
    sldt::note ("elapsed_ms", std::to_string (ms));
    sldt::note ("outcome", std::string (ok ? "complete" : "NOT complete") + " - " + o.phase + " (" + std::to_string (o.elapsedMs) + " ms)");
    sldt::note ("stalls", std::to_string (stalls.load()));
    CHECK (stalls.load() >= 1);
    CHECK (ok == o.complete);
    if (ok) CHECK (ms <= 1000 + 250);                                         // complete means: within the deadline
    else
    {   // not complete: the reason is named, and the time is either the bounded wait or the stores closing late - stated
        CHECK (! o.phase.empty());
        CHECK (ms <= 1000 + 250 || o.phase.find ("past the deadline") != std::string::npos);
    }
    {
        app::AppModel m; m.backgroundApply = true; std::string e;
        CHECK (m.open (s8 (d), SLD_TEST_WORKER_EXE, e));
        for (int i = 0; i < 4000; ++i) { const auto st = m.applyStatus(); if (st.runs >= 1 && ! st.running) break; std::this_thread::sleep_for (std::chrono::milliseconds (5)); }
        CHECK (m.applyStatus().error.empty());
    }
    CHECK (dumpUserData (d) == ref);
    std::error_code ec; fsys::remove_all (S.base, ec);
}

// ---- the R20 scenario at its stated scale, measured (Release Linux; forked child: VmHWM is per process) -----------------
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
namespace
{
long long statusKbOf (const std::string& file, const char* key)
{
    std::FILE* f = std::fopen (file.c_str(), "r"); if (! f) return -1;
    char line[256]; long long v = -1; const size_t kl = std::strlen (key);
    while (std::fgets (line, sizeof line, f)) if (std::strncmp (line, key, kl) == 0) { v = std::atoll (line + kl); break; }
    std::fclose (f); return v;
}
// RSS of this process + its child processes (workers), now
long long aggregateRssKb()
{
    long long sum = statusKbOf ("/proc/self/status", "VmRSS:");
    const auto me = std::to_string (::getpid());
    if (DIR* d = ::opendir ("/proc"))
    {
        while (auto* e = ::readdir (d))
        {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            std::ifstream st (std::string ("/proc/") + e->d_name + "/stat"); std::string s; std::getline (st, s);
            const auto rp = s.rfind (')'); if (rp == std::string::npos) continue;
            std::istringstream in (s.substr (rp + 2)); std::string state, ppid; in >> state >> ppid;
            if (ppid == me) sum += std::max (0LL, statusKbOf (std::string ("/proc/") + e->d_name + "/status", "VmRSS:"));
        }
        ::closedir (d);
    }
    return sum;
}
} // namespace
#endif

TEST (N20B, R20ScaleRenameIsAppliedInTheBackgroundWithinBudgets)
{
#if defined(__linux__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__)
    const int N = std::getenv ("R20_N") ? std::atoi (std::getenv ("R20_N")) : 100000;
    const int K = std::getenv ("R20_TAGS") ? std::atoi (std::getenv ("R20_TAGS")) : 10;
    const auto base = fsys::path (sldt::tempDir ("n20b-r20"));
    auto rel = [] (int i) { return "Pack/d" + std::to_string (i / 100) + "/f" + std::to_string (i) + ".wav"; };
    for (int i = 0; i < N; ++i) writeFile (base / "Src" / rel (i), "SAMPLE-" + std::to_string (i));
    {
        World W ("unused", base);
        store::UserData ud; CHECK (ud.open (W.reg, "data").ok);
        FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        scan::ScanOptions o; o.threads = 2; o.batchSize = 256;
        CHECK (sc.scanRoot ("src", o).completed);
        { scan::FollowReport f; CHECK (scan::applyIndexEvents (ud, W.idx, f).ok); }
        auto& u = ud.db();
        CHECK (u.exec ("BEGIN").ok);
        for (int t = 1; t <= K; ++t) u.run ("INSERT INTO tags (id, name) VALUES (?, ?)", { (std::int64_t) t, "tag" + std::to_string (t) });
        for (int i = 0; i < N; ++i)
        {
            const std::string loc = "src:" + rel (i);
            u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 0, 1)", { loc });
            for (int t = 1; t <= K; ++t) u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, loc });
        }
        CHECK (u.exec ("COMMIT").ok);
        u.checkpoint(); W.idx.db().checkpoint();
    }
    std::error_code ec;
    const auto udMb0 = (long long) (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20);
    fsys::rename (base / "Src" / "Pack", base / "Src" / "Pack (2026)");             // the owner renames the top folder
    const auto out = base / "measure.txt";
    const pid_t pid = ::fork();
    if (pid == 0)
    {   // the UI process: scan thread (as MainView), then the runner thread; the "message thread" below keeps working
        fs::RootRegistry reg;
        if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok || ! reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok) ::_exit (2);
        store::Index idx; store::UserData ud; store::Db discover;
        if (! idx.open (reg, "data").ok || ! ud.open (reg, "data").ok || ! scan::ensureIndexInstance (idx).ok) ::_exit (3);
        if (! discover.open (reg, "data", "index.sqlite").ok) ::_exit (3);
        discover.exec ("PRAGMA query_only = 1");
        audition::Cache cache;                                                    // full (its 256 MB budget)
        for (int k = 0; cache.bytes() + (300u << 10) < cache.budget(); ++k)
        {
            auto c = std::make_shared<audition::Chunk>(); c->rate = 48000; c->channels = 2; c->frames = audition::kChunkFrames; c->totalFrames = 1 << 20;
            c->pcm.assign ((size_t) audition::kChunkFrames * 2, 0.25f);
            cache.put ("content-" + std::to_string (k), 0, c);
        }
        ::malloc_trim (0); if (std::FILE* f = std::fopen ("/proc/self/clear_refs", "w")) { std::fputs ("5", f); std::fclose (f); }
        const long long rss0 = statusKbOf ("/proc/self/status", "VmRSS:");
        std::atomic<bool> scanDone { false }; scan::ScanReport rep;
        FakeIdentifier id;
        std::thread scanThread;                                                   // started after the idle baseline below
        std::chrono::steady_clock::time_point t0;
        auto factory = [&] (std::string& e) -> std::unique_ptr<store::Index> { auto x = std::make_unique<store::Index>(); if (auto r = x->open (reg, "data"); ! r.ok) { e = r.message; return nullptr; } x->db().exec ("PRAGMA query_only = 1"); return x; };
        scan::ApplyRunner runner (ud, factory);
        std::chrono::steady_clock::time_point tScan {}, tApply {};
        // the "message thread": per iteration a Discover count + page (index, own read connection) and an owner edit (a
        // new tag: the user-data connection - this is what waits while a batch of the apply holds it)
        enum Phase { Idle, Scan, Apply };
        std::vector<double> disc[3], edit[3], lockWait[3]; long long maxWal = 0, maxAgg = 0; int uiEdits = 0;
        auto iteration = [&] (Phase ph)
        {
            std::vector<store::Row> rows;
            auto a = std::chrono::steady_clock::now();
            discover.query ("SELECT count(*) FROM files WHERE state = 'present' AND rel_path LIKE ?", { std::string ("%f1%") }, rows);
            discover.query ("SELECT id, rel_path FROM files WHERE state = 'present' ORDER BY rel_path LIMIT 50", {}, rows);
            auto b = std::chrono::steady_clock::now();
            disc[ph].push_back (std::chrono::duration<double, std::milli> (b - a).count());
            {   // the wait for the user-data connection (what a batch of the apply makes the UI wait for), then the edit
                std::unique_lock<std::recursive_mutex> own (ud.db().ownership());
                lockWait[ph].push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - b).count());
                ud.db().run ("INSERT INTO tags (name) VALUES (?)", { "owner-" + std::to_string (uiEdits++) });
            }
            edit[ph].push_back (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - b).count());
            maxWal = std::max<long long> (maxWal, (long long) fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec));
            if (edit[ph].size() % 20 == 0) maxAgg = std::max (maxAgg, aggregateRssKb());
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
        };
        for (int i = 0; i < 100; ++i) iteration (Idle);                           // baseline: nothing running
        t0 = std::chrono::steady_clock::now();
        scanThread = std::thread ([&] { scan::Scanner sc (idx, reg, id); scan::ScanOptions o; o.threads = 2; o.batchSize = 256; rep = sc.scanRoot ("src", o); scanDone.store (true); });
        bool requested = false;
        for (;;)
        {
            if (! requested && scanDone.load()) { scanThread.join(); tScan = std::chrono::steady_clock::now(); runner.request(); requested = true; }
            iteration (requested ? Apply : Scan);
            if (requested)
            {
                const auto st = runner.status();
                if (st.runs >= 1 && ! st.running && ! st.pending) { tApply = std::chrono::steady_clock::now(); break; }
            }
        }
        const auto st = runner.status();
        runner.stop();
        const long long hwm = statusKbOf ("/proc/self/status", "VmHWM:");
        auto stats = [] (std::vector<double> v) -> std::string
        {
            if (v.empty()) return "n=0";
            std::sort (v.begin(), v.end());
            auto pct = [&] (double p) { return v[(size_t) std::min<double> ((double) v.size() - 1, p * (double) v.size())]; };
            char b[160]; std::snprintf (b, sizeof b, "n=%zu,p50=%.1f,p95=%.1f,p99=%.1f,max=%.1f", v.size(), pct (0.5), pct (0.95), pct (0.99), v.back()); return b;
        };
        auto p95of = [] (std::vector<double> v) { if (v.empty()) return 0.0; std::sort (v.begin(), v.end()); return v[(size_t) std::min<double> ((double) v.size() - 1, 0.95 * (double) v.size())]; };
        const auto moved = ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location LIKE 'src:Pack (2026)/%'").value_or (-1);
        const auto tagsMoved = ud.db().scalarInt ("SELECT count(*) FROM item_tags WHERE key LIKE 'src:Pack (2026)/%'").value_or (-1);
        const auto left = ud.db().scalarInt ("SELECT count(*) FROM location_user WHERE location LIKE 'src:Pack/%'").value_or (-1);
        const auto cursor = ud.db().scalarInt ("SELECT count(*) FROM settings WHERE key = 'index_events_progress'").value_or (-1);
        std::ofstream (out) << "ok=" << (st.error.empty() ? 1 : 0) << " hwm_mb=" << hwm / 1024 << " rss_before_mb=" << rss0 / 1024 << " aggregate_peak_mb=" << maxAgg / 1024
                            << " scan_ms=" << std::chrono::duration_cast<std::chrono::milliseconds> (tScan - t0).count()
                            << " apply_ms=" << std::chrono::duration_cast<std::chrono::milliseconds> (tApply - tScan).count()
                            << " batches=" << st.last.batches << " applied=" << st.last.applied << " moved_rows=" << moved << " moved_tags=" << tagsMoved << " left=" << left << " cursor=" << cursor
                            << " edit_idle[" << stats (edit[Idle]) << "] edit_scan[" << stats (edit[Scan]) << "] edit_apply[" << stats (edit[Apply]) << "]"
                            << " discover_idle[" << stats (disc[Idle]) << "] discover_scan[" << stats (disc[Scan]) << "] discover_apply[" << stats (disc[Apply]) << "]"
                            << " lockwait_apply[" << stats (lockWait[Apply]) << "]"
                            << " edit_apply_p95_ms=" << p95of (edit[Apply]) << " edit_apply_max_ms=" << (edit[Apply].empty() ? 0.0 : *std::max_element (edit[Apply].begin(), edit[Apply].end()))
                            << " edit_idle_max_ms=" << (edit[Idle].empty() ? 0.0 : *std::max_element (edit[Idle].begin(), edit[Idle].end()))
                            << " lockwait_apply_over300_pct=" << (lockWait[Apply].empty() ? 100.0 : 100.0 * (double) std::count_if (lockWait[Apply].begin(), lockWait[Apply].end(), [] (double v) { return v > 300; }) / (double) lockWait[Apply].size())
                            << " lockwait_apply_p95_ms=" << p95of (lockWait[Apply]) << " lockwait_apply_max_ms=" << (lockWait[Apply].empty() ? 0.0 : *std::max_element (lockWait[Apply].begin(), lockWait[Apply].end()))
                            << " discover_apply_p95_ms=" << p95of (disc[Apply])
                            << " userdata_wal_max_mb=" << (maxWal >> 20) << " scan_completed=" << rep.completed << " error=" << (st.error.empty() ? "none" : st.error) << "\n";
        ::_exit (0);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    std::string l; { std::ifstream in (out); std::getline (in, l); }
    sldt::note ("userdata_mb_before", std::to_string (udMb0));
    sldt::note ("measured", l.empty() ? "child failed (status " + std::to_string (st) + ")" : l);
    sldt::note ("userdata_mb_after", std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite", ec) >> 20) + ", wal " + std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec) >> 20) + " MB");
    long long hwm = 0, agg = 0; double p95 = 0, mx = 0; long long moved = 0, tagsMoved = 0, left = -1, cursor = -1; int ok = 0;
    if (auto p = l.find ("hwm_mb="); p != std::string::npos) hwm = std::atoll (l.c_str() + p + 7);
    if (auto p = l.find ("aggregate_peak_mb="); p != std::string::npos) agg = std::atoll (l.c_str() + p + 18);
    if (auto p = l.find ("edit_apply_p95_ms="); p != std::string::npos) p95 = std::atof (l.c_str() + p + 18);
    if (auto p = l.find ("edit_apply_max_ms="); p != std::string::npos) mx = std::atof (l.c_str() + p + 18);
    double idleMax = 0, lwP95 = -1, lwMax = -1;
    if (auto p = l.find ("edit_idle_max_ms="); p != std::string::npos) idleMax = std::atof (l.c_str() + p + 17);
    if (auto p = l.find ("lockwait_apply_p95_ms="); p != std::string::npos) lwP95 = std::atof (l.c_str() + p + 22);
    if (auto p = l.find ("lockwait_apply_max_ms="); p != std::string::npos) lwMax = std::atof (l.c_str() + p + 22);
    if (auto p = l.find ("moved_rows="); p != std::string::npos) moved = std::atoll (l.c_str() + p + 11);
    if (auto p = l.find ("moved_tags="); p != std::string::npos) tagsMoved = std::atoll (l.c_str() + p + 11);
    if (auto p = l.find ("left="); p != std::string::npos) left = std::atoll (l.c_str() + p + 5);
    if (auto p = l.find ("cursor="); p != std::string::npos) cursor = std::atoll (l.c_str() + p + 7);
    if (auto p = l.find ("ok="); p != std::string::npos) ok = std::atoi (l.c_str() + p + 3);
    CHECK (ok == 1);
    CHECK (hwm > 0 && hwm <= 800);                       // the UI process (audition cache full) within its budget
    CHECK (agg > 0 && agg <= 800 + 2 * 512);             // UI + workers (none here: in-process identifier) within the sum
    // the message thread stays responsive: an owner edit waits at most about one batch (~50 ms of work + its commit)
    // while the apply runs (the Discover reads use their own connection; their times are reported, CPU-shared on CI)
    CHECK (p95 > 0 && p95 <= 100);
    // N20 R25-01/02: the batches commit without waiting for the disk while they hold the user-data connection (their WAL
    // sync, record and checkpoint syncs run without it), so the UI's wait for the connection is bounded by a batch's
    // work: p95 <= 100 ms and the WORST wait <= 300 ms (the criterion of 442234a, restored). The worst full edit (the
    // UI's own save, whose own syncs can meet a storage stall) is reported.
    (void) idleMax;
    sldt::note ("worst_waits_ms", "edit " + std::to_string (mx) + ", connection " + std::to_string (lwMax));
    CHECK (lwP95 >= 0 && lwP95 <= 100);
    CHECK (lwMax >= 0 && lwMax <= 300);
    CHECK (moved == N && tagsMoved == (long long) N * K && left == 0 && cursor == 0);
    fsys::remove_all (base, ec);
#else
    sldt::skip ("Release Linux measurement (forked child, VmHWM)");
#endif
}

// N20 R21-04 (the positive case): an index save interrupted by a kill (uncommitted frames only: spilled pages, or a commit
// cut short) is reported by diagnose as an interrupted write that the next start drops - the library stays "healthy";
// the negative case (damage in a committed frame) is ReviewR21.DiagnoseDoesNotPassADamagedCommittedIndexFrame...
TEST (N20B, DiagnoseReportsAnInterruptedIndexSaveAsSuch)
{
    const auto base = fsys::path (sldt::tempDir ("n20b-idxkill"));
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }
    const int rc = runChild ("n20b-index-kill " + q (base / "Data") + " 400", base / "child.txt");
    std::error_code ec;
    sldt::note ("child_rc", std::to_string (rc) + ", index wal " + std::to_string ((long long) fsys::file_size (base / "Data" / "index.sqlite-wal", ec)) + " bytes");
    const auto d = app::diagnose (s8 (base / "Data"));
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    sldt::note ("advice", adv);
    CHECK (rc == 9);
    CHECK (d.json.find ("interrupted_write") != std::string::npos);
    CHECK (d.healthy);
    { app::AppModel m; std::string e; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, e)); }   // and the app starts
    fsys::remove_all (base, ec);
}
