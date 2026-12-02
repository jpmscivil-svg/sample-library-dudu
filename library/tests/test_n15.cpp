// N15 SLD-G1a-021 / 022: ownership needs positive evidence (never timestamps); the bootstrap refuses whenever the
// completeness of the committed root registrations cannot be established.
#include "T.h"
#include "AppModel.h"
#include "fs/SafeWriter.h"
#include "store/Db.h"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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
using Tree = std::map<std::string, std::tuple<int, std::uintmax_t, long long, std::string>>;
Tree tree (const fsys::path& root)
{
    Tree t; std::error_code ec;
    if (! fsys::exists (root, ec)) return t;
    auto add = [&] (const fsys::path& p)
    {
        const auto st = fsys::symlink_status (p, ec);
        const int type = fsys::is_symlink (st) ? 2 : fsys::is_directory (st) ? 1 : 0;
        const auto mt = type == 2 ? 0 : (long long) std::chrono::duration_cast<std::chrono::nanoseconds> (fsys::last_write_time (p, ec).time_since_epoch()).count();
        t[s8 (fsys::relative (p, root.parent_path()))] = { type, type == 0 ? fsys::file_size (p, ec) : 0, mt, type == 0 ? bytesOf (p) : std::string() };
    };
    add (root);
    if (fsys::is_directory (fsys::symlink_status (root, ec)))
        for (auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        { add (it->path()); if (it->is_symlink()) it.disable_recursion_pending(); }
    return t;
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
void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << bytes; }
} // namespace

