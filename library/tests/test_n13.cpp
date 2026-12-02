// N13 SLD-G1a-019 / 020: cleanup and publication never act on content the app did not create (a relocated protected
// source above all); the bootstrap snapshot is budgeted before allocation, coherent, and refuses whenever committed
// root data could be missing.
#include "T.h"
#include "AppModel.h"
#include "fs/SafeWriter.h"
#include "store/Db.h"
#include "sqlite3.h"
#include <atomic>
#include <cstring>
#include <functional>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <tuple>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }

// full state of a tree: every entry (links not followed) with type, size, mtime and - for files - the full CONTENT
using Tree = std::map<std::string, std::tuple<int, std::uintmax_t, long long, std::string>>;
Tree tree (const fsys::path& root)
{
    Tree t; std::error_code ec;
    if (! fsys::exists (root, ec)) return t;
    for (auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
    {
        const auto st = it->symlink_status (ec);
        const int type = fsys::is_symlink (st) ? 2 : fsys::is_directory (st) ? 1 : 0;
        const auto mt = type == 2 ? 0 : (long long) std::chrono::duration_cast<std::chrono::nanoseconds> (it->last_write_time (ec).time_since_epoch()).count();
        t[s8 (fsys::relative (it->path(), root))] = { type, type == 0 ? it->file_size (ec) : 0, mt, type == 0 ? bytesOf (it->path()) : std::string() };
        if (type == 2) it.disable_recursion_pending();
    }
    return t;
}
std::string diffOf (const Tree& a, const Tree& b)
{
    std::string d;
    for (auto& [k, v] : b)
        if (! a.count (k)) d += "+" + k + " ";
        else if (a.at (k) != v)
        {
            const auto& o = a.at (k);
            d += "~" + k + "(" + (std::get<0> (o) != std::get<0> (v) ? "type " : "") + (std::get<1> (o) != std::get<1> (v) ? "size " : "")
               + (std::get<2> (o) != std::get<2> (v) ? "mtime " + std::to_string (std::get<2> (v) - std::get<2> (o)) + "ns " : "") + (std::get<3> (o) != std::get<3> (v) ? "content" : "") + ") ";
        }
    for (auto& [k, v] : a) if (! b.count (k)) d += "-" + k + " ";
    return d.empty() ? "unchanged" : d;
}
int runChild (const std::vector<std::string>& args)
{
    std::string cmd = "\"" + sldt::selfExe + "\" --child";
    for (auto& a : args) cmd += " \"" + a + "\"";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    return std::system (cmd.c_str());
}
void makeSource (const fsys::path& p)
{
    fsys::create_directories (p / "Kicks" / "Deep" / "Deeper");
    std::ofstream (p / "protected.wav", std::ios::binary) << std::string ("RIFF\x10\x00\x00\x00WAVEdata", 16) << std::string (300, '\x7f');
    std::ofstream (p / "Kicks" / "Deep" / "Deeper" / "k.wav", std::ios::binary) << "deep sample bytes";
}
std::uint32_t be32 (const unsigned char* p) { return (std::uint32_t) p[0] << 24 | (std::uint32_t) p[1] << 16 | (std::uint32_t) p[2] << 8 | p[3]; }
void put32 (unsigned char* p, std::uint32_t v) { p[0] = (unsigned char) (v >> 24); p[1] = (unsigned char) (v >> 16); p[2] = (unsigned char) (v >> 8); p[3] = (unsigned char) v; }
void cksum (const unsigned char* d, size_t n, std::uint32_t& s0, std::uint32_t& s1)   // big-endian WAL checksum
{ for (size_t i = 0; i + 8 <= n; i += 8) { s0 += be32 (d + i) + s1; s1 += be32 (d + i + 4) + s0; } }
std::string sourcesOf (app::AppModel& m) { int n = 0; for (auto& r : m.roots()) n += r.kind == "source"; return std::to_string (n); }
} // namespace

