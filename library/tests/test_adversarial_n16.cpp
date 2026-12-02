// N16 independent adversarial review (suite ADV16), written by a separate reviewing agent against 405b455; adapted
// for N18 only where the reviewed API no longer exists (the post-hoc claim API is removed, so the claim calls are gone:
// the scenario - a pre-existing object at an anticipated output name - is kept) and where the corrected behaviour is
// an honest report instead of a move back (rollback collision). The original file is kept in the N18a evidence and
// was run unchanged on the before-fix branch. Each test FAILED against 405b455 when it demonstrated a counterexample;
// availability limits pass with notes. Linux only where marked.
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
#include <tuple>
#if defined(__linux__)
 #include <fcntl.h>
 #include <sys/stat.h>
 #include <sys/syscall.h>
 #include <unistd.h>
#endif
#if defined(__SANITIZE_ADDRESS__)
extern "C" size_t __sanitizer_get_current_allocated_bytes();
 #define ADV16_HEAP_PROBE 1
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary | std::ios::trunc) << bytes; }
// N18: the "-shm" WAL index is not durable state (SQLite rebuilds it) and is byte-range locked by a live connection on
// Windows, so a crash-state copy leaves it out (the original copied it and could not run on Windows)
void copyDir (const fsys::path& from, const fsys::path& to)
{
    fsys::create_directories (to);
    for (auto& e : fsys::recursive_directory_iterator (from))
    {
        const auto rel = fsys::relative (e.path(), from);
        if (e.is_directory()) { fsys::create_directories (to / rel); continue; }
        const auto n = e.path().filename().string();
        if (n.size() > 4 && n.compare (n.size() - 4, 4, "-shm") == 0) continue;
        fsys::create_directories ((to / rel).parent_path());
        fsys::copy_file (e.path(), to / rel);
    }
}

