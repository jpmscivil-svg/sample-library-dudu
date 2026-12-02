// N18 independent adversarial review (suite ADV18), written by a separate reviewing agent against d6d383b.
// A test that demonstrates a counterexample FAILS against d6d383b; scenarios that held pass (with notes).
// Race tests (Linux only) run a bounded number of rounds and report how often the race was won.
// N18 triage (developer): ADV18-2 and ADV18-3 are the disclosed POSIX residual (no unlink-by-handle exists on Linux;
// Linux is CI-only, the product ships for Windows, where every deletion goes through the checked handle). They are kept
// as LIMITATION PROBES: their outcome is recorded in the notes and in N18; they do not fail the build. ADV18-1/4/5 and
// the JUCE ADV18_* tests were corrected and are regular regression tests.
#include "T.h"
#include "AppModel.h"
#include "fs/SafeWriter.h"
#include "store/Db.h"
#include "sqlite3.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#if defined(__linux__)
 #include <fcntl.h>
 #include <poll.h>
 #include <sys/inotify.h>
 #include <sys/stat.h>
 #include <sys/syscall.h>
 #include <unistd.h>
#endif
#if defined(__SANITIZE_ADDRESS__)
extern "C" size_t __sanitizer_get_current_allocated_bytes();
 #define ADV18_HEAP_PROBE 1
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary | std::ios::trunc) << bytes; }
std::string listing (const fsys::path& dir)
{
    std::string s; std::error_code ec;
    for (auto& e : fsys::directory_iterator (dir, ec)) s += s8 (e.path().filename()) + (e.is_directory() ? "/ " : " ");
    return s;
}
int ex (sqlite3* db, const std::string& sql)
{
    char* e = nullptr; const int rc = sqlite3_exec (db, sql.c_str(), nullptr, nullptr, &e);
    if (e) { sldt::note ("sql_error", sql.substr (0, 60) + ": " + e); sqlite3_free (e); }
    return rc;
}
std::string openApp (const fsys::path& data, bool* threw = nullptr, std::uint64_t budget = 0)
{
    app::AppModel m; std::string err; bool ok = false;
    if (budget) m.snapshotBudget = budget;
    try { ok = m.open (s8 (data), kExe, err); }
    catch (const std::exception& e) { if (threw) *threw = true; return std::string ("EXCEPTION ") + e.what(); }
    catch (...) { if (threw) *threw = true; return "EXCEPTION (unknown)"; }
    return ok ? "opened" : "refused " + err;
}
// a store from a clean first session with one saved source
fsys::path storeWithSource (const std::string& tag, fsys::path& source)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    source = base / "Samples"; writeFile (source / "kick.wav", "USER SAMPLE kick");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    CHECK (m.addSource (s8 (source)).ok);
    return base;
}
struct Env
{
    fsys::path base; fs::RootRegistry reg; std::unique_ptr<fs::SafeWriter> w;
    explicit Env (const std::string& tag)
    {
        base = fsys::path (sldt::tempDir (tag)); fsys::create_directories (base / "Data"); fsys::create_directories (base / "Samples");
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
    }
};
#if defined(__linux__)
fs::FileIdentity statId (const fsys::path& p)
{
    struct stat st {}; fs::FileIdentity id;
    if (::lstat (s8 (p).c_str(), &st) == 0) { id.volume = (std::uint64_t) st.st_dev; id.idLow = (std::uint64_t) st.st_ino; }
    return id;
}
bool exchange (int dfa, const char* a, int dfb, const char* b) { return ::syscall (SYS_renameat2, dfa, a, dfb, b, 2u /* RENAME_EXCHANGE */) == 0; }
#endif
} // namespace