// ---------------------------------------------------------------------------------------------------- SLD-G1a-019
TEST (N13, R019_ProtectedSourceMovedIntoOwnedStagingSurvivesCleanup)
{
    // offline (R-019 exactly), registered online, and replaced identities; moved in at depth 1 and depth 3
    for (int variant = 0; variant < 3; ++variant)
        for (int depth : { 1, 3 })
        {
            const std::string tag = std::string (variant == 0 ? "offline" : variant == 1 ? "online" : "replaced") + "_depth" + std::to_string (depth);
            const auto base = fsys::path (sldt::tempDir ("n13-019"));
            makeSource (base / "Samples"); fsys::create_directories (base / "Exports");
            fs::RootRegistry reg;
            CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
            if (variant != 1)
            {
                const auto saved = reg.find ("src")->identity; reg.remove ("src");
                CHECK (reg.addOffline (variant == 0 ? "src" : "src-previous", s8 (base / "Samples"), fs::RootKind::Source, saved).ok);
            }
            CHECK (reg.add ("exp", s8 (base / "Exports"), fs::RootKind::Export).ok);
            fs::SafeWriter w (reg);
            std::this_thread::sleep_for (std::chrono::milliseconds (20));
            auto stage = w.makePrivateDir ("exp", "stage");
            CHECK (stage.status.ok); if (! stage.status.ok) continue;
            CHECK (w.createNew ("exp", "stage/app/own.bin", { 1, 2, 3 }).status.ok);      // the app's own staged content
            const auto original = tree (base / "Samples");
            fsys::path dest = base / "Exports" / "stage";
            for (int d = 1; d < depth; ++d) { dest /= "nest" + std::to_string (d); fsys::create_directories (dest); }
            fsys::rename (base / "Samples", dest / "returned");
            std::this_thread::sleep_for (std::chrono::milliseconds (100));
            const auto before = tree (dest / "returned");                                      // state right before cleanup
            sldt::note (tag + "_move", diffOf (original, before));
            const auto r = w.removeOwnedTree ("exp", "stage", stage.identity, stage.token);
            sldt::note (tag + "_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
            CHECK (! r.ok);                                                                    // never a false success
            sldt::note (tag + "_after_cleanup", diffOf (before, tree (dest / "returned")));
            CHECK (before == tree (dest / "returned"));                                        // content, metadata, path unchanged
            if (variant == 1) CHECK_EQ (r.error, std::string ("root_unavailable"));            // a moved REGISTERED source stops every write op
            else CHECK (! fsys::exists (base / "Exports" / "stage" / "app" / "own.bin"));        // the app's own content was removed
            CHECK (fsys::exists (base / "Exports" / "stage" / ".sld-owned"));                   // ownership stays provable
            // publication of a tree containing it is refused too, and nothing moves
            const auto pub = w.publishOwned ("exp", "stage", "published", stage.identity);
            sldt::note (tag + "_publish", pub.ok ? "ok" : pub.error + " | " + pub.detail);
            CHECK (! pub.ok); CHECK (! fsys::exists (base / "Exports" / "published"));
            sldt::note (tag + "_after_publish", diffOf (before, tree (dest / "returned")));
            CHECK (before == tree (dest / "returned"));
        }
}

TEST (N13, R019_ForeignResidueIsRetainedAndReportedOwnedCleanupStillWorks)
{
    const auto base = fsys::path (sldt::tempDir ("n13-019b"));
    fsys::create_directories (base / "Data"); fsys::create_directories (base / "Elsewhere" / "folder");
    std::ofstream (base / "Elsewhere" / "folder" / "user.txt") << "user data, not registered anywhere";
    std::ofstream (base / "Elsewhere" / "loose.txt") << "a loose user file";
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
    // (1) ordinary owned cleanup: everything the app created goes, success reported
    {
        auto d = w.makePrivateDir ("data", "scratch-ok");
        CHECK (w.createNew ("data", "scratch-ok/a/b/c.bin", { 9 }).status.ok);
        CHECK (w.createNew ("data", "scratch-ok/top.bin", { 9 }).status.ok);
        const auto r = w.removeOwnedTree ("data", "scratch-ok", d.identity, d.token);
        sldt::note ("owned_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
        CHECK (r.ok); CHECK (! fsys::exists (base / "Data" / "scratch-ok"));
    }
    // (2) an unregistered folder, a loose file and a hard link moved/created in: retained, reported, unchanged
    auto d = w.makePrivateDir ("data", "scratch");
    CHECK (w.createNew ("data", "scratch/mine.bin", { 7 }).status.ok);
    const auto beforeFolder = tree (base / "Elsewhere" / "folder");
    const auto looseBytes = bytesOf (base / "Elsewhere" / "loose.txt");
    fsys::rename (base / "Elsewhere" / "folder", base / "Data" / "scratch" / "folder");
    fsys::rename (base / "Elsewhere" / "loose.txt", base / "Data" / "scratch" / "loose.txt");
    std::error_code ec;
    std::ofstream (base / "Elsewhere" / "linked.txt") << "linked user file";
    fsys::create_hard_link (base / "Elsewhere" / "linked.txt", base / "Data" / "scratch" / "linked.txt", ec);
    const auto r = w.removeOwnedTree ("data", "scratch", d.identity, d.token);
    sldt::note ("foreign_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (! r.ok); CHECK_EQ (r.error, std::string ("foreign_residue_retained"));
    CHECK (r.detail.find ("folder (unknown: no ownership record)") != std::string::npos);
    CHECK (r.detail.find ("loose.txt (unknown: no ownership record)") != std::string::npos);
    if (! ec) CHECK (r.detail.find ("linked.txt (unknown: no ownership record)") != std::string::npos);
    CHECK (beforeFolder == tree (base / "Data" / "scratch" / "folder"));
    CHECK_EQ (bytesOf (base / "Data" / "scratch" / "loose.txt"), looseBytes);
    CHECK_EQ (bytesOf (base / "Elsewhere" / "linked.txt"), std::string ("linked user file"));
    CHECK (! fsys::exists (base / "Data" / "scratch" / "mine.bin"));
    // (3) publishing the protected leaf itself is refused
    fsys::create_directories (base / "Src");
    CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
    const auto srcId = reg.find ("src")->identity;
    reg.remove ("src"); CHECK (reg.addOffline ("src", s8 (base / "Src"), fs::RootKind::Source, srcId).ok);
    fsys::rename (base / "Src", base / "Data" / "returned-src");
    const auto p = w.publishOwned ("data", "returned-src", "renamed-src", srcId);
    sldt::note ("publish_protected_leaf", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok); CHECK (fsys::exists (base / "Data" / "returned-src"));
}

// ---------------------------------------------------------------------------------------------------- SLD-G1a-020
namespace
{
fsys::path freshStore (const std::string& tag)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    fsys::create_directories (base / "Samples");
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); }
    return base;
}
// a WAL whose header and frame checksums are CORRECT, with one commit frame declaring `declaredPages` pages
void writeSyntheticWal (const fsys::path& data, std::uint32_t declaredPages)
{
    const auto main = bytesOf (data / "userdata.sqlite");
    const auto* m = (const unsigned char*) main.data();
    std::uint32_t ps = (std::uint32_t) m[16] << 8 | m[17]; if (ps == 1) ps = 65536;
    std::string wal (32 + 24 + ps, '\0');
    auto* h = (unsigned char*) wal.data();
    put32 (h, 0x377f0683u); put32 (h + 4, 3007000u); put32 (h + 8, ps); put32 (h + 12, 0); put32 (h + 16, 0x11223344u); put32 (h + 20, 0x55667788u);
    std::uint32_t s0 = 0, s1 = 0; cksum (h, 24, s0, s1); put32 (h + 24, s0); put32 (h + 28, s1);
    auto* f = h + 32;
    put32 (f, 1); put32 (f + 4, declaredPages); put32 (f + 8, 0x11223344u); put32 (f + 12, 0x55667788u);
    std::memcpy (f + 24, m, ps);
    cksum (f, 8, s0, s1); cksum (f + 24, ps, s0, s1); put32 (f + 16, s0); put32 (f + 20, s1);
    std::ofstream (data / "userdata.sqlite-wal", std::ios::binary | std::ios::trunc) << wal;
}
} // namespace