using Tree = std::map<std::string, std::tuple<int, std::uintmax_t, std::string>>;
Tree tree (const fsys::path& root)
{
    Tree t; std::error_code ec;
    if (! fsys::exists (fsys::symlink_status (root, ec))) return t;
    for (auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
    {
        const auto st = it->symlink_status (ec);
        const int type = fsys::is_symlink (st) ? 2 : fsys::is_directory (st) ? 1 : 0;
        t[s8 (fsys::relative (it->path(), root))] = { type, type == 0 ? it->file_size (ec) : 0, type == 0 ? bytesOf (it->path()) : std::string() };
        if (type == 2) it.disable_recursion_pending();
    }
    return t;
}
std::string diffOf (const Tree& a, const Tree& b)
{
    std::string d;
    for (auto& [k, v] : b) if (! a.count (k)) d += "+" + k + " "; else if (a.at (k) != v) d += "~" + k + " ";
    for (auto& [k, v] : a) if (! b.count (k)) d += "-" + k + " ";
    return d.empty() ? "unchanged" : d;
}
std::string listing (const fsys::path& dir)
{
    std::string s; std::error_code ec;
    for (auto& e : fsys::directory_iterator (dir, ec)) s += s8 (e.path().filename()) + "(" + (e.is_regular_file() ? std::to_string (e.file_size()) : std::string ("dir")) + ") ";
    return s;
}
int ex (sqlite3* db, const std::string& sql)
{
    char* e = nullptr; const int rc = sqlite3_exec (db, sql.c_str(), nullptr, nullptr, &e);
    if (e) { sldt::note ("sql_error", sql.substr (0, 60) + ": " + e); sqlite3_free (e); }
    return rc;
}
std::string q1 (sqlite3* db, const std::string& sql)
{
    sqlite3_stmt* st = nullptr; std::string out = "ERR";
    if (sqlite3_prepare_v2 (db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK)
    {
        if (sqlite3_step (st) == SQLITE_ROW) { const auto* t = sqlite3_column_text (st, 0); out = t ? (const char*) t : "NULL"; }
        else out = std::string ("NOROW ") + sqlite3_errmsg (db);
    }
    else out = std::string ("ERR ") + sqlite3_errmsg (db);
    sqlite3_finalize (st); return out;
}
// what SQLite itself recovers from a copy of the files (hot journal rolled back, WAL recovered)
std::string sqliteSees (const fsys::path& dbFile, const std::string& sql)
{
    sqlite3* db = nullptr;
    if (sqlite3_open_v2 (s8 (dbFile).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) { sqlite3_close (db); return "open failed"; }
    const auto r = q1 (db, sql); sqlite3_close (db); return r;
}
fs::FileIdentity idOf (const fsys::path& dir)
{
    fs::RootRegistry r; r.add ("x", s8 (dir), fs::RootKind::Source); return r.find ("x") ? r.find ("x")->identity : fs::FileIdentity {};
}
void insertSourceRow (sqlite3* db, const std::string& id, const fsys::path& dir)
{
    const auto i = idOf (dir);
    ex (db, "INSERT INTO roots (id, path, kind, added_at, fs_volume, fs_id_hi, fs_id_lo) VALUES ('" + id + "', '" + s8 (dir) + "', 'source', 1, "
            + std::to_string ((std::int64_t) i.volume) + ", " + std::to_string ((std::int64_t) i.idHigh) + ", " + std::to_string ((std::int64_t) i.idLow) + ")");
}
std::string openApp (const fsys::path& data, int* sources = nullptr, bool* threw = nullptr)
{
    app::AppModel m; std::string err; bool ok = false;
    try { ok = m.open (s8 (data), kExe, err); }
    catch (const std::exception& e) { if (threw) *threw = true; return std::string ("EXCEPTION ") + e.what(); }
    int n = 0; if (ok) for (auto& r : m.roots()) n += r.kind == "source";
    if (sources) *sources = n;
    return ok ? "opened sources=" + std::to_string (n) : "refused " + err;
}
fsys::path storeWithSource (const std::string& tag, fsys::path& source)
{
    const auto base = fsys::path (sldt::tempDir (tag));
    source = base / "Samples"; writeFile (source / "kick.wav", "USER SAMPLE kick");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    CHECK (m.addSource (s8 (source)).ok);
    return base;
}
} // namespace

// ================================================================================================= G1 (ownership)
// ADV-1. claimCreated adopts whatever object sits at the claimed name: there is no evidence that the core call created
// it. sd::openMonolith derives its cache folder name deterministically (sha256 of the central directory, 32 hex) and
// REUSES an existing folder that verifies (core/src/Presets.cpp: "if (dir.exists() && verifyDir (dir)) cached = true",
// and the stamp path); Export::monolith (Export.cpp:374-385) then claims that folder, its "complete" file and every
// layer file the reopened kit points into, and ~Staging -> removeOwnedTree deletes them. Reproduced here at the
// SafeWriter level with exactly Export's claim sequence on a folder that existed BEFORE the "core call".
TEST (ADV16, G1_ClaimOfAPreexistingObjectMakesForeignContentDeletable)
{
    const auto base = fsys::path (sldt::tempDir ("adv16-claim"));
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    auto verify = w.makePrivateDir ("data", ".sld-staging-1-2");
    CHECK (verify.status.ok); if (! verify.status.ok) return;
    const std::string cache = "0123456789abcdef0123456789abcdef";            // the extractor's deterministic cache name
    writeFile (base / "UserCache" / cache / "1.wav", "USER'S OWN EXTRACTED SAMPLE (same bytes as the archive entry)");
    writeFile (base / "UserCache" / cache / "complete", "user's sampler cache stamp");
    std::this_thread::sleep_for (std::chrono::milliseconds (20));
    fsys::rename (base / "UserCache" / cache, base / "Data" / ".sld-staging-1-2" / cache);   // present BEFORE the core call
    const auto before = tree (base / "Data" / ".sld-staging-1-2" / cache);
    // N18: there is no claim API any more (nothing but exclusive creation enters the ledger)
    const auto r = w.removeOwnedTree ("data", ".sld-staging-1-2", verify.identity, verify.token);   // ~Staging
    sldt::note ("cleanup", r.ok ? "ok (reported success)" : r.error + " | " + r.detail);
    const auto after = tree (base / "Data" / ".sld-staging-1-2" / cache);
    sldt::note ("foreign_folder_after_cleanup", diffOf (before, after));
    CHECK (before == after);           // G1: content the app did not create is retained
    CHECK (! r.ok);                    // G1: never success while foreign content existed
}

#if defined(__linux__) && defined(SYS_renameat2)
// ADV-2. The ownership marker is removed BY NAME (POSIX unlinkat(".sld-owned"); Windows openRel(".sld-owned") +
// deleteByHandle) after the token was read by path and after the whole walk - its ledger identity (recorded by
// createNew in makePrivateDir) is never compared. A foreign file swapped onto that name in the window is deleted and
// success is reported. Probabilistic: a concurrent atomic exchange (RENAME_EXCHANGE) of the marker with a user file.
TEST (ADV16, G1_MarkerIsDeletedByNameNotByIdentity)
{
    const auto base = fsys::path (sldt::tempDir ("adv16-marker"));
    fsys::create_directories (base / "Data");
    const auto user = base / "UserFolder" / "take-07.wav";
    const std::string userBytes = "IRREPLACEABLE USER TAKE (not created by the app)";
    writeFile (user, userBytes);
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    bool lost = false; int attempts = 0; std::string lastCleanup;
    for (; attempts < 20 && ! lost; ++attempts)   // N18: 20 (405b455 lost the file within 2-6 attempts)
    {
        const std::string rel = "stage" + std::to_string (attempts);
        auto d = w.makePrivateDir ("data", rel);
        if (! d.status.ok) { CHECK (d.status.ok); break; }
        for (int i = 0; i < 300; ++i) w.createNew ("data", rel + "/f" + std::to_string (i) + ".bin", { 1 });   // a walk long enough to race
        const auto marker = base / "Data" / rel / ".sld-owned";
        std::atomic<bool> stop { false };
        std::thread t ([&] { while (! stop) ::syscall (SYS_renameat2, AT_FDCWD, s8 (marker).c_str(), AT_FDCWD, s8 (user).c_str(), 2u /* RENAME_EXCHANGE */); });
        const auto r = w.removeOwnedTree ("data", rel, d.identity, d.token);
        stop = true; t.join();
        lastCleanup = r.ok ? "ok" : r.error + " | " + r.detail.substr (0, 120);
        std::error_code ec;
        const bool atHome = fsys::exists (user, ec) && bytesOf (user) == userBytes;
        const bool inStage = fsys::exists (marker, ec) && bytesOf (marker) == userBytes;
        if (inStage) fsys::rename (marker, user);                                      // put it back for the next attempt
        else if (! atHome) { lost = true; sldt::note ("cleanup_result_when_lost", lastCleanup); }
    }
    sldt::note ("attempts", std::to_string (attempts));
    sldt::note ("user_file", lost ? "DELETED by removeOwnedTree (marker name pointed at it when unlinked)" : "survived all attempts");
    CHECK (! lost);
}
#endif

// held: a nested private directory is not owned by the outer ledger: retained, reported, never a false success
TEST (ADV16, G1_NestedOwnedFoldersHeld)
{
    const auto base = fsys::path (sldt::tempDir ("adv16-nested"));
    fsys::create_directories (base / "Data");
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
    fs::SafeWriter w (reg);
    auto outer = w.makePrivateDir ("data", "stage");
    CHECK (w.createNew ("data", "stage/a.bin", { 1 }).status.ok);
    auto inner = w.makePrivateDir ("data", "stage/inner");
    CHECK (inner.status.ok);
    CHECK (w.createNew ("data", "stage/inner/b.bin", { 2 }).status.ok);
    const auto r1 = w.removeOwnedTree ("data", "stage", outer.identity, outer.token);
    sldt::note ("outer_first", r1.ok ? "ok" : r1.error + " | " + r1.detail);
    CHECK (! r1.ok); CHECK (fsys::exists (base / "Data" / "stage" / "inner" / "b.bin"));
    const auto r2 = w.removeOwnedTree ("data", "stage/inner", inner.identity, inner.token);
    const auto r3 = w.removeOwnedTree ("data", "stage", outer.identity, outer.token);
    sldt::note ("inner_then_outer", std::string (r2.ok ? "ok" : r2.error) + " / " + (r3.ok ? "ok" : r3.error + " " + r3.detail));
    CHECK (r2.ok); CHECK (r3.ok); CHECK (! fsys::exists (base / "Data" / "stage"));
}

// ================================================================================================= G3 (bootstrap)
// ADV-3. "Refuses on missing main file" holds only when the -wal is non-empty. After a clean session the WAL is kept
// (PERSIST_WAL) at 0 bytes, so a store whose main file was lost (deleted, quarantined, failed sync) - with its -wal,
// -shm and index.sqlite still there as evidence of a previous session - is treated as a first run: the session opens
// with NO saved source protected, and a writable root inside the former source is then accepted.
TEST (ADV16, G3_MissingMainFileWithLeftoverSidecarsStartsUnprotected)
{
    fsys::path src; const auto base = storeWithSource ("adv16-nomain", src);
    fsys::create_directories (src / "Exports");
    sldt::note ("data_after_clean_session", listing (base / "Data"));
    fsys::remove (base / "Data" / "userdata.sqlite");
    sldt::note ("data_with_main_lost", listing (base / "Data"));
    app::AppModel m; std::string err;
    const bool ok = m.open (s8 (base / "Data"), kExe, err);
    sldt::note ("reopen", ok ? "opened with " + std::to_string (m.roots().size()) + " roots" : "refused " + err);
    if (ok)
    {
        const auto e = m.addExport (s8 (src / "Exports"));
        sldt::note ("export_root_inside_former_source", e.ok ? "accepted" : e.error);
        if (e.ok)
        {
            std::string expId; for (auto& r : m.roots()) if (r.kind == "export") expId = r.id;
            const auto wr = m.writer().createNew (expId, "written-into-source.txt", { 'x' });
            sldt::note ("write_into_former_source", wr.status.ok ? "written: " + s8 (src / "Exports" / "written-into-source.txt") : wr.status.error);
        }
    }
    CHECK (! ok);
}

// ADV-4. The snapshot ignores a hot ROLLBACK journal. A store whose main file carries uncommitted pages (flushed by a
// write transaction in rollback-journal mode) plus its hot "-journal" is read as-is: the bootstrap sees the
// UNCOMMITTED state (here: every root deleted), while SQLite - and the live open - roll the journal back (root
// present). The session then fails closed only after the writable open, which has already created and written files;
// with the data folder inside the hidden source, those writes land inside a protected root.
TEST (ADV16, G3_HotRollbackJournalIsReadAsCommittedState)
{
    fsys::path src; const auto base = storeWithSource ("adv16-hotjournal", src);
    sqlite3* db = nullptr;
    CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    sldt::note ("journal_mode", q1 (db, "PRAGMA journal_mode=DELETE"));
    CHECK (ex (db, "BEGIN IMMEDIATE; DELETE FROM roots;") == SQLITE_OK);
    CHECK (sqlite3_db_cacheflush (db) == SQLITE_OK);                 // uncommitted pages now in the main file, originals in -journal
    // the on-disk state a crash leaves here: copied (a) as is, (b) for SQLite's own view, (c) relocated into the source
    copyDir (base / "Data", base / "A" / "Data");
    copyDir (base / "Data", base / "B" / "Data");
    copyDir (base / "Data", src / "Data");
    ex (db, "ROLLBACK"); sqlite3_close (db);
    sldt::note ("crash_state_files", listing (base / "A" / "Data"));
    sldt::note ("sqlite_recovers_sources", sqliteSees (base / "B" / "Data" / "userdata.sqlite", "SELECT count(*) FROM roots WHERE kind='source'"));
    std::string snap = "refused";
    {
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "A" / "Data"), fs::RootKind::Data).ok);
        store::Db ro; std::string info;
        const auto r = ro.openSnapshot (reg, "data", "userdata.sqlite", &info);
        if (r.ok) snap = std::to_string (ro.scalarInt ("SELECT count(*) FROM roots WHERE kind='source'").value_or (-1));
        sldt::note ("bootstrap_snapshot_sources", r.ok ? snap + " (" + info + ")" : "refused " + r.message);
    }
    CHECK (snap == "refused" || snap == "1");                       // never the uncommitted state
    const auto before = tree (src);
    const auto out = openApp (src / "Data");
    sldt::note ("open_with_data_inside_hidden_source", out);
    sldt::note ("source_tree_changes", diffOf (before, tree (src)));
    CHECK (out.rfind ("refused", 0) == 0);
    CHECK (before == tree (src));                                    // G2/G3: nothing written inside the source
}