// ---------------------------------------------------------------------------------------------------- SLD-G1a-021
TEST (N15, R021_ContentCreatedAfterTheStagingIsNeverOwned)
{
    struct Case { std::string tag; std::function<void (const fsys::path& base, const fsys::path& stage)> plant; std::string foreign; };
    const std::vector<Case> cases = {
        { "newer_folder_moved_in", [] (const fsys::path& b, const fsys::path& st) { writeFile (b / "Elsewhere" / "new-folder" / "foreign.wav", "new foreign sample data"); fsys::rename (b / "Elsewhere" / "new-folder", st / "new-folder"); }, "new-folder" },
        { "newer_loose_file_moved_in", [] (const fsys::path& b, const fsys::path& st) { writeFile (b / "Elsewhere" / "loose.wav", "new loose foreign data"); fsys::rename (b / "Elsewhere" / "loose.wav", st / "loose.wav"); }, "loose.wav" },
        { "created_directly_inside", [] (const fsys::path&, const fsys::path& st) { writeFile (st / "app" / "direct.wav", "written straight into the staging folder"); }, "app/direct.wav" },
        { "old_object_moved_in", [] (const fsys::path& b, const fsys::path& st) { fsys::rename (b / "Old" / "old.wav", st / "old.wav"); }, "old.wav" },
        { "same_timestamps_as_app_file", [] (const fsys::path&, const fsys::path& st)
          { writeFile (st / "twin.wav", "foreign twin"); fsys::last_write_time (st / "twin.wav", fsys::last_write_time (st / "app" / "own.bin")); }, "twin.wav" },
        { "app_file_swapped", [] (const fsys::path&, const fsys::path& st) { fsys::remove (st / "app" / "own.bin"); writeFile (st / "app" / "own.bin", "foreign bytes under the app's name"); }, "app/own.bin" },
    };
    for (const auto& c : cases)
    {
        const auto base = fsys::path (sldt::tempDir ("n15-021"));
        fsys::create_directories (base / "Data");
        writeFile (base / "Old" / "old.wav", "an old foreign sample");
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        fs::SafeWriter w (reg);
        auto stage = w.makePrivateDir ("data", "stage");
        CHECK (stage.status.ok); if (! stage.status.ok) continue;
        CHECK (w.createNew ("data", "stage/app/own.bin", { 1, 2, 3 }).status.ok);           // the app's own content
        std::this_thread::sleep_for (std::chrono::milliseconds (100));
        c.plant (base, base / "Data" / "stage");
        const auto before = tree (base / "Data" / "stage" / c.foreign);
        const auto pub = w.publishOwned ("data", "stage", "published", stage.identity);
        sldt::note (c.tag + "_publish", pub.ok ? "ok" : pub.error + " | " + pub.detail);
        CHECK (! pub.ok); CHECK (! fsys::exists (base / "Data" / "published"));
        const auto r = w.removeOwnedTree ("data", "stage", stage.identity, stage.token);
        sldt::note (c.tag + "_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
        CHECK (! r.ok); CHECK_EQ (r.error, std::string ("foreign_residue_retained"));
        CHECK (before == tree (base / "Data" / "stage" / c.foreign));                        // bytes and metadata unchanged
        if (c.tag != "app_file_swapped") CHECK (! fsys::exists (base / "Data" / "stage" / "app" / "own.bin"));   // the app's own file went
    }
}

TEST (N15, R021_ForeignInsertionDuringPublicationIsMovedBackOwnedWorkStillCompletes)
{
    const auto base = fsys::path (sldt::tempDir ("n15-021b"));
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    // (1) foreign content appears after validation, before the rename: the publication is moved back and fails
    {
        auto stage = w.makePrivateDir ("data", "stage");
        CHECK (w.createNew ("data", "stage/kit/a.bin", { 1 }).status.ok);
        fs::FileIdentity kitId; CHECK (w.identityOf ("data", "stage/kit", kitId).ok);
        w.testHook = [&] (const std::string& at) { if (at == "publish_validated") writeFile (base / "Data" / "stage" / "kit" / "intruder.wav", "inserted during publication"); };
        const auto p = w.publishOwned ("data", "stage/kit", "Published", kitId);
        w.testHook = nullptr;
        sldt::note ("insertion_during_publication", p.ok ? "ok" : p.error + " | " + p.detail);
        CHECK (! p.ok); CHECK (! fsys::exists (base / "Data" / "Published"));
        CHECK_EQ (bytesOf (base / "Data" / "stage" / "kit" / "intruder.wav"), std::string ("inserted during publication"));
        const auto r = w.removeOwnedTree ("data", "stage", stage.identity, stage.token);
        sldt::note ("cleanup_after_insertion", r.ok ? "ok" : r.error + " | " + r.detail);
        CHECK (! r.ok); CHECK (fsys::exists (base / "Data" / "stage" / "kit" / "intruder.wav")); CHECK (! fsys::exists (base / "Data" / "stage" / "kit" / "a.bin"));
    }
    // (2) ordinary owned work: nested app content is published and the staging is removed completely
    {
        auto stage = w.makePrivateDir ("data", "stage2");
        CHECK (w.createNew ("data", "stage2/kit/Samples/x.bin", { 1, 2 }).status.ok);
        CHECK (w.createNew ("data", "stage2/kit/kit.json", { 3 }).status.ok);
        fs::FileIdentity kitId; CHECK (w.identityOf ("data", "stage2/kit", kitId).ok);
        const auto p = w.publishOwned ("data", "stage2/kit", "Kit Export", kitId);
        sldt::note ("owned_publish", p.ok ? "ok" : p.error + " | " + p.detail);
        CHECK (p.ok); CHECK_EQ (bytesOf (base / "Data" / "Kit Export" / "Samples" / "x.bin"), std::string ("\x01\x02", 2));
        const auto r = w.removeOwnedTree ("data", "stage2", stage.identity, stage.token);
        sldt::note ("owned_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
        CHECK (r.ok); CHECK (! fsys::exists (base / "Data" / "stage2"));
    }
    // (3) an owned folder whose ownership record is gone (a new session) is never cleaned automatically
    {
        auto stage = w.makePrivateDir ("data", "stage3");
        CHECK (w.createNew ("data", "stage3/app.bin", { 4 }).status.ok);
        fs::SafeWriter fresh (reg);                                                           // a new session: no ledger
        const auto r = fresh.removeOwnedTree ("data", "stage3", stage.identity, stage.token);
        sldt::note ("cleanup_without_record", r.ok ? "ok" : r.error + " | " + r.detail);
        CHECK (! r.ok); CHECK (fsys::exists (base / "Data" / "stage3" / "app.bin"));
    }
}

// ---------------------------------------------------------------------------------------------------- SLD-G1a-022
namespace
{
fsys::path crashedStore (const std::string& tag, bool twoCommits)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    fsys::create_directories (base / "Samples"); fsys::create_directories (base / "Samples2");
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); }
    if (twoCommits) CHECK_EQ (runChild ({ "n13-two-commits-then-exit", s8 (base / "Data"), s8 (base / "Samples"), s8 (base / "Samples2") }), 0);
    else CHECK_EQ (runChild ({ "n11-commit-then-exit", s8 (base / "Data"), s8 (base / "Samples") }), 0);
    return base;
}
std::uint32_t be32 (const unsigned char* p) { return (std::uint32_t) p[0] << 24 | (std::uint32_t) p[1] << 16 | (std::uint32_t) p[2] << 8 | p[3]; }
// offsets of every frame and whether it is a commit frame, read from a WAL that is still intact
std::vector<std::pair<std::uint64_t, bool>> frames (const fsys::path& wal)
{
    const auto w = bytesOf (wal); const auto* p = (const unsigned char*) w.data();
    std::vector<std::pair<std::uint64_t, bool>> out;
    if (w.size() < 32) return out;
    const std::uint64_t fs = 24 + be32 (p + 8);
    for (std::uint64_t o = 32; o + fs <= w.size(); o += fs) out.push_back ({ o, be32 (p + o + 4) != 0 });
    return out;
}
void flip (const fsys::path& f, std::uint64_t at, unsigned char mask) { std::fstream s (f, std::ios::binary | std::ios::in | std::ios::out); s.seekg ((std::streamoff) at); char c = 0; s.get (c); s.seekp ((std::streamoff) at); s.put ((char) (c ^ mask)); }
void zero4 (const fsys::path& f, std::uint64_t at) { std::fstream s (f, std::ios::binary | std::ios::in | std::ios::out); s.seekp ((std::streamoff) at); s.write ("\0\0\0\0", 4); }
std::string openAs (const fsys::path& data, const fsys::path& watch)
{
    const auto before = tree (watch);
    app::AppModel m; std::string err;
    const bool ok = m.open (s8 (data), kExe, err);
    int n = 0; if (ok) for (auto& r : m.roots()) n += r.kind == "source";
    std::string out = ok ? "opened sources=" + std::to_string (n) : "refused " + err;
    if (! ok && ! (before == tree (watch))) out += " [FILES CHANGED ON REFUSAL]";
    return out;
}
} // namespace