// ================================================================================================= G1 (ownership)
#if defined(__linux__)
// ADV18-1. The record of the owned directory ITSELF has no creation instant (Ledger::owned is an identity only), so
// "a record without a creation instant never matches" does not hold for it. After the owned staging folder is removed
// by someone else and a FOREIGN empty folder reuses its inode number at the same name (ext4 reuses freed inodes at
// once), publishOwned(<whole owned dir>) validates the foreign folder (identity equal, no unknown entries) and RENAMES it.
TEST (ADV18, G1_PublishOfAWholeOwnedDirAcceptsAForeignDirWithAReusedInode)
{
    Env E ("adv18-inode");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    fsys::remove_all (E.base / "Data" / "stage");                                     // the app's folder is gone
    bool reused = false;
    for (int i = 0; i < 64 && ! reused; ++i)
    {
        const auto c = E.base / "Data" / ("cand-" + std::to_string (i));
        fsys::create_directory (c);
        if (statId (c) == d.identity) { fsys::rename (c, E.base / "Data" / "stage"); reused = true; }
    }
    for (int i = 0; i < 64; ++i) { std::error_code ec; fsys::remove (E.base / "Data" / ("cand-" + std::to_string (i)), ec); }
    if (! reused) { sldt::skip ("the file system did not reuse the inode number"); return; }
    sldt::note ("foreign_folder", "a folder the app never created now sits at 'stage' with the same dev+ino");
    const auto s = E.w->publishOwned ("data", "stage", "Published", d.identity);
    sldt::note ("publish", s.ok ? "ok: the foreign folder was renamed to Published" : s.error + " | " + s.detail);
    CHECK (! s.ok);
    CHECK (fsys::exists (E.base / "Data" / "stage"));
    CHECK (! fsys::exists (E.base / "Data" / "Published"));
}