// ADV-5 (robustness). A saved root row with a NULL / non-integer identity column or a NULL id makes the bootstrap
// throw std::bad_variant_access (AppModel.cpp:76/79 std::get) instead of refusing.
TEST (ADV16, G3_MalformedSavedRootRowIsAControlledRefusal)
{
    const std::vector<std::pair<std::string, std::string>> cases = {
        { "identity_hi_null", "UPDATE roots SET fs_id_hi = NULL WHERE kind = 'source'" },
        { "identity_lo_text", "UPDATE roots SET fs_id_lo = 'x' WHERE kind = 'source'" },
        { "id_null", "UPDATE roots SET id = NULL WHERE kind = 'source'" },
    };
    for (const auto& [tag, sql] : cases)
    {
        fsys::path src; const auto base = storeWithSource ("adv16-row", src);
        sqlite3* db = nullptr; sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
        CHECK (ex (db, sql) == SQLITE_OK); sqlite3_close (db);
        bool threw = false;
        const auto out = openApp (base / "Data", nullptr, &threw);
        sldt::note (tag, out);
        CHECK (! threw);
        CHECK (out.rfind ("refused", 0) == 0);
    }
}

// availability (passes; notes): a crash in the middle of ANY user-data write transaction leaves valid, uncommitted
// frames after the last commit. SQLite recovers the store completely; the bootstrap refuses it - on every start.
TEST (ADV16, G3_CrashMidTransactionIsRefusedForeverAlthoughSqliteRecovers)
{
    fsys::path src; const auto base = storeWithSource ("adv16-midtx", src);
    sqlite3* db = nullptr;
    CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    int persist = 1; sqlite3_file_control (db, "main", SQLITE_FCNTL_PERSIST_WAL, &persist);
    CHECK (ex (db, "CREATE TABLE adv_fill (x BLOB)") == SQLITE_OK);
    CHECK (ex (db, "BEGIN IMMEDIATE; INSERT INTO adv_fill VALUES (zeroblob (20000));") == SQLITE_OK);
    CHECK (sqlite3_db_cacheflush (db) == SQLITE_OK);                 // frames of the open transaction reach the WAL
    copyDir (base / "Data", base / "Crash" / "Data");
    copyDir (base / "Data", base / "Sq" / "Data");
    ex (db, "ROLLBACK"); sqlite3_close (db);
    sldt::note ("sqlite_recovers_sources", sqliteSees (base / "Sq" / "Data" / "userdata.sqlite", "SELECT count(*) FROM roots WHERE kind='source'"));
    const auto before = tree (base / "Crash" / "Data");
    const auto a = openApp (base / "Crash" / "Data"), b = openApp (base / "Crash" / "Data");
    sldt::note ("first_start", a); sldt::note ("second_start", b);
    CHECK (a.rfind ("refused", 0) == 0); CHECK (before == tree (base / "Crash" / "Data"));
}