TEST (N15, R022_DamageToTheCommittedTransactionsFieldsIsRefused)
{
    const auto one = crashedStore ("n15-022a", false), two = crashedStore ("n15-022b", true);
    const auto f1 = frames (one / "Data" / "userdata.sqlite-wal"), f2 = frames (two / "Data" / "userdata.sqlite-wal");
    CHECK (! f1.empty() && f1.back().second); CHECK (f2.size() >= 2 && f2.back().second);
    if (f1.empty() || f2.size() < 2) return;
    sldt::note ("committed_wal", std::to_string (f1.size()) + " frames (single transaction), " + std::to_string (f2.size()) + " frames (two transactions)");
    struct Case { std::string tag; const fsys::path* base; std::function<void (const fsys::path& wal)> damage; std::string expect; };
    const auto last1 = f1.back().first, last2 = f2.back().first;
    const std::vector<Case> cases = {
        { "control_single_commit", &one, [] (const fsys::path&) {}, "opened sources=1" },
        { "control_two_commits", &two, [] (const fsys::path&) {}, "opened sources=2" },
        { "last_commit_salt1_bitflip", &one, [=] (const fsys::path& w) { flip (w, last1 + 8, 0x01); }, "refused" },
        { "last_commit_salt2_bitflip", &one, [=] (const fsys::path& w) { flip (w, last1 + 12, 0x80); }, "refused" },
        { "last_commit_field_zeroed", &one, [=] (const fsys::path& w) { zero4 (w, last1 + 4); }, "refused" },
        { "last_commit_checksum_bitflip", &one, [=] (const fsys::path& w) { flip (w, last1 + 16, 0x01); }, "refused" },
        { "last_commit_page_bitflip", &one, [=] (const fsys::path& w) { flip (w, last1 + 24 + 200, 0x10); }, "refused" },
        { "first_frame_salt_bitflip", &one, [=] (const fsys::path& w) { flip (w, f1.front().first + 8, 0x01); }, "refused" },
        { "prior_commit_valid_last_commit_salt", &two, [=] (const fsys::path& w) { flip (w, last2 + 8, 0x01); }, "refused" },
        { "prior_commit_valid_last_commit_field", &two, [=] (const fsys::path& w) { zero4 (w, last2 + 4); }, "refused" },
        { "partial_tail", &one, [] (const fsys::path& w) { fsys::resize_file (w, fsys::file_size (w) - 1000); }, "refused" },
        { "stale_generation_tail", &one, [&] (const fsys::path& w)
          {   // frames of another generation (the two-transaction WAL's frames carry other salts) after the last commit
              const auto other = bytesOf (two / "Data" / "userdata.sqlite-wal");
              std::ofstream (w, std::ios::binary | std::ios::app) << other.substr (32);
          }, "refused" },
    };
    for (const auto& c : cases)
    {
        const auto copy = *c.base / ("c-" + c.tag);
        fsys::create_directories (copy);
        fsys::copy (*c.base / "Data", copy / "Data", fsys::copy_options::recursive);
        c.damage (copy / "Data" / "userdata.sqlite-wal");
        const auto out = openAs (copy / "Data", copy / "Data");
        sldt::note (c.tag, out);
        CHECK (out.rfind (c.expect, 0) == 0);
        CHECK (out.find ("FILES CHANGED") == std::string::npos);
    }
    // the data folder moved INTO the source that exists only in the damaged last commit: refused, nothing written
    {
        const auto copy = one / "c-relocated";
        fsys::create_directories (copy / "Samples");
        fsys::copy (one / "Data", copy / "Samples" / "Data", fsys::copy_options::recursive);
        zero4 (copy / "Samples" / "Data" / "userdata.sqlite-wal", last1 + 4);
        const auto out = openAs (copy / "Samples" / "Data", copy / "Samples");
        sldt::note ("relocated_into_unproven_source", out);
        CHECK (out.rfind ("refused", 0) == 0);
        CHECK (out.find ("FILES CHANGED") == std::string::npos);
    }
}

