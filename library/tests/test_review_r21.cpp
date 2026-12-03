// Adversarial review R21 (of 442234a "N20 bounded saves and background apply"): each test asserts the REQUIRED
// behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "util/MiniJson.h"
#include "AppModel.h"
#include "Diagnose.h"
#include "sqlite3.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <csignal>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
// a data folder with both stores and a FIXED index instance (so offers' source_event / group strings are comparable)
struct Fx
{
    fsys::path base;
    fs::RootRegistry reg;
    store::Index idx;
    store::UserData ud;
    explicit Fx (const std::string& tag)
    {
        base = fsys::path (sldt::tempDir (tag));
        fsys::create_directories (base / "Data");
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        CHECK (idx.open (reg, "data").ok);
        CHECK (ud.open (reg, "data").ok);
        CHECK (idx.db().run ("INSERT OR REPLACE INTO meta (key, value) VALUES ('index_instance', '777')", {}).ok);
        CHECK (scan::ensureIndexInstance (idx).ok);
    }
    ~Fx() { idx.db().close(); ud.db().close(); std::error_code ec; fsys::remove_all (base, ec); }
    // one index event (all columns the apply reads)
    std::int64_t event (const std::string& kind, const std::string& root, const std::string& rel, const store::Value& fromRoot, const store::Value& fromRel,
                        const store::Value& oldHash, const store::Value& newHash, const std::string& scanRoot, std::int64_t gen,
                        const store::Value& fromEvent = {}, const store::Value& oldCheckedAt = {})
    {
        CHECK (idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, from_root_id, from_rel_path, old_content_hash, old_pcm_id, new_content_hash, new_pcm_id, generation, at, scan_root, from_event, old_checked_at)"
                             " VALUES (?, ?, ?, ?, ?, ?, NULL, ?, NULL, ?, 1, ?, ?, ?)",
                             { kind, root, rel, fromRoot, fromRel, oldHash, newHash, gen, scanRoot, fromEvent, oldCheckedAt }).ok);
        return idx.db().lastInsertId();
    }
    std::string userRow (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT favourite, protected FROM location_user WHERE location = ?", { loc }, r);
        if (r.empty()) return "(none)";
        return "fav=" + std::to_string (std::get<std::int64_t> (r[0][0])) + " prot=" + std::to_string (std::get<std::int64_t> (r[0][1]));
    }
    std::string offersAt (const std::string& loc)
    {
        std::vector<store::Row> r; ud.db().query ("SELECT reason FROM reattach_offers WHERE location = ? ORDER BY id", { loc }, r);
        std::string s; for (auto& x : r) s += std::get<std::string> (x[0]) + " ";
        return s.empty() ? "(none)" : s;
    }
    // everything location-scoped + offers, canonical (no row ids, no wall-clock created_at)
    std::string dump()
    {
        std::vector<std::string> lines;
        auto rows = [&] (const std::string& tag, const std::string& sql)
        {
            std::vector<store::Row> x; CHECK (ud.db().query (sql, {}, x).ok);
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
        rows ("offer", "SELECT location, reason, old_content_hash, payload FROM reattach_offers");
        rows ("set", "SELECT key, value FROM settings WHERE key IN ('index_events_applied', 'index_events_progress', 'system_write')");
        std::sort (lines.begin(), lines.end());
        std::string out; for (auto& l : lines) out += l + "\n";
        return out;
    }
};