// availability (passes; notes): the exact state of a crash between the fsync of the first commit after a WAL restart
// and SQLite's journal_size_limit truncation: [new generation ... commit][old, already checkpointed generation].
TEST (ADV16, G3_CrashBetweenCommitSyncAndWalTruncationIsRefused)
{
    fsys::path src; const auto base = storeWithSource ("adv16-trunc", src);
    const auto src2 = base / "Samples2"; writeFile (src2 / "snare.wav", "USER SAMPLE snare");
    sqlite3* db = nullptr;
    CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    int persist = 1; sqlite3_file_control (db, "main", SQLITE_FCNTL_PERSIST_WAL, &persist);
    ex (db, "PRAGMA journal_size_limit=0");
    CHECK (ex (db, "CREATE TABLE adv_fill (x BLOB)") == SQLITE_OK);
    for (int i = 0; i < 30; ++i) ex (db, "INSERT INTO adv_fill VALUES (zeroblob (3000))");
    ex (db, "PRAGMA wal_checkpoint(PASSIVE)");
    const auto oldGen = bytesOf (base / "Data" / "userdata.sqlite-wal");
    insertSourceRow (db, "adv-src2", src2);                          // acknowledged commit; restarts + truncates the WAL
    const auto newGen = bytesOf (base / "Data" / "userdata.sqlite-wal");
    sldt::note ("wal_sizes", "old generation " + std::to_string (oldGen.size()) + " B, after the commit " + std::to_string (newGen.size()) + " B");
    CHECK (newGen.size() < oldGen.size());
    copyDir (base / "Data", base / "Crash" / "Data");
    sqlite3_close (db);
    if (newGen.size() >= oldGen.size()) return;
    writeFile (base / "Crash" / "Data" / "userdata.sqlite-wal", newGen + oldGen.substr (newGen.size()));
    copyDir (base / "Crash" / "Data", base / "Sq" / "Data");
    sldt::note ("sqlite_recovers_sources", sqliteSees (base / "Sq" / "Data" / "userdata.sqlite", "SELECT count(*) FROM roots WHERE kind='source'"));
    const auto before = tree (base / "Crash" / "Data");
    const auto out = openApp (base / "Crash" / "Data");
    sldt::note ("start", out);
    CHECK (out.rfind ("refused", 0) == 0); CHECK (before == tree (base / "Crash" / "Data"));
}