#ifdef N13_BEFORE_FIX
TEST (N13, R020_OversizedDeclarationBeforeFix)
{   // before-fix record only: what the unfixed bootstrap does with a checksummed 1 GiB commit declaration
    const auto base = freshStore ("n13-020a");
    writeSyntheticWal (base / "Data", 262144);
    const auto before = tree (base / "Data");
    app::AppModel m; std::string err; bool ok = false; std::string what = "none";
    const auto t0 = std::chrono::steady_clock::now();
    try { ok = m.open (s8 (base / "Data"), kExe, err); } catch (const std::exception& e) { what = e.what(); }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
    sldt::note ("oversized_commit", std::string (ok ? "opened " : "refused ") + err + " | exception: " + what + " | " + std::to_string (ms) + " ms");
    CHECK (! ok); CHECK (err.find ("wal_exceeds_bootstrap_budget") != std::string::npos);
    CHECK (before == tree (base / "Data"));
}
#else
TEST (N13, R020_OversizedDeclarationsAndBudgetAreRefusedBeforeAllocation)
{
    const auto base = freshStore ("n13-020a");
    writeSyntheticWal (base / "Data", 262144);                  // checksummed commit declaring 1 GiB (R-020)
    std::uint64_t largest = 0;
    store::Db::testAllocationGate = [&] (std::uint64_t n) { largest = std::max (largest, n); return true; };
    const auto before = tree (base / "Data");
    {
        app::AppModel m; std::string err;
        const bool ok = m.open (s8 (base / "Data"), kExe, err);
        sldt::note ("oversized_commit", std::string (ok ? "opened " : "refused ") + err + " | largest allocation " + std::to_string (largest) + " B");
        CHECK (! ok); CHECK (err.find ("wal_exceeds_bootstrap_budget") != std::string::npos);
        CHECK (largest <= 65536 + 24);                           // nothing beyond one frame buffer was requested
    }
    CHECK (before == tree (base / "Data"));                      // no write, no sidecar, no metadata change
    // a correct declaration (the store's real page count; the frame repeats page 1) is accepted
    writeSyntheticWal (base / "Data", (std::uint32_t) (fsys::file_size (base / "Data" / "userdata.sqlite") / [&] { const auto b = bytesOf (base / "Data" / "userdata.sqlite"); std::uint32_t ps = (std::uint32_t) (unsigned char) b[16] << 8 | (unsigned char) b[17]; return ps == 1 ? 65536u : ps; }()));
    {
        store::Db::Fingerprint fp; std::string info;
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Db ro; const auto r = ro.openSnapshot (reg, "data", "userdata.sqlite", &info, store::Db::kBootstrapBudget, &fp);
        sldt::note ("valid_declaration", r.ok ? info : r.message);
        CHECK (r.ok);
    }
    // aggregate budget: a real store refused under a tiny injected budget, controlled
    {
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Db ro; const auto r = ro.openSnapshot (reg, "data", "userdata.sqlite", nullptr, 4096);
        sldt::note ("tiny_budget", r.ok ? "accepted" : r.message);
        CHECK (! r.ok); CHECK (r.message.find ("exceeds_bootstrap_budget") != std::string::npos);
    }
    // allocation failure: a controlled refusal, never an exception
    fsys::remove (base / "Data" / "userdata.sqlite-wal");
    store::Db::testAllocationGate = [] (std::uint64_t) { return false; };
    {
        app::AppModel m; std::string err;
        bool ok = false; bool threw = false;
        try { ok = m.open (s8 (base / "Data"), kExe, err); } catch (...) { threw = true; }
        sldt::note ("allocation_failure", std::string (threw ? "THREW" : ok ? "opened" : "refused ") + err);
        CHECK (! threw); CHECK (! ok); CHECK (err.find ("bootstrap_out_of_memory") != std::string::npos);
    }
    store::Db::testAllocationGate = nullptr;
}
#endif