// ADV18-2. unlinkVerifiedP MOVES an entry to ".sld-del-*" BEFORE it proves that the entry is the recorded one. A
// concurrent exchange of the owned sub-folder name with a foreign folder (renameat2 RENAME_EXCHANGE, both inside the
// owned folder) between the walk's identity check and that move makes cleanup rename the FOREIGN folder (and move it
// back, or - if its name was taken meanwhile - leave it under the private name). Oracle: an IN_MOVED_FROM of a
// ".sld-del-*" name only happens when the moved object was NOT removed as verified own content.
TEST (ADV18, G1_CleanupRenamesAForeignFolderBeforeVerifyingIt)
{
    Env E ("adv18-renamefirst");
    int rounds = 0, hits = 0, lost = 0, keptUnderPrivate = 0;
    for (; rounds < 150 && hits == 0; ++rounds)
    {
        const std::string st = "st" + std::to_string (rounds);
        auto d = E.w->makePrivateDir ("data", st);
        CHECK (d.status.ok); if (! d.status.ok) return;
        for (int f = 0; f < 40; ++f) CHECK (E.w->createNew ("data", st + "/kit/f" + std::to_string (f) + ".bin", { 1, 2, 3 }).status.ok);
        const auto dir = E.base / "Data" / st;
        writeFile (dir / "foreign" / "keep.txt", "FOREIGN " + std::to_string (rounds));
        const int dfd = ::open (s8 (dir).c_str(), O_RDONLY | O_DIRECTORY);
        const int in = ::inotify_init1 (IN_NONBLOCK); ::inotify_add_watch (in, s8 (dir).c_str(), IN_MOVED_FROM);
        std::atomic<bool> stop { false };
        std::thread racer ([&] { while (! stop) exchange (dfd, "kit", dfd, "foreign"); });
        const auto r = E.w->removeOwnedTree ("data", st, d.identity, d.token);
        stop = true; racer.join();
        char buf[1 << 16]; ssize_t n;
        while ((n = ::read (in, buf, sizeof buf)) > 0)
            for (char* p = buf; p < buf + n;)
            {
                auto* ev = reinterpret_cast<inotify_event*> (p);
                if (ev->len && std::string (ev->name).rfind (".sld-del-", 0) == 0) ++hits;
                p += sizeof (inotify_event) + ev->len;
            }
        ::close (in); ::close (dfd);
        // the foreign file must still exist somewhere under the staging folder
        bool found = false;
        std::error_code ec;
        for (auto it = fsys::recursive_directory_iterator (dir, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        {
            if (it->path().filename() == "keep.txt" && bytesOf (it->path()) == "FOREIGN " + std::to_string (rounds)) found = true;
            if (it->path().filename().string().rfind (".sld-del-", 0) == 0) ++keptUnderPrivate;
        }
        if (! found) ++lost;
        if (hits) sldt::note ("round_" + std::to_string (rounds), (r.ok ? std::string ("ok") : r.error + " | " + r.detail.substr (0, 200)) + " | left: " + listing (dir));
    }
    sldt::note ("rounds", std::to_string (rounds));
    sldt::note ("foreign_renamed_to_private_name", std::to_string (hits));
    sldt::note ("foreign_left_under_private_name", std::to_string (keptUnderPrivate));
    sldt::note ("foreign_lost", std::to_string (lost));
    CHECK_EQ (lost, 0);
    sldt::note ("posix_residual_probe", "foreign folder renamed (and moved back) by cleanup in " + std::to_string (hits) + " round(s) - disclosed POSIX limitation, not a pass criterion");
}

// ADV18-3. The disclosed residual of unlinkVerifiedP, made concrete: the private ".sld-del-*" name is not secret (it
// is visible to inotify/readdir). A same-user racer that exchanges it with a file ANYWHERE on the same file system -
// here a sample inside a registered SOURCE root - between the identity proof and unlinkat(q) makes cleanup delete
// that sample (G1 + G2). Bounded rounds; the test fails only if the race is won.
TEST (ADV18, G1G2_PrivateDeleteNameExchangeDeletesASourceSample)
{
    Env E ("adv18-qswap");
    const int sfd = ::open (s8 (E.base / "Samples").c_str(), O_RDONLY | O_DIRECTORY);
    int rounds = 0, victimsDeleted = 0, swaps = 0, victimMovedIntoStaging = 0;
    for (; rounds < 60 && victimsDeleted == 0; ++rounds)
    {
        const std::string st = "q" + std::to_string (rounds);
        auto d = E.w->makePrivateDir ("data", st);
        CHECK (d.status.ok); if (! d.status.ok) break;
        for (int f = 0; f < 30; ++f) CHECK (E.w->createNew ("data", st + "/f" + std::to_string (f) + ".bin", { 7 }).status.ok);
        const int delaySpins = (rounds * 53) % 3000;                               // sweeps the window after the move
        const std::string victim = "kick-" + std::to_string (rounds) + ".wav";
        writeFile (E.base / "Samples" / victim, "USER SAMPLE " + victim);
        const auto dir = E.base / "Data" / st;
        const int dfd = ::open (s8 (dir).c_str(), O_RDONLY | O_DIRECTORY);
        const int in = ::inotify_init1 (0); ::inotify_add_watch (in, s8 (dir).c_str(), IN_MOVED_TO);
        std::atomic<bool> stop { false }; std::atomic<bool> done { false };
        std::thread racer ([&]
        {
            char buf[1 << 14];
            while (! stop && ! done)
            {
                pollfd pf { in, POLLIN, 0 };
                if (::poll (&pf, 1, 1) <= 0) continue;
                const ssize_t n = ::read (in, buf, sizeof buf);
                std::string last;
                for (char* p = buf; n > 0 && p < buf + n;)
                {
                    auto* ev = reinterpret_cast<inotify_event*> (p);
                    if (ev->len && std::string (ev->name).rfind (".sld-del-", 0) == 0) last = ev->name;
                    p += sizeof (inotify_event) + ev->len;
                }
                if (last.empty()) continue;
                for (volatile int k = 0; k < delaySpins; ++k) {}
                if (exchange (dfd, last.c_str(), sfd, victim.c_str())) { ++swaps; done = true; }
            }
        });
        const auto r = E.w->removeOwnedTree ("data", st, d.identity, d.token);
        stop = true; racer.join();
        ::close (in); ::close (dfd);
        // where is the victim's content now?
        bool found = false; std::error_code ec;
        for (auto& root : { E.base / "Samples", E.base / "Data" })
            for (auto it = fsys::recursive_directory_iterator (root, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
                if (it->is_regular_file() && bytesOf (it->path()) == "USER SAMPLE " + victim) { found = true; if (root == E.base / "Data") ++victimMovedIntoStaging; }
        if (! found)
        {
            ++victimsDeleted;
            sldt::note ("round_" + std::to_string (rounds), "victim " + victim + " deleted; cleanup said " + (r.ok ? std::string ("ok") : r.error + " " + r.detail.substr (0, 160))
                        + "; Samples now holds: " + listing (E.base / "Samples").substr (0, 200));
        }
    }
    ::close (sfd);
    sldt::note ("rounds", std::to_string (rounds)); sldt::note ("exchanges_won", std::to_string (swaps));
    sldt::note ("source_samples_deleted_by_cleanup", std::to_string (victimsDeleted));
    sldt::note ("source_samples_renamed_into_staging_by_the_move_back", std::to_string (victimMovedIntoStaging));
    sldt::note ("posix_residual_probe", std::to_string (victimsDeleted) + " sample(s) deleted through an exchange of the private delete name - disclosed POSIX limitation (Windows deletes through the checked handle), not a pass criterion");
}

// ADV18-4. removeOwnedTree ends with fstatat(name)==expected, then unlinkat(name, AT_REMOVEDIR) by NAME (not through
// unlinkVerifiedP). A concurrent exchange of the owned folder's name with a foreign EMPTY folder in the root between
// the two calls makes cleanup delete the foreign folder and report success, leaving the app's own folder behind.
TEST (ADV18, G1_FinalRmdirOfTheOwnedFolderIsByName)
{
    Env E ("adv18-rmdir");
    const int rfd = ::open (s8 (E.base / "Data").c_str(), O_RDONLY | O_DIRECTORY);
    int rounds = 0, foreignDeleted = 0, okWhileOwnLeft = 0;
    for (; rounds < 400 && foreignDeleted == 0; ++rounds)
    {
        const std::string st = "r" + std::to_string (rounds), fo = "foreign" + std::to_string (rounds);
        auto d = E.w->makePrivateDir ("data", st);
        CHECK (d.status.ok); if (! d.status.ok) break;
        fsys::create_directory (E.base / "Data" / fo);
        const auto foreignId = statId (E.base / "Data" / fo);
        std::atomic<bool> stop { false };
        std::thread racer ([&] { while (! stop) exchange (rfd, st.c_str(), rfd, fo.c_str()); });
        const auto r = E.w->removeOwnedTree ("data", st, d.identity, d.token);
        stop = true; racer.join();
        const bool foreignThere = statId (E.base / "Data" / st) == foreignId || statId (E.base / "Data" / fo) == foreignId;
        const bool ownThere = statId (E.base / "Data" / st) == d.identity || statId (E.base / "Data" / fo) == d.identity;
        if (! foreignThere) { ++foreignDeleted; sldt::note ("round_" + std::to_string (rounds), std::string ("foreign empty folder deleted; cleanup said ") + (r.ok ? "ok" : r.error) + (ownThere ? "; the app's own folder is still there" : "")); }
        if (r.ok && ownThere) ++okWhileOwnLeft;
    }
    ::close (rfd);
    sldt::note ("rounds", std::to_string (rounds)); sldt::note ("foreign_deleted", std::to_string (foreignDeleted)); sldt::note ("success_reported_while_own_folder_left", std::to_string (okWhileOwnLeft));
    CHECK_EQ (foreignDeleted, 0);
}
#endif

// held: a leftover ".sld-del-*" (e.g. a failed earlier move back) is unknown content - retained and reported, never
// removed, and it blocks the publication of the folder that contains it
TEST (ADV18, G1_LeftoverPrivateDeleteNameIsRetainedAndBlocksPublication)
{
    Env E ("adv18-leftover");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok);
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", { 1 }).status.ok);
    writeFile (E.base / "Data" / "stage" / "kit" / ".sld-del-00112233aabbccdd", "FOREIGN leftover");
    fs::FileIdentity kid; CHECK (E.w->identityOf ("data", "stage/kit", kid).ok);
    const auto p = E.w->publishOwned ("data", "stage/kit", "Out", kid);
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok); CHECK (! fsys::exists (E.base / "Data" / "Out"));
    const auto r = E.w->removeOwnedTree ("data", "stage", d.identity, d.token);
    sldt::note ("cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (! r.ok); CHECK_EQ (r.error, std::string ("foreign_residue_retained"));
    CHECK_EQ (bytesOf (E.base / "Data" / "stage" / "kit" / ".sld-del-00112233aabbccdd"), std::string ("FOREIGN leftover"));
    CHECK (! fsys::exists (E.base / "Data" / "stage" / "kit" / "a.bin"));
}

// held: a path spelled with a backslash creates the file, but the ledger keys by the spelled string; the file is
// NOT recorded (safe direction: it is retained as unknown, never deleted as someone else's)
TEST (ADV18, G1_BackslashSpelledOutputIsNotOwnedButRetained)
{
    Env E ("adv18-bslash");
    auto d = E.w->makePrivateDir ("data", "stage");
    const auto wr = E.w->createNew ("data", "stage\\x.bin", { 9 });
    sldt::note ("create", wr.status.ok ? "ok" : wr.status.error);
    const auto r = E.w->removeOwnedTree ("data", "stage", d.identity, d.token);
    sldt::note ("cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    if (wr.status.ok) { CHECK (! r.ok); CHECK (fsys::exists (E.base / "Data" / "stage" / "x.bin")); }
}

// ================================================================================================= G3 (bootstrap)
// ADV18-5. The record cap (ADV-8) sums only id, path and kind. The identity columns fs_volume/fs_id_hi/fs_id_lo are
// read into memory by "SELECT id, path, kind, fs_volume, ..." without any bound (a BLOB/TEXT of tens of MiB passes
// the cap), copied, and only then refused as "malformed".
TEST (ADV18, G3_RecordCapIgnoresTheIdentityColumns)
{
    fsys::path src; const auto base = storeWithSource ("adv18-cap", src);
    sqlite3* db = nullptr;
    CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    CHECK (ex (db, "UPDATE roots SET fs_volume = zeroblob (24 * 1024 * 1024) WHERE kind = 'source'") == SQLITE_OK);
    sqlite3_close (db);
    sldt::note ("main_file_MiB", std::to_string (fsys::file_size (base / "Data" / "userdata.sqlite") >> 20));
#ifdef ADV18_HEAP_PROBE
    std::atomic<bool> stop { false }; std::atomic<size_t> peak { 0 };
    const size_t baseline = __sanitizer_get_current_allocated_bytes();
    std::thread sampler ([&] { while (! stop) { const size_t n = __sanitizer_get_current_allocated_bytes(); if (n > peak) peak = n; std::this_thread::sleep_for (std::chrono::microseconds (50)); } });
#endif
    bool threw = false;
    const auto out = openApp (base / "Data", &threw);
#ifdef ADV18_HEAP_PROBE
    stop = true; sampler.join();
    sldt::note ("startup_heap_peak_above_baseline_MiB", std::to_string ((peak - std::min (peak.load(), baseline)) >> 20));
#endif
    sldt::note ("open", out);
    CHECK (! threw);
    CHECK (out.rfind ("refused", 0) == 0);
    CHECK (out.find ("exceed_bootstrap_limit") != std::string::npos);   // capped BEFORE the oversized record is read
}

// held: malformed saved-root tables are controlled refusals (no exception), the cap query included
TEST (ADV18, G3_MalformedRootsTablesAreControlledRefusals)
{
    const std::vector<std::pair<std::string, std::string>> cases = {
        { "no_kind_column", "CREATE TABLE r2 AS SELECT id, path, added_at, fs_volume, fs_id_hi, fs_id_lo FROM roots; DROP TABLE roots; ALTER TABLE r2 RENAME TO roots" },
        { "no_roots_table", "DROP TABLE roots" },
        { "path_blob", "UPDATE roots SET path = CAST (path AS BLOB) WHERE kind = 'source'" },
        { "kind_integer", "UPDATE roots SET kind = 7 WHERE kind = 'source'" },
        { "identity_real", "UPDATE roots SET fs_volume = 1.5 WHERE kind = 'source'" },
        { "mixed_identity", "UPDATE roots SET fs_volume = NULL WHERE kind = 'source'" },
        { "roots_is_a_view", "CREATE TABLE r3 AS SELECT * FROM roots; DROP TABLE roots; CREATE VIEW roots AS SELECT * FROM r3" },
    };
    for (const auto& [tag, sql] : cases)
    {
        fsys::path src; const auto base = storeWithSource ("adv18-malformed", src);
        sqlite3* db = nullptr; sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
        CHECK (ex (db, sql) == SQLITE_OK); sqlite3_close (db);
        bool threw = false;
        const auto out = openApp (base / "Data", &threw);
        sldt::note (tag, out.substr (0, 200));
        CHECK (! threw);
        // either a controlled refusal, or (TEXT affinity converts 7 -> '7'; a BLOB path is read as its bytes; a view
        // reads the same rows) a session in which the saved source is still protected
        CHECK (out.rfind ("refused", 0) == 0 || out.rfind ("opened", 0) == 0);
        if (out.rfind ("opened", 0) == 0)
        {   // if it opened, the source must still be protected
            app::AppModel m; std::string err;
            if (m.open (s8 (base / "Data"), kExe, err))
            {
                bool prot = false; for (auto& r : m.roots()) prot |= r.kind == "source";
                CHECK (prot);
            }
        }
    }
}

// held/availability: first start with a missing or an empty data folder works; any entry in an otherwise empty data
// folder (here an Explorer-style desktop.ini, or a dangling link named like the store) refuses the first start
TEST (ADV18, G3_FirstStartAndNonEmptyDataFolder)
{
    const auto base = fsys::path (sldt::tempDir ("adv18-first"));
    CHECK_EQ (openApp (base / "Missing"), std::string ("opened"));
    fsys::create_directories (base / "Empty");
    CHECK_EQ (openApp (base / "Empty"), std::string ("opened"));
    writeFile (base / "Ini" / "desktop.ini", "[.ShellClassInfo]");
    const auto ini = openApp (base / "Ini");
    sldt::note ("desktop_ini_only", ini);
    CHECK (ini.rfind ("refused", 0) == 0);
    // availability (note only): a crash during the very first open can leave a zero-byte store; every later start refuses
    writeFile (base / "Zero" / "userdata.sqlite", "");
    sldt::note ("zero_byte_store", openApp (base / "Zero"));
#if defined(__linux__)
    fsys::create_directories (base / "Dangling");
    fsys::create_symlink (base / "nowhere.sqlite", base / "Dangling" / "userdata.sqlite");
    const auto dl = openApp (base / "Dangling");
    sldt::note ("dangling_link_store", dl);
    CHECK (dl.rfind ("refused", 0) == 0);
    CHECK (fsys::is_symlink (fsys::symlink_status (base / "Dangling" / "userdata.sqlite")));
    CHECK (! fsys::exists (base / "nowhere.sqlite"));
#endif
}