// held: commit frames that SHRINK the database (VACUUM in WAL mode), a main file longer than the committed size, a
// header-only WAL, and page sizes 512 / 4096 / 65536 (encoded as 1) - the snapshot equals what SQLite recovers.
TEST (ADV16, G3_SnapshotMatchesSqliteOnShrinkHeaderOnlyWalAndPageSizes)
{
    for (int ps : { 512, 4096, 65536 })
    {
        const auto base = fsys::path (sldt::tempDir ("adv16-shrink"));
        fsys::create_directories (base / "Live"); fsys::create_directories (base / "Snap"); fsys::create_directories (base / "Sq");
        fsys::create_directories (base / "Hdr"); fsys::create_directories (base / "HdrSq");
        sqlite3* db = nullptr;
        CHECK (sqlite3_open_v2 (s8 (base / "Live" / "x.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
        int persist = 1; sqlite3_file_control (db, "main", SQLITE_FCNTL_PERSIST_WAL, &persist);
        ex (db, "PRAGMA page_size=" + std::to_string (ps) + "; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;");
        ex (db, "CREATE TABLE roots (id TEXT, path TEXT); CREATE TABLE fill (x BLOB);");
        for (int i = 0; i < 200; ++i) ex (db, "INSERT INTO fill VALUES (zeroblob (2000))");
        ex (db, "INSERT INTO roots VALUES ('r1','a'),('r2','b'),('r3','c')");
        ex (db, "PRAGMA wal_checkpoint(TRUNCATE)");
        ex (db, "DELETE FROM fill; DELETE FROM roots WHERE id='r2'; INSERT INTO roots VALUES ('r4','d'); VACUUM;");
        for (const char* d : { "Snap", "Sq" }) for (const char* f : { "x.sqlite", "x.sqlite-wal" }) fsys::copy_file (base / "Live" / f, base / d / f);
        for (const char* d : { "Hdr", "HdrSq" })
        {
            fsys::copy_file (base / "Live" / "x.sqlite", base / d / "x.sqlite");
            writeFile (base / d / "x.sqlite-wal", bytesOf (base / "Live" / "x.sqlite-wal").substr (0, 32));
        }
        const auto mainBytes = fsys::file_size (base / "Live" / "x.sqlite"), walBytes = fsys::file_size (base / "Live" / "x.sqlite-wal");
        sqlite3_close (db);
        const std::string ids = "SELECT group_concat (id) FROM (SELECT id FROM roots ORDER BY id)";
        for (const auto& [snapDir, sqDir, tag] : { std::make_tuple ("Snap", "Sq", "shrinking_commit"), std::make_tuple ("Hdr", "HdrSq", "header_only_wal") })
        {
            fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / snapDir), fs::RootKind::Data).ok);
            store::Db ro; std::string info; std::string got = "refused";
            const auto r = ro.openSnapshot (reg, "data", "x.sqlite", &info);
            if (r.ok) { std::vector<store::Row> rows; ro.query (ids, {}, rows); got = rows.empty() || ! std::holds_alternative<std::string> (rows[0][0]) ? "?" : std::get<std::string> (rows[0][0]); }
            const auto want = sqliteSees (base / sqDir / "x.sqlite", ids);
            sldt::note (std::string (tag) + "_ps" + std::to_string (ps), "main " + std::to_string (mainBytes) + " B, wal " + std::to_string (walBytes) + " B | snapshot " + (r.ok ? got + " (" + info + ")" : "refused " + r.message) + " | sqlite " + want);
            CHECK (r.ok); CHECK_EQ (got, want);
        }
    }
}