TEST (N13, R020_AmbiguousOrTruncatedFilesAreRefusedValidRecoveryKept)
{
    const auto base = freshStore ("n13-020b");
    fsys::create_directories (base / "Samples2");
    // two committed root transactions left in the WAL by a process exit
    CHECK_EQ (runChild ({ "n13-two-commits-then-exit", s8 (base / "Data"), s8 (base / "Samples"), s8 (base / "Samples2") }), 0);
    const auto walSize = fsys::file_size (base / "Data" / "userdata.sqlite-wal");
    sldt::note ("wal_bytes", std::to_string (walSize));
    auto variant = [&] (const std::string& tag, const std::function<void (const fsys::path&)>& damage) -> std::string
    {
        const auto copy = base / tag; fsys::create_directories (copy);
        fsys::copy (base / "Data", copy / "Data", fsys::copy_options::recursive);
        damage (copy / "Data");
        const auto before = tree (copy / "Data");
        app::AppModel m; std::string err;
        const bool ok = m.open (s8 (copy / "Data"), kExe, err);
        const auto out = std::string (ok ? "opened sources=" + sourcesOf (m) : "refused " + err);
        sldt::note (tag, out);
        if (! ok) CHECK (before == tree (copy / "Data"));     // a refusal writes nothing
        return out;
    };
    CHECK (variant ("valid_two_commits", [] (const fsys::path&) {}) == "opened sources=2");
    // a byte of the FIRST transaction damaged while a later complete commit follows: committed data could be lost
    CHECK (variant ("damaged_before_later_commit", [] (const fsys::path& d)
    { std::fstream f (d / "userdata.sqlite-wal", std::ios::binary | std::ios::in | std::ios::out); f.seekp (32 + 24 + 100); f.put ('\x01'); }).find ("refused") == 0);
    CHECK (variant ("wal_shorter_than_header", [] (const fsys::path& d) { fsys::resize_file (d / "userdata.sqlite-wal", 20); }).find ("refused") == 0);
    CHECK (variant ("main_truncated", [] (const fsys::path& d) { fsys::resize_file (d / "userdata.sqlite", fsys::file_size (d / "userdata.sqlite") - 7); }).find ("refused") == 0);
    CHECK (variant ("main_missing_wal_present", [] (const fsys::path& d) { fsys::remove (d / "userdata.sqlite"); }).find ("refused") == 0);
    CHECK (variant ("shm_missing", [] (const fsys::path& d) { fsys::remove (d / "userdata.sqlite-shm"); }) == "opened sources=2");
}