// SQLITE_TRACE_STMT fires in OP_Init, i.e. before the statement opens its read transaction: work done here by ANOTHER
// connection is visible to that statement - a deterministic stand-in for "the scan thread commits right now"
struct RaceHook
{
    std::string sql;                       // the statement (as prepared) before which `act` runs, once
    std::function<void()> act;
    int fired = 0;
    static int cb (unsigned type, void* ctx, void* p, void*)
    {
        auto* h = (RaceHook*) ctx;
        if (type != SQLITE_TRACE_STMT || h->fired) return 0;
        const char* s = sqlite3_sql ((sqlite3_stmt*) p);
        if (s && h->sql == s) { ++h->fired; h->act(); }
        return 0;
    }
};
} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// R21-01: unitEnd() (Follow.cpp) decides where a scan's unit ends with TWO separate autocommit reads on the apply's index
// connection: "the first later event of ANOTHER scan" (none yet) and then "SELECT max (id) FROM index_events". The
// background runner reads the index on its own connection while the scan thread commits on the UI's connection, so a
// later scan's events committed between the two reads land INSIDE this scan's unit [lo, hi]. The unit's phases then run
// the later scan's 'replaced' BEFORE this scan's moves - exactly the R19-01 order violation: "moved a:p -> b:z" (scan of
// root a) must be applied before "replaced b:z" (the later scan of root b), so that the moved data is OFFERED; instead
// the move restores the departed item's favourite/protected onto the NEW file at b:z (silently, permanently).
// Control: the same events committed before the apply starts give the required result (so only the race differs).
// Required: the result does not depend on when the other scan's events were committed.
TEST (ReviewR21, UnitEndRaceMergesALaterScansReplacementIntoTheUnit)
{
    auto seed = [] (Fx& F)
    {
        CHECK (F.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('a:p.wav', 1, 1, 1)", {}).ok);
        F.event ("moved", "b", "z.wav", std::string ("a"), std::string ("p.wav"), std::string ("HP"), std::string ("HP"), "a", 1);
    };
    std::string control, raced, racedOffers, controlOffers, marker;
    {   // control: scan b's event is already committed when the apply plans
        Fx F ("r21-01c"); seed (F);
        F.event ("replaced", "b", "z.wav", {}, {}, std::string ("HP"), std::string ("HZ-NEW"), "b", 1);
        scan::FollowReport f; scan::ApplyControl ctl; CHECK (scan::applyIndexEvents (F.ud, F.idx.db(), f, ctl).ok);
        control = F.userRow ("b:z.wav"); controlOffers = F.offersAt ("b:z.wav");
    }
    {   // race: scan b commits its event while the apply computes the end of scan a's unit
        Fx F ("r21-01r"); seed (F);
        store::Index other; CHECK (other.open (F.reg, "data").ok);      // the scan thread's connection
        RaceHook h; h.sql = "SELECT max (id) FROM index_events";
        h.act = [&] { CHECK (other.db().run ("INSERT INTO index_events (kind, root_id, rel_path, old_content_hash, new_content_hash, generation, at, scan_root) VALUES ('replaced', 'b', 'z.wav', 'HP', 'HZ-NEW', 1, 1, 'b')", {}).ok); };
        sqlite3_trace_v2 (F.idx.db().raw(), SQLITE_TRACE_STMT, &RaceHook::cb, &h);
        scan::FollowReport f; scan::ApplyControl ctl; CHECK (scan::applyIndexEvents (F.ud, F.idx.db(), f, ctl).ok);
        sqlite3_trace_v2 (F.idx.db().raw(), 0, nullptr, nullptr);
        // anything still pending is applied too (a second pass changes nothing if the first applied everything)
        scan::FollowReport g; CHECK (scan::applyIndexEvents (F.ud, F.idx.db(), g, ctl).ok);
        raced = F.userRow ("b:z.wav"); racedOffers = F.offersAt ("b:z.wav");
        std::vector<store::Row> mk; F.ud.db().query ("SELECT value FROM settings WHERE key = 'index_events_applied'", {}, mk);
        marker = mk.empty() ? "(none)" : std::get<std::string> (mk[0][0]);
        sldt::note ("race_fired", std::to_string (h.fired));
        CHECK (h.fired == 1);
        other.db().close();
    }
    sldt::note ("control_new_file_b_z", control + " / offers: " + controlOffers);
    sldt::note ("raced_new_file_b_z", raced + " / offers: " + racedOffers + " / marker " + marker);
    CHECK_EQ (control, std::string ("(none)"));                                   // the fixture reproduces R19-01's required result
    CHECK (controlOffers.find ("replaced") != std::string::npos);
    CHECK_EQ (raced, std::string ("(none)"));                                     // never silently on the replacement
    CHECK (racedOffers.find ("replaced") != std::string::npos);                   // offered instead
}

// ---------------------------------------------------------------------------------------------------------------------
// R21-02 (coverage): randomised equivalence of the bounded apply with the single-batch apply. Crafted index events over
// a small location space: per unit random replaced events (some continued by moves via from_event), ambiguous events,
// moves forming chains, swaps and cycles (partial permutations), across several units of two roots; owner data with and
// without edit records (certain / uncertain rows); pending offers bound to contents that moves carry (R10-05
// relocation). Every fixed batch size 1..5 must give exactly the result of one batch.
namespace
{
struct Gen
{
    std::mt19937 rng;
    explicit Gen (unsigned s) : rng (s) {}
    int pick (int n) { return (int) (rng() % (unsigned) n); }
    bool coin (int pct) { return pick (100) < pct; }
};
void buildRandom (Fx& F, unsigned seed)
{
    Gen g (seed);
    auto& u = F.ud.db();
    const int nLoc = 10;
    auto loc = [] (int root, int i) { return std::string (root == 0 ? "a" : "b") + ":f" + std::to_string (i) + ".wav"; };
    CHECK (u.exec ("INSERT INTO tags (id, name) VALUES (1, 't1'), (2, 't2'), (3, 't3'); INSERT INTO collections (id, name, created_at) VALUES (1, 'K', 1), (2, 'L', 1)").ok);
    // owner data: half without an edit record (system_write while inserting), half as owner edits (records: now)
    for (int pass = 0; pass < 2; ++pass)
    {
        if (pass == 0) CHECK (u.run ("INSERT INTO settings (key, value) VALUES ('system_write', '1')", {}).ok);
        for (int r = 0; r < 2; ++r)
            for (int i = 0; i < nLoc; ++i)
            {
                if (g.coin (50) != (pass == 0)) continue;
                const auto L = loc (r, i);
                if (g.coin (60)) u.run ("INSERT OR IGNORE INTO location_user (location, favourite, protected, updated_at) VALUES (?, ?, ?, ?)", { L, (std::int64_t) g.pick (2), (std::int64_t) g.pick (2), (std::int64_t) (1 + g.pick (5)) });
                for (int t = 1; t <= 3; ++t) if (g.coin (40)) u.run ("INSERT OR IGNORE INTO item_tags (tag_id, scope, key) VALUES (?, 'location', ?)", { (std::int64_t) t, L });
                for (int c = 1; c <= 2; ++c) if (g.coin (30)) u.run ("INSERT OR IGNORE INTO collection_items (collection_id, scope, key, added_at) VALUES (?, 'location', ?, 7)", { (std::int64_t) c, L });
            }
        if (pass == 0) CHECK (u.run ("DELETE FROM settings WHERE key = 'system_write'", {}).ok);
    }
    // pending offers bound to contents H0..H3 at random locations (relocated by moves carrying that content)
    for (int k = 0; k < 4; ++k)
    {
        const auto L = loc (g.pick (2), g.pick (nLoc));
        const std::string pl = "{\"location_user\":{\"favourite\":1,\"protected\":0,\"updated_at\":3},\"collections\":[],\"tags\":[" + std::to_string (1 + g.pick (3)) + "],\"for_content\":\"H" + std::to_string (g.pick (4)) + "\"}";
        CHECK (u.run ("INSERT INTO reattach_offers (location, reason, old_content_hash, old_pcm_id, payload, created_at) VALUES (?, 'move_conflict (seed)', NULL, NULL, ?, 1)", { L, pl }).ok);
    }
    // units: alternating roots, each one scan (scan_root + generation)
    const int units = 2 + g.pick (3);
    for (int un = 0; un < units; ++un)
    {
        const int root = un % 2; const std::string sr = root == 0 ? "a" : "b"; const std::int64_t gen = 10 + un;
        std::vector<std::pair<std::int64_t, std::string>> replacedHere;
        const int nRep = g.pick (3);
        for (int k = 0; k < nRep; ++k)
        {
            const auto i = g.pick (nLoc);
            const store::Value checked = g.coin (50) ? store::Value {} : store::Value { (std::int64_t) 9000000000000000LL };
            const auto id = F.event ("replaced", sr, "f" + std::to_string (i) + ".wav", {}, {}, std::string ("H" + std::to_string (g.pick (4))), std::string ("N" + std::to_string (g.pick (4))), sr, gen, {}, checked);
            replacedHere.push_back ({ id, loc (root, i) });
        }
        const int nAmb = g.coin (30) ? 1 : 0;
        for (int k = 0; k < nAmb; ++k)
        {
            const int fr = g.pick (2), fi = g.pick (nLoc), ti = g.pick (nLoc);
            F.event ("ambiguous", sr, "f" + std::to_string (ti) + ".wav", std::string (fr == 0 ? "a" : "b"), std::string ("f" + std::to_string (fi) + ".wav"), std::string ("H1"), std::string ("H1"), sr, gen);
        }
        // moves: a partial permutation over this root's locations plus a few cross-root ones (chains, swaps, cycles)
        std::vector<int> perm (nLoc); for (int i = 0; i < nLoc; ++i) perm[(size_t) i] = i;
        std::shuffle (perm.begin(), perm.end(), g.rng);
        std::set<std::string> usedFrom, usedTo;
        const int nMv = 2 + g.pick (6);
        for (int k = 0; k < nMv; ++k)
        {
            const int fi = g.pick (nLoc), ti = perm[(size_t) fi];
            if (fi == ti) continue;
            std::string fromRoot = sr, toRoot = g.coin (15) ? (root == 0 ? "b" : "a") : sr;
            const std::string from = fromRoot + ":f" + std::to_string (fi) + ".wav", to = toRoot + ":f" + std::to_string (ti) + ".wav";
            if (usedFrom.count (from) || usedTo.count (to)) continue;
            usedFrom.insert (from); usedTo.insert (to);
            store::Value fe, chk;
            for (auto& [rid, rl] : replacedHere) if (rl == from && g.coin (70)) { fe = rid; chk = g.coin (50) ? store::Value {} : store::Value { (std::int64_t) 9000000000000000LL }; break; }
            F.event ("moved", toRoot, "f" + std::to_string (ti) + ".wav", fromRoot, std::string ("f" + std::to_string (fi) + ".wav"), std::string ("H" + std::to_string (g.pick (4))),
                     std::string ("H" + std::to_string (g.pick (4))), sr, gen, fe, chk);
        }
    }
}
} // namespace

TEST (ReviewR21, RandomisedBatchedApplyEqualsTheSingleBatchApply)
{
    const int seeds = std::getenv ("R21_SEEDS") ? std::atoi (std::getenv ("R21_SEEDS")) : 120;
    int compared = 0, differ = 0; std::string first;
    for (int s = 1; s <= seeds; ++s)
    {
        std::string ref;
        { Fx F ("r21-02"); buildRandom (F, (unsigned) s); scan::FollowReport f; scan::ApplyControl c; c.fixedBatch = 1000000;
          CHECK (scan::applyIndexEvents (F.ud, F.idx.db(), f, c).ok); ref = F.dump(); }
        for (int b : { 1, 2, 3, 5 })
        {
            Fx F ("r21-02"); buildRandom (F, (unsigned) s); scan::FollowReport f; scan::ApplyControl c; c.fixedBatch = b;
            const auto r = scan::applyIndexEvents (F.ud, F.idx.db(), f, c);
            CHECK (r.ok);
            const auto d = F.dump();
            ++compared;
            if (d != ref)
            {
                ++differ;
                if (first.empty())
                {   // the first differing line of each
                    std::istringstream a (ref), bb (d); std::string la, lb;
                    while (std::getline (a, la) && std::getline (bb, lb)) if (la != lb) break;
                    first = "seed " + std::to_string (s) + " batch " + std::to_string (b) + ": ref '" + la + "' vs '" + lb + "'";
                }
            }
        }
    }
    sldt::note ("compared", std::to_string (compared) + ", differ " + std::to_string (differ) + (first.empty() ? std::string() : " first: " + first));
    CHECK (compared > 0);
    CHECK (differ == 0);
}

// ---------------------------------------------------------------------------------------------------------------------
// R21-03: design v2 4.3 ("Cancel pauses the apply after the current batch (resumes at the next start, at the next pass,
// or on request)") - the GUI never calls AppModel::cancelApply: the only Cancel button cancels the scan and is disabled
// when the scan ends, i.e. exactly when the apply starts. The owner cannot pause a long apply. (Static check of the GUI
// source - the JUCE window cannot be driven here.)
TEST (ReviewR21, GuiCancelPausesTheBackgroundApply)
{
    const auto main = fsys::path (__FILE__).parent_path().parent_path() / "app" / "Main.cpp";
    std::ifstream in (main); std::string src ((std::istreambuf_iterator<char> (in)), {});
    CHECK (! src.empty());
    sldt::note ("main_cpp_calls_cancelApply", src.find ("cancelApply") != std::string::npos ? "yes" : "no");
    CHECK (src.find ("cancelApply") != std::string::npos);
}

// ---------------------------------------------------------------------------------------------------------------------
// R21-04: Diagnose (design v2 4.4) now reports ANY "wal_unverifiable" index as "interrupted_write" - an unfinished save
// that start-up merely drops - and does not count it as a problem. But wal_unverifiable also covers N15's DAMAGED
// COMMITTED frames (here: a bit flip inside the first of several COMMITTED index transactions). SQLite's recovery at
// the next start truncates the index at the damage: committed index events (moves / replacements not yet applied to the
// user data, or events the user data already applied, whose ids are then reused and skipped by the marker) are lost.
// Required: a damaged committed frame is reported as a problem (not healthy), never as an interrupted save.
TEST (ReviewR21, DiagnoseDoesNotPassADamagedCommittedIndexFrameOffAsAnInterruptedSave)
{
    const auto base = fsys::path (sldt::tempDir ("r21-04"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    std::error_code ec;
    {   // several committed index transactions, captured while the WAL holds them (copied before the close)
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Index idx; CHECK (idx.open (reg, "data").ok);
        for (int t = 0; t < 4; ++t)
            CHECK (idx.db().run ("INSERT INTO index_events (kind, root_id, rel_path, generation, at, scan_root) VALUES ('replaced', 'src', ?, 1, 1, 'src')", { "x" + std::to_string (t) + ".wav" }).ok);
        fsys::create_directories (base / "Copy");
        for (const char* f : { "userdata.sqlite", "userdata.sqlite-wal", "userdata.sqlite-intent", "index.sqlite", "index.sqlite-wal" })
            if (fsys::exists (base / "Data" / f)) fsys::copy_file (base / "Data" / f, base / "Copy" / f, fsys::copy_options::overwrite_existing, ec);
        idx.db().close();
    }
    const auto wal = base / "Copy" / "index.sqlite-wal";
    const auto size = fsys::file_size (wal, ec);
    sldt::note ("index_wal_bytes", std::to_string (size));
    CHECK (size > 32 + 4 * 4120);
    {   // flip one byte in the page data of the FIRST frame (committed; more committed transactions follow)
        std::fstream f (wal, std::ios::binary | std::ios::in | std::ios::out); f.seekg (32 + 24 + 100); char c = 0; f.read (&c, 1); c ^= 0x20; f.seekp (32 + 24 + 100); f.write (&c, 1);
    }
    const auto d = app::diagnose (s8 (base / "Copy"), 0);
    std::string adv; for (auto& a : d.advice) adv += a + " || ";
    const auto st = d.json.find ("interrupted_write") != std::string::npos ? std::string ("interrupted_write") : std::string ("other");
    sldt::note ("healthy", d.healthy ? "true" : "false");
    sldt::note ("index_state", st);
    sldt::note ("advice", adv.substr (0, 400));
    CHECK (! d.healthy);
    CHECK (st != "interrupted_write");
    fsys::remove_all (base, ec);
}

// ---------------------------------------------------------------------------------------------------------------------
// R21-05: enableCommitIntent() runs wal_checkpoint(TRUNCATE) at EVERY open of the user data and fails the open when it
// cannot complete. A checkpoint writes the committed WAL pages into the main file, which grows when those commits grew
// the store: with no room to grow (disk full; here: RLIMIT_FSIZE at the main file's current size) the owner cannot open
// an intact library at all - before this change the open needed no write (migrations current, EXCLUSIVE BEGIN/COMMIT is
// empty) and the library could at least be browsed and backed up. The strict bootstrap snapshot accepts the same files.
// Required: an intact library whose WAL cannot be checkpointed right now still opens (writes may be refused).
#ifndef _WIN32
TEST (ReviewR21, FullDiskAtStartLocksTheOwnerOutOfAnIntactLibrary)
{
    const auto base = fsys::path (sldt::tempDir ("r21-05"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err)); }
    // a session that grows the store and ends without a checkpoint (killed after its last commit)
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        fs::RootRegistry reg; if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) ::_exit (2);
        store::UserData ud; if (! ud.open (reg, "data").ok) ::_exit (3);
        const std::string pad (2000, 'y');
        ud.db().exec ("BEGIN");
        for (int i = 0; i < 400; ++i) ud.db().run ("INSERT INTO tags (name) VALUES (?)", { "grow-" + std::to_string (i) + pad });
        if (! ud.db().exec ("COMMIT").ok) ::_exit (4);
        ::_exit (0);
    }
    int st = 0; ::waitpid (pid, &st, 0);
    CHECK (WIFEXITED (st) && WEXITSTATUS (st) == 0);
    std::error_code ec;
    const auto mainSize = fsys::file_size (base / "Data" / "userdata.sqlite", ec), walSize = fsys::file_size (base / "Data" / "userdata.sqlite-wal", ec);
    sldt::note ("main_and_wal_bytes", std::to_string (mainSize) + " / " + std::to_string (walSize));
    CHECK (walSize > mainSize);
    // the bootstrap snapshot accepts the library as it is
    { fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data); store::Db s; std::string wi; const auto r = s.openSnapshot (reg, "data", "userdata.sqlite", &wi);
      sldt::note ("bootstrap", r.ok ? "accepted: " + wi : r.message); CHECK (r.ok); }
    // open with no room for the main file to grow
    const auto out = base / "open.txt";
    const pid_t p2 = ::fork();
    if (p2 == 0)
    {
        ::signal (SIGXFSZ, SIG_IGN);
        struct rlimit rl { (rlim_t) mainSize, (rlim_t) mainSize }; ::setrlimit (RLIMIT_FSIZE, &rl);
        fs::RootRegistry reg; if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) ::_exit (2);
        store::UserData ud; const auto r = ud.open (reg, "data");
        std::string control;
        if (! r.ok)
        {   // control: the same files open and read under the same limit without the forced checkpoint (what the open
            // did before this change: SQLite's recovery needs no write; the EXCLUSIVE BEGIN/COMMIT writes no frame)
            store::Db plain; const auto o = plain.open (reg, "data", "userdata.sqlite");
            const auto e = o.ok ? plain.exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;") : o;
            const auto n = plain.scalarInt ("SELECT count(*) FROM tags WHERE name LIKE 'grow-%'");
            control = " | control (no forced checkpoint): " + std::string (o.ok && e.ok ? "opened" : "failed " + e.message) + ", " + std::to_string (n.value_or (-1)) + " committed rows readable";
        }
        std::ofstream (out) << (r.ok ? std::string ("opened") : "refused: " + r.message) << control;
        ::_exit (0);
    }
    ::waitpid (p2, &st, 0);
    std::ifstream in (out); std::string res; std::getline (in, res);
    sldt::note ("open_with_a_full_disk", res);
    CHECK (res.rfind ("opened", 0) == 0);
    fsys::remove_all (base, ec);
}
#endif