// held: a second instance reaching the same store through another path spelling (a linked parent folder) is refused
TEST (ADV16, G5_SecondInstanceThroughAnotherPathSpellingHeld)
{
    fsys::path src; const auto base = storeWithSource ("adv16-g5", src);
    std::error_code ec; fsys::create_directory_symlink (base, base.parent_path() / (s8 (base.filename()) + "-alias"), ec);
    if (ec) { sldt::skip ("no symlink"); return; }
    app::AppModel a; std::string e1;
    CHECK (a.open (s8 (base / "Data"), kExe, e1));
    const auto out = openApp (base.parent_path() / (s8 (base.filename()) + "-alias") / "Data");
    sldt::note ("second_instance_via_alias", out);
    CHECK (out.rfind ("refused", 0) == 0);
}

#ifdef ADV16_HEAP_PROBE
// G4 (notes; passes unless the heap exceeds 4x the budget): the budget bounds the snapshot IMAGE only. The rows read
// from it, their record strings, the registry/failed_ copies and the live open's second query are unbudgeted, so the
// startup peak is a multiple of the budget. Measured with a sampling thread on ASan's allocator counter.
TEST (ADV16, G4_StartupPeakVersusBudget)
{
    const auto base = fsys::path (sldt::tempDir ("adv16-heap"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); }
    {
        sqlite3* db = nullptr; sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
        for (int i = 0; i < 12; ++i)
            ex (db, "INSERT INTO roots (id, path, kind, added_at) VALUES ('big" + std::to_string (i) + "', '/nonexistent/' || hex (zeroblob (512 * 1024)), 'export', " + std::to_string (i) + ")");
        sqlite3_close (db);
    }
    const std::uint64_t budget = 16ull << 20;
    auto peakOf = [&] (const fsys::path& data, std::string& out) -> double
    {
        std::atomic<bool> stop { false }; std::atomic<size_t> peak { 0 };
        const size_t baseline = __sanitizer_get_current_allocated_bytes();
        std::thread sampler ([&] { while (! stop) { const size_t n = __sanitizer_get_current_allocated_bytes(); if (n > peak) peak = n; std::this_thread::sleep_for (std::chrono::microseconds (50)); } });
        { app::AppModel m; m.snapshotBudget = budget; std::string err; out = m.open (s8 (data), kExe, err) ? "opened" : "refused " + err; }
        stop = true; sampler.join();
        return (double) (peak - std::min (peak.load(), baseline)) / (1 << 20);
    };
    const auto control = fsys::path (sldt::tempDir ("adv16-heap-control"));
    { app::AppModel m; std::string err; CHECK (m.open (s8 (control / "Data"), kExe, err)); }
    std::string cout_; const double controlMiB = peakOf (control / "Data", cout_);
    sldt::note ("control_empty_store_peak_MiB", std::to_string (controlMiB) + " (" + cout_ + ")");
    const auto mainSize = fsys::file_size (base / "Data" / "userdata.sqlite");
    std::string out; const double peakMiB = peakOf (base / "Data", out);
    sldt::note ("store", std::to_string (mainSize >> 20) + " MiB main file, budget " + std::to_string (budget >> 20) + " MiB, start " + out);
    sldt::note ("startup_heap_peak_above_baseline_MiB", std::to_string (peakMiB));
    CHECK (peakMiB < 4.0 * (double) (budget >> 20));
}
#endif