#ifndef N13_BEFORE_FIX
TEST (N13, R020_SnapshotAndHandoffAreCoherent)
{
    const auto base = freshStore ("n13-020c");
    CHECK_EQ (runChild ({ "n11-commit-then-exit", s8 (base / "Data"), s8 (base / "Samples") }), 0);
    const auto copy = base / "handoff"; fsys::create_directories (copy);
    fsys::copy (base / "Data", copy / "Data", fsys::copy_options::recursive);   // a pristine copy for (2)
    // (1) the files change between reading the main file and the WAL: either the change is impossible (Windows
    //     holds both deny-write) or the snapshot is refused - a mixed snapshot is never accepted
    {
        bool changed = false;
        store::Db::testBetweenSnapshotReads = [&]
        {
            std::ofstream f (base / "Data" / "userdata.sqlite-wal", std::ios::binary | std::ios::app);
            if (f) { f << std::string (4096, '\x42'); f.close(); changed = f.good(); }
        };
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        store::Db ro; const auto r = ro.openSnapshot (reg, "data", "userdata.sqlite");
        store::Db::testBetweenSnapshotReads = nullptr;
        sldt::note ("change_between_reads", std::string (changed ? "change made, " : "change refused by the OS, ") + (r.ok ? "snapshot accepted" : "snapshot refused: " + r.message));
        CHECK (! (changed && r.ok));
    }
    // (2) a root record changed (same id, other path) after the snapshot and before the writable open: refused
    {
        app::AppModel m; std::string err;
        m.testAfterSnapshot = [&]
        {
            sqlite3* db = nullptr;
            sqlite3_open_v2 (s8 (copy / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
            sqlite3_exec (db, "UPDATE roots SET path = path || '-elsewhere' WHERE kind = 'source'", nullptr, nullptr, nullptr);
            sqlite3_close (db);
        };
        const bool ok = m.open (s8 (copy / "Data"), kExe, err);
        sldt::note ("record_changed_after_snapshot", std::string (ok ? "opened " : "refused ") + err);
        CHECK (! ok); CHECK (err.find ("changed after the bootstrap snapshot") != std::string::npos);
    }
}
#endif

TEST (N13, R020_OverlappingStartupsNeverShareAStore)
{
    const auto base = freshStore ("n13-020d");
    CHECK_EQ (runChild ({ "n11-commit-then-exit", s8 (base / "Data"), s8 (base / "Samples") }), 0);
    for (int round = 0; round < 5; ++round)
    {
        std::atomic<int> opened { 0 };
        std::vector<std::string> errs (2);
        auto start = [&] (int i)
        {
            app::AppModel m; std::string err;
            if (m.open (s8 (base / "Data"), kExe, err)) { ++opened; std::this_thread::sleep_for (std::chrono::milliseconds (300)); }
            errs[(size_t) i] = err;
        };
        std::thread a (start, 0), b (start, 1); a.join(); b.join();
        if (round == 0) sldt::note ("overlapping_startups", "opened=" + std::to_string (opened.load()) + " | " + errs[0] + " | " + errs[1]);
        CHECK_EQ (opened.load(), 1);
    }
}