TEST (N15, R022_HealthyStoresAreAcceptedAndKeepNoStaleTail)
{
    const auto base = fsys::path (sldt::tempDir ("n15-022c"));
    fsys::create_directories (base / "Samples");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "Samples")).ok);
        const auto lim = m.userData().db().scalarInt ("PRAGMA journal_size_limit");
        sldt::note ("journal_size_limit", lim ? std::to_string (*lim) : "unknown");
        CHECK (lim && *lim == 0);
        // many writes, a checkpoint and a WAL restart: the WAL holds only the new generation
        auto& db = m.userData().db();
        for (int i = 0; i < 40; ++i) db.run ("INSERT INTO roots (id, path, kind, added_at) VALUES (?, ?, 'export', 0)", { "fill-" + std::to_string (i), std::string (3000, 'p') });
        const auto big = fsys::file_size (base / "Data" / "userdata.sqlite-wal");
        db.exec ("PRAGMA wal_checkpoint(PASSIVE)");                 // backfills without truncating
        db.run ("DELETE FROM roots WHERE id LIKE 'fill-%'", {});    // next write restarts the WAL
        const auto after = fsys::file_size (base / "Data" / "userdata.sqlite-wal");
        sldt::note ("wal_restart", std::to_string (big) + " B -> " + std::to_string (after) + " B");
        CHECK (after < big);
    }
    // a clean close leaves an empty WAL: accepted
    sldt::note ("clean_close_wal_bytes", std::to_string (fsys::exists (base / "Data" / "userdata.sqlite-wal") ? fsys::file_size (base / "Data" / "userdata.sqlite-wal") : 0));
    const auto out = openAs (base / "Data", base / "Data");
    sldt::note ("clean_reopen", out);
    CHECK (out == "opened sources=1");
}