// ADV-1b (lead a). Export::monolith claims "kit.dudukitz" whenever a file of that name exists after writeMonolith -
// also when writeMonolith FAILED (Export.cpp:355 claims before checking `built`). A foreign file written into the
// staging folder under that name (plain std::ofstream, no rename) is claimed and deleted by ~Staging. (When
// writeMonolith succeeds, juce::TemporaryFile::overwriteTargetFileWithTemporary has already replaced it - core-side.)
TEST (ADV16, G1_ForeignFileAtTheCoreOutputNameIsClaimedAndDeleted)
{
    const auto base = fsys::path (sldt::tempDir ("adv16-kitz"));
    fsys::create_directories (base / "Export");
    fs::RootRegistry reg; CHECK (reg.add ("exp", s8 (base / "Export"), fs::RootKind::Export).ok);
    fs::SafeWriter w (reg);
    auto st = w.makePrivateDir ("exp", ".sld-staging-1-3");
    CHECK (st.status.ok); if (! st.status.ok) return;
    const auto foreign = base / "Export" / ".sld-staging-1-3" / "kit.dudukitz";
    { std::ofstream f (foreign, std::ios::binary); f << "USER'S OWN PORTABLE KIT written straight into the folder"; }
    // N18: there is no claim API any more; ~Staging
    const auto r = w.removeOwnedTree ("exp", ".sld-staging-1-3", st.identity, st.token);
    sldt::note ("cleanup", r.ok ? "ok (reported success)" : r.error + " | " + r.detail);
    sldt::note ("foreign_kit_after_cleanup", fsys::exists (foreign) ? "retained" : "DELETED");
    CHECK (fsys::exists (foreign)); CHECK (! r.ok);
}

#if defined(__linux__)
// ADV-6 (lead b). publishOwned's rollback is a plain renameat (POSIX) whose result is ignored (Windows: renameRelative
// result ignored). (1) FILE publication: when the post-rename validation fails, a foreign file that appeared at the
// original (now free) name is REPLACED by the move back. (2) DIRECTORY publication: when the move back fails
// (something occupies the original name), the call still reports "moved back" while the published folder stays
// visible at the destination.
TEST (ADV16, G1_PublicationRollbackReplacesForeignObjectOrReportsAFalseMoveBack)
{
    const std::string foreignBytes = "FOREIGN FILE that appeared at the staging name";
    // (1) file (destination 40 levels deep so the post-rename containment walk leaves a window)
    {
        const auto base = fsys::path (sldt::tempDir ("adv16-back1"));
        fsys::create_directories (base / "Data");
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        fs::SafeWriter w (reg);
        auto st = w.makePrivateDir ("data", "stage");
        CHECK (w.createNew ("data", "stage/kit.dudukitz", { 1, 2, 3 }).status.ok);
        fs::FileIdentity id; CHECK (w.identityOf ("data", "stage/kit.dudukitz", id).ok);
        std::string deep; for (int i = 0; i < 40; ++i) deep += "d" + std::to_string (i) + "/";
        const auto from = base / "Data" / "stage" / "kit.dudukitz";
        std::atomic<bool> stop { false }, planted { false };
        std::thread t ([&] {                                   // waits for the name to become free (EEXIST until then)
            while (! stop && ! planted)
            {
                const int fd = ::open (s8 (from).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (fd >= 0) { (void) ! ::write (fd, foreignBytes.data(), foreignBytes.size()); ::close (fd); planted = true; }
            }
        });
        w.testHook = [&] (const std::string& at)
        {   // a second link makes the post-rename validation fail -> rollback
            if (at == "publish_validated") { std::error_code ec; fsys::create_hard_link (from, base / "Data" / "second-link", ec); }
        };
        const auto p = w.publishOwned ("data", "stage/kit.dudukitz", deep + "Out.dudukitz", id);
        stop = true; t.join(); w.testHook = nullptr;
        const bool foreignSurvived = fsys::exists (from) && bytesOf (from) == foreignBytes;
        sldt::note ("file_publish", (p.ok ? std::string ("ok") : p.error + " | " + p.detail) + " | foreign planted at original name: " + (planted ? "yes" : "no")
                                    + " | foreign after rollback: " + (foreignSurvived ? "retained" : planted ? "REPLACED by the moved-back file" : "n/a"));
        CHECK (! p.ok);
        if (planted) CHECK (foreignSurvived);
        else sldt::note ("race", "not hit");
    }
    // (2) directory (2000 owned entries so the post-rename validation walk leaves a window)
    {
        const auto base = fsys::path (sldt::tempDir ("adv16-back2"));
        fsys::create_directories (base / "Data");
        fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        fs::SafeWriter w (reg);
        auto st = w.makePrivateDir ("data", "stage");
        for (int i = 0; i < 2000; ++i) w.createNew ("data", "stage/kit/s" + std::to_string (i) + ".bin", { 1 });
        fs::FileIdentity id; CHECK (w.identityOf ("data", "stage/kit", id).ok);
        const auto from = base / "Data" / "stage" / "kit";
        std::atomic<bool> stop { false }, planted { false };
        std::thread t ([&] {
            while (! stop && ! planted)
                if (::mkdir (s8 (from).c_str(), 0755) == 0) { writeFile (from / "other.wav", foreignBytes); planted = true; }
        });
        w.testHook = [&] (const std::string& at) { if (at == "publish_validated") writeFile (from / "intruder.wav", "inserted during publication"); };
        const auto p = w.publishOwned ("data", "stage/kit", "Published", id);
        stop = true; t.join(); w.testHook = nullptr;
        const bool visible = fsys::exists (base / "Data" / "Published");
        sldt::note ("dir_publish", (p.ok ? std::string ("ok") : p.error + " | " + p.detail.substr (0, 80)) + " | occupied original name: " + (planted ? "yes" : "no")
                                   + " | destination after reported rollback: " + (visible ? "STILL PUBLISHED (" + std::to_string (std::distance (fsys::directory_iterator (base / "Data" / "Published"), {})) + " entries)" : "absent")
                                   + " | foreign at original name: " + (fsys::exists (from / "other.wav") && bytesOf (from / "other.wav") == foreignBytes ? "retained" : "gone"));
        CHECK (! p.ok);
        // N18: with the original name occupied the move back is refused (no-replace) and REPORTED with the actual
        // location; without a collision the publication is moved back
        // N18 (ADV18R3-1): the unverified publication stays under its private ".sld-pub-*" name, never the export name
        if (planted) { CHECK (! visible); CHECK_EQ (p.error, std::string ("publish_rollback_failed")); CHECK (p.detail.find (".sld-pub-") != std::string::npos); CHECK (bytesOf (from / "other.wav") == foreignBytes); }
        else { sldt::note ("race", "not hit"); CHECK (! visible); }
    }
}
#endif
