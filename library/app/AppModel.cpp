#include "AppModel.h"
#include "SavedRoots.h"
#include "sd/Sha256.h"
#include <algorithm>
#include "util/Platform.h"
#include "scan/WorkerIdentifier.h"
#include "worker/Dispatcher.h"
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <ctime>
#include <map>
#include <set>
#include <filesystem>
#include <fstream>
#include <thread>

namespace sld::app
{
namespace { std::string rootSignature (const std::string& path, const fs::FileIdentity& id); }
namespace fsys = std::filesystem;
namespace
{
fsys::path p8 (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
const char* kindName (fs::RootKind k)
{
    switch (k) { case fs::RootKind::Source: return "source"; case fs::RootKind::Protected: return "protected"; case fs::RootKind::Data: return "data";
                 case fs::RootKind::Assets: return "assets"; case fs::RootKind::Export: return "export"; }
    return "?";
}
fs::RootKind kindFrom (const std::string& s)
{
    return s == "assets" ? fs::RootKind::Assets : s == "export" ? fs::RootKind::Export : s == "protected" ? fs::RootKind::Protected : fs::RootKind::Source;
}
// WO-L-D15: "in use by another instance" only when a lock is actually held by another process
std::string storeLockError (const std::string& le)
{
    if (le == "store_in_use") return "user data in use by another instance: " + le;
    return "user data unreadable: " + le + " (the library's userdata.sqlite cannot be opened to lock it; nothing was changed)";
}
std::string rootRecord (const store::Row& r)
{
    std::string s;
    for (auto& v : r)
    {
        if (std::holds_alternative<std::string> (v)) s += "s:" + std::get<std::string> (v);
        else if (std::holds_alternative<std::int64_t> (v)) s += "i:" + std::to_string (std::get<std::int64_t> (v));
        else s += "null";
        s += '\x1f';
    }
    return s;
}
} // namespace

// N09 SLD-G1a-003 / N11 SLD-G1a-017/018: protection first, writable stores second. Saved roots are read from a private
// in-memory snapshot that includes every COMMITTED transaction in the -wal (nothing is written, created or locked), and
// registered before any writable store is created or migrated. Offline and replaced identities join the one protection
// set; if a registered writable root (the data folder itself included) lies inside one, the session fails closed. A saved root that now overlaps, was swapped, or became
// a link stops the session (fail closed: nothing writable is opened). A saved source that is offline keeps protecting
// through its recorded identity. A failed save of a new root un-registers it again.
// N20 R16 (Windows CI): a REFUSED open releases everything it took - the stores, the writer and the session lock - so
// the folder is not held open after the refusal (on Windows a held handle keeps the owner from moving or removing it)
bool AppModel::open (const std::string& dataDir, const std::string& exePath, std::string& error)
{
    if (openImpl (dataDir, exePath, error)) return true;
    writer_.reset();
    idx_.db().close();
    ud_.db().close();
    storeLock_.reset();
    folderLock_.reset();
    reg_ = fs::RootRegistry();
    failed_.clear(); bootRoots_.clear();
    return false;
}

bool AppModel::openImpl (const std::string& dataDir, const std::string& exePath, std::string& error)
{
    exe_ = exePath;
    appDir_ = s8 (p8 (exePath).parent_path());
    dataDir_ = dataDir;
    std::error_code ec;
    // N19 §6 D: the data root's volume is checked BEFORE anything is created (the folder itself, or its parent when the
    // folder does not exist yet)
    {   // N20 R15-02: a data folder REPLACED BY A LINK (moved to another drive, junction left behind) is not opened through
        // the link; the lossless way is named: open the folder the link leads to
        if (std::string target; fs::linkTarget (dataDir_, target))
        {
            error = "data folder refused: " + dataDir_ + " is a link (or junction), not a folder. Nothing was changed. "
                    + (target.empty() ? std::string ("The folder it pointed to is not reachable now; reconnect it, then start the app with --data \"<that folder>\".")
                                      : "Start the app with --data \"" + target + "\" (the folder it leads to) - nothing is lost.");
            return false;
        }
    }
    {
        const bool exists = fsys::exists (p8 (dataDir_), ec);
        const auto where = exists ? dataDir_ : s8 (p8 (dataDir_).parent_path());
        if (auto v = fs::checkWritableVolume (where); ! v.ok) { error = "data folder: " + v.error + " " + v.detail; return false; }
        // N20 R11-04: and its LOCATION is proven before anything is created (as for a recover target)
        if (! fs::identityChainProven (where, ! exists))   // N20 R12-04: the parent of a new folder
        {
            error = "data folder refused: location_not_provable " + dataDir_ + " - the folder is on a location the app cannot prove is outside your"
                    " sample folders (a mounted disk image, a virtual or network disk, or a folder mounted inside it). Nothing was changed."
                    + std::string (exists ? " With the app closed, copy the whole data folder to a folder on an ordinary local disk and start the app"
                                            " with --data \"<that folder>\" - nothing is lost." : " Choose a data folder on an ordinary local disk.");
            return false;
        }
    }
    bool created = false;
    if (! fsys::exists (p8 (dataDir_), ec)) created = fsys::create_directory (p8 (dataDir_), ec);   // the data root itself only (its parent must exist)
    if (ec) { error = "cannot create the data folder: " + ec.message(); return false; }
    if (created && testOpLog) testOpLog ("create_folder");
    if (auto s = reg_.add ("data", dataDir_, fs::RootKind::Data); ! s.ok)
    {   // N20 R12-04: the new folder is proven by itself here; refused, the empty folder this call created is removed again
        if (created) { std::error_code rec; fsys::remove (p8 (dataDir_), rec); }   // N20 R10-03/R10-07: say what to do, not only what failed
        error = "data folder refused: " + s.error + " " + s.detail;
        if (s.error == "location_not_provable")
            error += " - the folder is on a location the app cannot prove is outside your sample folders. With the app closed, copy the"
                     " whole data folder to a folder on an ordinary local disk and start the app with --data \"<that folder>\" - nothing is lost.";
        return false;
    }
    writer_ = std::make_unique<fs::SafeWriter> (reg_);
    // WO-L-D15: one session per data folder from the very first write, held fail-immediately for the whole session.
    // Before the data-folder lock a start has only created the folder itself (above, if it was missing), opened an
    // existing lock artefact, observed whether userdata.sqlite exists (metadata only) and, where there is no store,
    // created the artefact; nothing else in the folder is read or written first. A store WITHOUT an artefact (a library
    // from before this lock, or a copy) is not written to either: its artefact is created only after StoreLock, the
    // read-only snapshot and the re-proof of every saved root (so it is never created inside a saved source, G-SRC;
    // observer ruling 13:05Z 7 Dec, spec defect D26). Whether this is a first start is decided only AFTER the lock.
    const auto op = [] (const char* what) { if (testOpLog) testOpLog (what); };
    const auto isArtefact = [] (const std::string& name)   // case-insensitive where the file system is (Windows, macOS)
    {
#if defined (_WIN32) || defined (__APPLE__)
        const std::string k = store::DataFolderLock::kName;
        return name.size() == k.size() && std::equal (name.begin(), name.end(), k.begin(), [] (char a, char b) { return std::tolower ((unsigned char) a) == std::tolower ((unsigned char) b); });
#else
        return name == store::DataFolderLock::kName;
#endif
    };
    const auto noFiles = [&] (std::string& first) -> bool   // N17 emptiness: the lock artefact never counts
    {
        std::error_code ie;
        op ("list_folder");
        for (fsys::directory_iterator it (p8 (dataDir_), ie); ! ie && it != fsys::directory_iterator(); it.increment (ie))
            if (! isArtefact (s8 (it->path().filename()))) { first = s8 (it->path().filename()); return false; }
        if (ie) { first.clear(); return false; }
        return true;
    };
    const auto observeStore = [&] (bool& seen) -> bool      // false: the folder cannot be read (never taken as "absent")
    {
        std::error_code se;
        seen = fsys::exists (p8 (dataDir_) / "userdata.sqlite", se);
        op (se ? "db_unknown" : seen ? "db_observed" : "db_absent");
        return ! se;
    };
    const auto lockFileError = [] (const std::string& detail)
    {
        return std::string ("data folder refused: the library's lock file (") + store::DataFolderLock::kName + ") in the data folder cannot be opened ("
               + detail + "). Nothing was changed. Check that the file is an ordinary file you are allowed to open, then start the app again.";
    };
    const auto pin = writer_->lockDirectory ("data", "");   // the registered data folder: the path still leads to it after
    if (! pin->status.ok) { error = "data folder refused: " + pin->status.error + " " + pin->status.detail; return false; }
    const fs::FileIdentity dataId = pin->identity;            // the artefact and a first start's store are made in THIS folder
    bool deferred = false;                                  // a store without an artefact: the artefact comes after the roots
    {
        auto lk = store::DataFolderLock::acquire (dataDir_, op, false, &dataId);
        for (int round = 0; lk.outcome == store::DataFolderLock::Outcome::Absent || lk.outcome == store::DataFolderLock::Outcome::CannotCreate; ++round)
        {
            if (round >= 4) { error = lockFileError ("the lock file kept appearing and disappearing"); return false; }
            const bool failedCreate = lk.outcome == store::DataFolderLock::Outcome::CannotCreate;
            if (failedCreate && testStartPause) testStartPause ("after_failed_create");
            // the database is observed FIRST; only then is the artefact's absence established afresh (an absence seen
            // before the database was seen never counts)
            bool dbSeen = false;
            if (! observeStore (dbSeen)) { error = "user data unreadable: data folder cannot be read"; return false; }
            if (dbSeen)
            {
                lk = store::DataFolderLock::acquire (dataDir_, op, false, &dataId);
                if (lk.outcome == store::DataFolderLock::Outcome::Absent) { deferred = true; break; }
                continue;                                   // created meanwhile by another starter: the normal path
            }
            if (failedCreate)
            {   // no store and no artefact, and none can be created: never the contention message. Classified from a
                // listing taken BEFORE the artefact is looked for again: a starter that wrote anything listed here had
                // created its artefact first, so it is found below and this start takes the normal path instead.
                std::string pending;
                std::error_code we;
                if (fsys::file_size (p8 (dataDir_) / "userdata.sqlite-wal", we) > 0 && ! we)
                    pending = "user data unreadable: wal_without_database (refusing to start without the saved roots)";
                else if (std::string first; ! noFiles (first))
                    pending = first.empty() ? "user data unreadable: data folder cannot be listed"
                                            : "user data unreadable: database_missing (userdata.sqlite is missing but the data folder is not empty, e.g. "
                                              + first + "; refusing to start without the saved roots)";
                else
                    pending = "user data: sidecar_create_failed-wal";   // the existing first-start message for a folder nothing can be created in
                lk = store::DataFolderLock::acquire (dataDir_, op, false, &dataId);
                if (lk.outcome == store::DataFolderLock::Outcome::Absent) { error = pending; return false; }
                continue;
            }
            lk = store::DataFolderLock::acquire (dataDir_, op, true, &dataId);   // no store: a first start creates the artefact
        }
        if (! deferred)
        {
            if (lk.outcome == store::DataFolderLock::Outcome::InUse) { error = "user data in use by another instance: " + lk.detail; return false; }
            if (lk.outcome != store::DataFolderLock::Outcome::Held) { error = lockFileError (lk.detail); return false; }
            if (! pin->stillValid()) { error = "data folder refused: the data folder changed while it was being opened. Nothing was written. Start the app again."; return false; }
            folderLock_ = std::move (lk.lock);
        }
    }
    // 1. bootstrap protection from the saved roots (read-only)
    bool haveStore = fsys::exists (p8 (dataDir_) / "userdata.sqlite", ec);
    if (deferred && ! haveStore) { error = "user data unreadable: userdata.sqlite disappeared while the library was being opened; start the app again"; return false; }
    bool resumeFirstStart = false;
    if (haveStore && folderLock_)
    {   // WO-L-D15: a first start that ended (crash) after creating the empty userdata.sqlite and before its first committed
        // write left an EMPTY store and at most its empty sidecars: under the lock, that is still a first start
        std::error_code ze, we;
        const auto mainSize = fsys::file_size (p8 (dataDir_) / "userdata.sqlite", ze);
        const auto walSize = fsys::file_size (p8 (dataDir_) / "userdata.sqlite-wal", we);
        if (! ze && mainSize == 0 && (we ? ! fsys::exists (p8 (dataDir_) / "userdata.sqlite-wal", we) : walSize == 0))
        {
            bool onlyStoreFiles = true; std::error_code ie;
            for (fsys::directory_iterator it (p8 (dataDir_), ie); ! ie && it != fsys::directory_iterator(); it.increment (ie))
            {
                const auto n = s8 (it->path().filename());
                if (! isArtefact (n) && n != "userdata.sqlite" && n != "userdata.sqlite-wal" && n != "userdata.sqlite-shm") { onlyStoreFiles = false; break; }
            }
            if (! ie && onlyStoreFiles) { haveStore = false; resumeFirstStart = true; op ("resume_first_start"); }
        }
    }
    if (! haveStore && ! resumeFirstStart && fsys::file_size (p8 (dataDir_) / "userdata.sqlite-wal", ec) > 0 && ! ec)
    { error = "user data unreadable: wal_without_database (refusing to start without the saved roots)"; return false; }
    // N17 (ADV-3): a missing userdata.sqlite is a FIRST start only if the data folder is empty. Anything else in it
    // (sidecars of a lost store, the index, backups, scratch) means saved roots may have existed: refuse rather than
    // start without their protection.
    if (! haveStore && ! resumeFirstStart)
    {
        std::error_code ie; fsys::directory_iterator it (p8 (dataDir_), ie);
        if (ie) { error = "user data unreadable: data folder cannot be listed (" + ie.message() + ")"; return false; }
        // WO-L-D15: the lock artefact is not content (a folder holding only it is empty)
        if (std::string first; ! noFiles (first))
        { error = "user data unreadable: database_missing (userdata.sqlite is missing but the data folder is not empty, e.g. "
                  + (first.empty() ? std::string ("an entry that cannot be listed") : first) + "; refusing to start without the saved roots)"; return false; }
    }
    store::Db::Fingerprint bootFp;
    if (haveStore)
    {
        // N13 SLD-G1a-020: one session per store, from before the snapshot until the session ends
        std::string le;
        if (testOpLog) testOpLog ("store_lock_attempt");
        storeLock_ = store::StoreLock::acquire (s8 (p8 (dataDir_) / "userdata.sqlite"), le);
        if (testOpLog) testOpLog (storeLock_ ? "store_lock_held" : "store_lock_refused");
        if (! storeLock_) { error = storeLockError (le); return false; }
        store::Db ro;
        if (auto r = ro.openSnapshot (reg_, "data", "userdata.sqlite", &bootWal_, snapshotBudget, &bootFp); ! r.ok) { error = "user data unreadable: " + r.message; return false; }
        std::vector<store::Row> cols;
        ro.query ("SELECT name FROM pragma_table_info('roots')", {}, cols);
        bool hasId = false; for (auto& c : cols) hasId |= ! c.empty() && std::holds_alternative<std::string> (c[0]) && std::get<std::string> (c[0]) == "fs_volume";
        // N17 (ADV-8): the saved root records are bounded BEFORE they are read (the snapshot budget bounds only the
        // image; every record is copied a few times during startup): at most 100000 roots, 4 MiB of text, 128 KiB per path
        {
            std::vector<store::Row> sz;
            // N18 (ADV18-5): every column that is read counts, the identity columns included
            const std::string idCols = hasId ? " + coalesce(length(CAST(fs_volume AS BLOB)), 0) + coalesce(length(CAST(fs_id_hi AS BLOB)), 0) + coalesce(length(CAST(fs_id_lo AS BLOB)), 0)" : "";
            auto qs = ro.query ("SELECT count(*), coalesce(sum(coalesce(length(CAST(id AS BLOB)), 0) + coalesce(length(CAST(path AS BLOB)), 0) + coalesce(length(CAST(kind AS BLOB)), 0)" + idCols + "), 0),"
                                " coalesce(max(length(CAST(path AS BLOB))), 0) FROM roots", {}, sz);
            auto num = [&] (size_t i) { return sz.size() == 1 && sz[0].size() == 3 && std::holds_alternative<std::int64_t> (sz[0][i]) ? std::get<std::int64_t> (sz[0][i]) : -1; };
            if (! qs.ok || num (0) < 0 || num (1) < 0 || num (2) < 0) { error = "saved roots unreadable: " + qs.message; return false; }
            if (num (0) > 100000 || num (1) > (4ll << 20) || num (2) > (128ll << 10))
            { error = "saved roots unreadable: saved_roots_exceed_bootstrap_limit (" + std::to_string (num (0)) + " roots, " + std::to_string (num (1)) + " bytes; refusing to start without their protection)"; return false; }
        }
        std::vector<store::Row> rows;
        auto q = ro.query (hasId ? "SELECT id, path, kind, fs_volume, fs_id_hi, fs_id_lo FROM roots ORDER BY added_at"
                                 : "SELECT id, path, kind, NULL, NULL, NULL FROM roots ORDER BY added_at", {}, rows);
        if (! q.ok) { error = "saved roots unreadable: " + q.message; return false; }
        // N17 (ADV-5): a malformed saved root row is a controlled refusal, never an exception
        for (auto& r : rows)
        {
            auto isS = [&] (size_t i) { return std::holds_alternative<std::string> (r[i]); };
            auto isI = [&] (size_t i) { return std::holds_alternative<std::int64_t> (r[i]); };
            auto isN = [&] (size_t i) { return std::holds_alternative<std::monostate> (r[i]); };
            const bool rowOk = r.size() == 6 && isS (0) && isS (1) && isS (2) && ((isI (3) && isI (4) && isI (5)) || (isN (3) && isN (4) && isN (5)));
            if (! rowOk) { error = "saved roots unreadable: a saved root record is malformed (refusing to start without its protection)"; return false; }
        }
        for (auto& r : rows) bootRoots_.push_back (rootRecord (r));
        if (! registerSavedRoots (reg_, rows, failed_, error)) return false;   // N20 R14: shared with --diagnose
    }
    // the complete protection set is re-proved against every registered root before anything writable opens
    if (auto s = reg_.revalidate(); ! s.ok) { error = "protection unresolved: " + s.error + " " + s.detail; return false; }
    // N13 SLD-G1a-020: the store files must be exactly those the snapshot read (no checkpoint, replacement or
    // change since) - checked immediately before the first writable open
    if (haveStore)
    {
        if (testAfterSnapshot) testAfterSnapshot();
        store::Db::Fingerprint now;
        if (auto r = store::Db::fingerprint (reg_, "data", "userdata.sqlite", now); ! r.ok || ! (now == bootFp))
        { error = "protection unresolved: user data changed after the bootstrap snapshot (" + bootFp.text() + " -> " + now.text() + ")"; return false; }
    }
    if (deferred)
    {   // WO-L-D15 (D26): a store without an artefact. StoreLock is held and every saved root is re-proved (nothing has been
        // written): only now is the artefact created and the data-folder lock taken. A starter that opened an artefact
        // created meanwhile is refused at StoreLock and lets it go at once, so a held lock is retried briefly.
        auto lk = store::DataFolderLock::acquire (dataDir_, op, true, &dataId);
        for (int i = 0; i < 50 && lk.outcome == store::DataFolderLock::Outcome::InUse; ++i)
        {
            std::this_thread::sleep_for (std::chrono::milliseconds (20));
            lk = store::DataFolderLock::acquire (dataDir_, op, true, &dataId);
        }
        if (lk.outcome == store::DataFolderLock::Outcome::Held)
        {
            if (! pin->stillValid()) { error = "data folder refused: the data folder changed while it was being opened. Nothing was written. Start the app again."; return false; }
            folderLock_ = std::move (lk.lock);
        }
        else if (lk.outcome == store::DataFolderLock::Outcome::CannotCreate) op ("fallback");   // database observed first: StoreLock alone
        else if (lk.outcome == store::DataFolderLock::Outcome::InUse) { error = "user data in use by another instance: " + lk.detail; return false; }
        else { error = lockFileError (lk.detail); return false; }
    }
    // 2. writable stores, only now
    if (! storeLock_)
    {   // WO-L-D15: a first start (this process holds the data-folder lock): userdata.sqlite is created EMPTY and the
        // session lock is taken on it BEFORE anything is written into the store (the sidecars, the pragmas, the migrations).
        // A first start that crashed after creating the empty file resumes here with that file.
        std::string le;
        if (! folderLock_) { error = "user data: first start without the data-folder lock"; return false; }   // cannot happen (fallback needs a store)
        if (! resumeFirstStart)
        {
            if (! folderLock_->createEmpty ("userdata.sqlite", le)) { error = "user data: " + le; return false; }
            if (testOpLog) testOpLog ("store_file_create");
        }
        if (testStartPause) testStartPause ("after_store_created");
        if (testOpLog) testOpLog ("store_lock_attempt");
        storeLock_ = store::StoreLock::acquire (s8 (p8 (dataDir_) / "userdata.sqlite"), le);
        if (testOpLog) testOpLog (storeLock_ ? "store_lock_held" : "store_lock_refused");
        if (! storeLock_) { error = storeLockError (le); return false; }
        if (testStartPause) testStartPause ("after_store_lock");
    }
    if (! folderLock_)
    {   // the fallback (StoreLock alone): the artefact is tried once more right before the first write - a folder that has
        // become writable meanwhile gets the full lock; otherwise nothing can be created in it and StoreLock keeps the
        // session exclusive (every start takes StoreLock before any access to the store)
        auto lk = store::DataFolderLock::acquire (dataDir_, op, true, &dataId);
        if (lk.outcome == store::DataFolderLock::Outcome::Held && pin->stillValid()) folderLock_ = std::move (lk.lock);
        else if (lk.outcome == store::DataFolderLock::Outcome::InUse) { error = "user data in use by another instance: " + lk.detail; return false; }
    }
    // the artefact still names the locked file (POSIX: not unlinked or replaced since) - checked right before the first write
    if (folderLock_ && ! folderLock_->stillAtPath())
    { error = std::string ("data folder refused: the library's lock file (") + store::DataFolderLock::kName + ") was removed or replaced while the library was being opened. Nothing was written. Start the app again."; return false; }
    if (auto r = ud_.open (reg_, "data"); ! r.ok) { error = "user data: " + r.message; return false; }
    const std::string readOnly = ud_.db().writesDisabled();     // N20 R21-05: disk full at open - the library opens read only
    // N11 SLD-G1a-018: this session owns the user-data store exclusively (one writer, no foreign snapshot that could
    // hold a checkpoint back); a store already in use by another instance or reader makes the session fail closed
    if (auto r = ud_.db().exec ("PRAGMA locking_mode=EXCLUSIVE; BEGIN IMMEDIATE; COMMIT;"); ! r.ok)
    {   // WO-L-D15: the contention message only for a lock another holder has (SQLITE_BUSY 5 / SQLITE_LOCKED 6)
        const int primary = r.code & 0xff;
        ud_.db().close();
        error = (primary == 5 || primary == 6 ? "user data in use by another instance: " : "user data unreadable: ") + r.message;
        return false;
    }
    {   // N13 SLD-G1a-020: the live store (SQLite's own recovery) must hold exactly the root RECORDS the bootstrap
        // snapshot protected (id, path, kind and saved identity) - otherwise the session fails closed
        std::vector<store::Row> cols, live;
        ud_.db().query ("SELECT name FROM pragma_table_info('roots')", {}, cols);
        bool hasId = false; for (auto& c : cols) hasId |= ! c.empty() && std::holds_alternative<std::string> (c[0]) && std::get<std::string> (c[0]) == "fs_volume";
        if (auto q = ud_.db().query (hasId ? "SELECT id, path, kind, fs_volume, fs_id_hi, fs_id_lo FROM roots ORDER BY added_at"
                                           : "SELECT id, path, kind, NULL, NULL, NULL FROM roots ORDER BY added_at", {}, live); ! q.ok)
        { ud_.db().close(); error = "saved roots unreadable: " + q.message; return false; }
        std::vector<std::string> liveRec; for (auto& r : live) liveRec.push_back (rootRecord (r));
        if (liveRec != bootRoots_)
        { ud_.db().close(); error = "protection unresolved: saved roots differ from the bootstrap snapshot"; return false; }
    }
    if (auto r = idx_.open (reg_, "data"); ! r.ok) { error = "index: " + r.message; return false; }
    // record identities of roots saved before identities were stored
    for (auto& root : reg_.roots())
        if (root.kind != fs::RootKind::Data)
            ud_.db().run ("UPDATE roots SET fs_volume=?, fs_id_hi=?, fs_id_lo=? WHERE id=? AND fs_volume IS NULL",
                          { (std::int64_t) root.identity.volume, (std::int64_t) root.identity.idHigh, (std::int64_t) root.identity.idLow, root.id });
    // N20 R2-10: at startup too, a saved source whose folder now sits on another volume (GUID) with the same serial
    // number and file id is a possible sector clone - kept protected, never used as the saved source
    {
        std::vector<fs::Root> online = reg_.roots();   // a copy (N20 R18-01)
        for (auto& root : online)
        {
            if (root.kind != fs::RootKind::Source || root.volumeGuid.empty()) continue;
            std::vector<store::Row> g; ud_.db().query ("SELECT volume_guid FROM roots WHERE id = ?", { root.id }, g);
            const std::string saved = ! g.empty() && std::holds_alternative<std::string> (g[0][0]) ? std::get<std::string> (g[0][0]) : std::string();
            if (saved.empty() || saved == root.volumeGuid) continue;
            reg_.remove (root.id);
            if (auto o = reg_.addOffline (root.id, root.path, root.kind, root.identity); ! o.ok)
            { error = "protection unresolved for saved source " + root.path + ": " + o.error + " " + o.detail; return false; }
            failed_.push_back ({ root.id, root.path, "source", "possible clone: same identity on another volume (protected; not used)" });
        }
    }
    for (auto& root : reg_.roots())                                                        // N20 R1-08 backfill
        if (root.kind != fs::RootKind::Data && ! root.volumeGuid.empty())
            ud_.db().run ("UPDATE roots SET volume_guid = ? WHERE id = ? AND volume_guid IS NULL", { root.volumeGuid, root.id });
    // T-ID-4: sources saved without a current-format signature get one (read-only, bounded listing of the source)
    for (auto& root : reg_.roots())
        if (root.kind == fs::RootKind::Source)
        {
            std::vector<store::Row> mh;
            ud_.db().query ("SELECT marker_hash FROM roots WHERE id = ?", { root.id }, mh);
            const bool current = ! mh.empty() && std::holds_alternative<std::string> (mh[0][0]) && std::get<std::string> (mh[0][0]).rfind ("sig2:", 0) == 0;
            if (! current) { const auto sig = rootSignature (root.path, root.identity); if (! sig.empty()) ud_.db().run ("UPDATE roots SET marker_hash = ? WHERE id = ?", { sig, root.id }); }
        }
    lastCheckpoint_ = ud_.db().checkpoint();
    pool_ = std::make_unique<worker::WorkerPool> (exe_, writer_.get(), "data");
    if (auto r = discover_.open (reg_, "data", "index.sqlite"); ! r.ok) { error = "index (read connection): " + r.message; return false; }
    discover_.exec ("PRAGMA query_only = 1");
    discover_.exec ("PRAGMA cache_size = -49152");               // L-P2: 48 MB page cache for Discover reads (UI budget 800 MB)
    // SLD-G2a: the asynchronous exact count reads on its own connection; its 16 MB cache comes out of the Discover 64 MB
    // (48 + 16): no new budget
    if (auto r = counter_.open (reg_, "data", "index.sqlite"); ! r.ok) { error = "index (count connection): " + r.message; return false; }
    counter_.exec ("PRAGMA query_only = 1");
    counter_.exec ("PRAGMA cache_size = -16384");
    {   // G2P-04 / B6-01: a removal a quit cut short before its first index step leaves the source's quarantine entries and
        // duplicate groups; they go now (bounded: the quarantine list and the existing groups), the rows at the next indexing
        std::vector<store::Row> rr;
        if (ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL AND kind = 'source'", {}, rr).ok)
            for (auto& x : rr)
                if (std::holds_alternative<std::string> (x[0]))
                {
                    const auto& id = std::get<std::string> (x[0]);
                    (void) deleteRootQuarantine (id);
                    if (idx_.db().scalarInt ("SELECT 1 FROM files WHERE root_id = ? LIMIT 1", { id })) dropRootFromDuplicates (id);
                }
    }
    cache_ = std::make_unique<audition::Cache>();
    auditioner_ = std::make_unique<audition::Auditioner> (*pool_, *cache_);
    // N20 R1-13: events left by a session that ended between a scan and their application are applied now
    // N20 bounded saves: the index's identity is made here, on this thread (the runner's connection only reads)
    if (auto r = scan::ensureIndexInstance (idx_); ! r.ok) startNote_ = "index events not applied yet (retried after the next indexing): " + r.message;
    else if (backgroundApply)
    {   // design v2 4.3: in the background - the window opens at once; an interrupted apply resumes where it stopped
        // N20 R21-06: the runner's index connection is opened HERE, on this thread (the registry is not thread safe and
        // the UI thread changes it); the runner thread takes it over and is its only user from then on
        auto ix = std::make_shared<std::unique_ptr<store::Index>> (std::make_unique<store::Index>());
        if (auto r = (*ix)->open (reg_, "data"); ! r.ok) { startNote_ = "index changes not applied yet: index (apply connection): " + r.message; ix->reset(); }
        else if (auto q = (*ix)->db().exec ("PRAGMA query_only = 1"); ! q.ok) { startNote_ = "index changes not applied yet: index (apply connection): " + q.message; ix->reset(); }
        applier_ = std::make_unique<scan::ApplyRunner> (ud_, [ix] (std::string& e) -> std::unique_ptr<store::Index>
        {
            if (*ix) return std::move (*ix);
            e = "the index connection for applying index changes is unavailable; restart the app";
            return nullptr;
        });
        applier_->setOnChange (applyListener_);
        applier_->request();
    }
    else { scan::FollowReport fr; if (auto r = scan::applyIndexEvents (ud_, idx_, fr); ! r.ok) startNote_ = "index events not applied yet (retried after the next indexing): " + r.message; }
    if (! readOnly.empty()) startNote_ = "Your library is open READ ONLY for this session: " + readOnly + ". Everything saved before is intact; free some disk space and restart to make changes.";
    return true;
}

fs::Status AppModel::addRoot (const std::string& path, fs::RootKind kind, const std::string& prefix, std::string* idOut)
{
    const std::string id = prefix + "-" + std::to_string (std::time (nullptr)) + "-" + std::to_string (reg_.roots().size() + reg_.offline().size());
    if (idOut) *idOut = id;
    if (kind == fs::RootKind::Source) if (auto c = reg_.checkNewSource (path); ! c.ok) return c;   // N20 R13-01
    if (auto s = reg_.add (id, path, kind); ! s.ok) return s;
    // N20 R13-04: everything the post-commit check verifies is checked BEFORE the row is written, so "not saved" is true
    if (auto v = reg_.revalidate(); ! v.ok) { reg_.remove (id); return fs::Status::fail ("root_not_saved", "a registered folder is unavailable (" + v.error + " " + v.detail + "); nothing was saved"); }
    const auto ident = reg_.find (id)->identity;   // a copy (N20 R18-01)
    store::Db::Tx tx (ud_.db());
    auto r = tx.active() ? ud_.db().run ("INSERT INTO roots (id, path, kind, added_at, fs_volume, fs_id_hi, fs_id_lo) VALUES (?,?,?,?,?,?,?)",
                                         { id, path, std::string (kindName (kind)), (std::int64_t) std::time (nullptr),
                                           (std::int64_t) ident.volume, (std::int64_t) ident.idHigh, (std::int64_t) ident.idLow })
                         : store::DbResult { false, 0, tx.beginResult().message };
    if (r.ok) r = tx.commit();
    if (r.ok && testAfterRootCommit) testAfterRootCommit();
    // the row is committed (synchronous=FULL) and the bootstrap recovers committed WAL transactions, so the root is
    // durable whatever the checkpoint does; its real outcome is recorded, not assumed
    if (r.ok) lastCheckpoint_ = ud_.db().checkpoint();
    const bool committed = r.ok;
    if (r.ok) r = ud_.db().verifyFiles();
    if (! r.ok)
    {   // N20 R13-04: a committed row is not reported as "not saved": it is removed again, or reported as saved
        reg_.remove (id);
        if (committed)
        {
            auto d = ud_.db().run ("DELETE FROM roots WHERE id = ?", { id });
            if (! d.ok) return fs::Status::fail ("root_saved_unverified", "the folder is saved and is used from the next start; the check after saving failed: " + r.message);
        }
        return fs::Status::fail ("root_not_saved", r.message);
    }
    if (const auto root = reg_.find (id); root && ! root->volumeGuid.empty())                 // N20 R1-08
        ud_.db().run ("UPDATE roots SET volume_guid = ? WHERE id = ?", { root->volumeGuid, id });
    return fs::Status::good();
}

namespace
{
// bounded and read-only (L0b T-ID-4; N20 self-test finding W3): a deterministic breadth-first sample of the root's FILES -
// relative path and size of up to 256 files, at most 64 folder listings, depth <= 8, sorted. Folder names alone are not
// a signature (two different libraries often share a folder skeleton); fewer than 8 non-empty files give no signature,
// so small or empty folders are never "the same" as another.
// N20 R1-08: files an OS or file manager adds by itself never decide whether two folders hold the same library
bool housekeeping (const std::string& name)
{
    std::string n; for (char c : name) n += (char) std::tolower ((unsigned char) c);
    static const char* k[] = { "thumbs.db", "desktop.ini", ".ds_store", ".spotlight-v100", ".trashes", ".fseventsd", "system volume information", "$recycle.bin", ".localized", "ehthumbs.db" };
    for (auto x : k) if (n == x) return true;
    return n.rfind ("._", 0) == 0;
}
std::string rootSignature (const std::string& path, const fs::FileIdentity& id)
{
    std::vector<std::string> files; int nonEmpty = 0, listings = 0;
    std::vector<std::pair<std::string, int>> queue { { "", 0 } };
    for (size_t qi = 0; qi < queue.size() && listings < 64 && files.size() < 256; ++qi)
    {
        const auto [dir, depth] = queue[qi];
        auto l = fs::listBeneath (path, id, dir, 4096); ++listings;
        if (! l.status.ok) continue;
        std::sort (l.entries.begin(), l.entries.end(), [] (const fs::DirEntry& a, const fs::DirEntry& b) { return a.name < b.name; });
        for (auto& e : l.entries)
        {
            if (e.badName || housekeeping (e.name)) continue;
            const auto rel = dir.empty() ? e.name : dir + "/" + e.name;
            if (e.kind == fs::DirEntry::Dir && depth < 8) queue.push_back ({ rel, depth + 1 });
            else if (e.kind == fs::DirEntry::File && files.size() < 256) { files.push_back (rel + "|" + std::to_string (e.size)); nonEmpty += e.size > 0; }
        }
    }
    if (nonEmpty < 8) return {};
    std::sort (files.begin(), files.end());
    sd::Sha256 h;
    for (auto& it : files) { h.update (it.data(), it.size()); h.update ("\n", 1); }
    return "sig2:" + h.finishHex();
}
} // namespace

fs::Status AppModel::addSource (const std::string& path, SameAs choice)
{
    if (closed_.load()) return fs::Status::fail ("closed");

    const auto st = plat::statNoFollow (path);
    if (! st.ok || ! st.isDir) return addRoot (path, fs::RootKind::Source, "src");          // add() reports the problem
    const fs::FileIdentity ident { st.volume, st.idHigh, st.idLow };
    // relabelled drive: the identity of an offline saved source (never a "-previous" replaced identity)
    std::vector<fs::Root> off = reg_.offline();
    for (const auto& o : off)
    {
        auto endsWith = [&] (const char* suf) { const std::string x (suf); return o.id.size() >= x.size() && o.id.compare (o.id.size() - x.size(), x.size(), x) == 0; };
        if (o.identity != ident || o.kind != fs::RootKind::Source || endsWith ("-previous") || endsWith ("-at-path") || endsWith ("-follow") || endsWith ("-follow-target")) continue;   // not saved sources
        {   // N20 R1-08: a sector clone keeps the serial number and file ids but not the volume GUID - asked, never merged
            std::vector<store::Row> g; ud_.db().query ("SELECT volume_guid FROM roots WHERE id = ?", { o.id }, g);
            const std::string saved = ! g.empty() && std::holds_alternative<std::string> (g[0][0]) ? std::get<std::string> (g[0][0]) : std::string();
            const std::string now = fs::volumeGuidOf (path);
            if (! saved.empty() && ! now.empty() && saved != now && choice == SameAs::Ask)
                return fs::Status::fail ("possible_clone_or_copy", o.id + " (" + o.path + "): same identity on another volume");
            if (! saved.empty() && ! now.empty() && saved != now) break;                       // owner chose a new root
        }
        if (auto s = reg_.promoteOffline (o.id, path); ! s.ok) return s;
        store::Db::Tx tx (ud_.db());
        auto r = tx.active() ? ud_.db().run ("UPDATE roots SET path = ? WHERE id = ?", { path, o.id }) : store::DbResult { false, 0, tx.beginResult().message };
        if (r.ok) r = tx.commit();
        if (! r.ok)
        {   // fail closed: back to offline under its saved identity
            reg_.remove (o.id); reg_.addOffline (o.id, o.path, o.kind, o.identity);
            return fs::Status::fail ("root_not_saved", r.message);
        }
        failed_.erase (std::remove_if (failed_.begin(), failed_.end(), [&] (const RootRow& f) { return f.id == o.id; }), failed_.end());
        auto ok = fs::Status::good(); ok.detail = "relabelled:" + o.id;
        return ok;
    }
    const auto sig = rootSignature (path, ident);
    if (choice == SameAs::Ask && ! sig.empty())
    {
        std::vector<store::Row> same;
        ud_.db().query ("SELECT id, path FROM roots WHERE kind = 'source' AND marker_hash = ?", { sig }, same);
        if (! same.empty())
            return fs::Status::fail ("possible_clone_or_copy", std::get<std::string> (same[0][0]) + " (" + std::get<std::string> (same[0][1]) + ")");
    }
    std::string id;
    if (auto s = addRoot (path, fs::RootKind::Source, "src", &id); ! s.ok) return s;
    if (! sig.empty()) ud_.db().run ("UPDATE roots SET marker_hash = ? WHERE id = ?", { sig, id });
    return fs::Status::good();
}
fs::Status AppModel::addExport (const std::string& path) { if (closed_.load()) return fs::Status::fail ("closed"); return addRoot (path, fs::RootKind::Export, "exp"); }

fs::Status AppModel::setAssets (const std::string& path)
{
    if (closed_.load()) return fs::Status::fail ("closed");

    if (fs::insideByIdentity (path, appDir_)) return fs::Status::fail ("assets_inside_app_folder", path);
    if (fs::insideByIdentity (path, dataDir_)) return fs::Status::fail ("assets_inside_data_root", path);
    if (fs::insideByIdentity (dataDir_, path)) return fs::Status::fail ("data_root_inside_assets", path);
    for (auto& r : reg_.roots()) if (r.kind == fs::RootKind::Assets) return fs::Status::fail ("assets_already_set", r.path);
    return addRoot (path, fs::RootKind::Assets, "assets");
}

std::vector<RootRow> AppModel::roots()
{
    std::vector<RootRow> out;
    std::set<std::string> removed;
    if (! closed_.load()) { std::vector<store::Row> rr; if (ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL", {}, rr).ok) for (auto& x : rr) removed.insert (std::get<std::string> (x[0])); }
    for (auto& r : reg_.roots()) out.push_back ({ r.id, r.path, kindName (r.kind), removed.count (r.id) ? "removed" : "ok" });
    for (auto& f : failed_) out.push_back (f);
    return out;
}

fs::Status AppModel::removeSource (const std::string& rootId)
{
    // L0c C3 (design D2 4.3): the owner stops using a source. METADATA ONLY: it is no longer indexed or listed in Discover
    // and its index rows (a cache) are dropped; its user data is KEPT (re-attachable by restoring the source). The root
    // stays registered and PROTECTED (nothing of the library is ever written inside it). No file is touched.
    if (closed_.load()) return fs::Status::fail ("closed");
    // B3-19: it holds the indexing slot, so no scan / describe starts meanwhile, and close() waits for it like for a scan
    // (B4-02: joinScan waits for the slot even when no scan thread exists)
    { bool idle = false; if (! scanRunning_.compare_exchange_strong (idle, true)) return fs::Status::fail ("busy", "indexing is running"); }
    struct Release { AppModel* m; ~Release() { { std::lock_guard<std::mutex> g (m->lifeMu_); m->scanRunning_.store (false); } m->lifeCv_.notify_all(); } } release { this };
    beginIndexing();                                            // the slot owner's Cancel / a quit stops it between batches
    return removeSourceImpl (rootId);
}

bool AppModel::startRemoveSource (const std::string& rootId, std::function<void (const fs::Status&)> onDone)
{   // B4-02: the shell's removal runs on the MODEL's thread (the scan thread), so close() joins it with its deadline
    if (closed_.load()) return false;
    { bool idle = false; if (! scanRunning_.compare_exchange_strong (idle, true)) return false; }
    if (scanThread_.joinable()) scanThread_.join();             // the previous scan / removal has released the slot
    beginIndexing();
    scanThread_ = std::thread ([this, rootId, onDone = std::move (onDone)]
    {
        const auto st = removeSourceImpl (rootId);
        if (! closed_.load() && onDone) onDone (st);
        { std::lock_guard<std::mutex> g (lifeMu_); scanRunning_.store (false); }
        lifeCv_.notify_all();
    });
    return true;
}

fs::Status AppModel::deleteRootQuarantine (const std::string& rootId)
{
    if (auto q = idx_.db().run ("DELETE FROM quarantine WHERE location LIKE ? ESCAPE '\\'", { [&] { std::string e; for (char c : rootId) { if (c == '%' || c == '_' || c == '\\') e += '\\'; e += c; } return e + ":%"; }() }); ! q.ok)
        return fs::Status::fail ("index", q.message);
    return {};
}

fs::Status AppModel::deleteRootRows (const std::string& rootId, bool& interrupted)
{
    // SLD-G2a-001: the index's automatic checkpoint is off while the batches run (no checkpoint inside a batch, so a stop
    // request is seen within one batch); instead the WAL is checkpointed BETWEEN batches whenever WAL+SHM reach the
    // bound (kRemovalWalBound, within L-P7's 25 % of the index), after a cancel check. If a checkpoint cannot bring it
    // back under the bound (a reader holds the WAL), the removal stops truthfully and is finished by the next indexing.
    interrupted = false; walStop_ = false;
    const auto prevAuto = idx_.db().scalarInt ("PRAGMA wal_autocheckpoint").value_or (1000);
    struct Restore { store::Db& d; std::int64_t v; ~Restore() { (void) d.exec ("PRAGMA wal_autocheckpoint = " + std::to_string (v)); (void) d.exec ("PRAGMA synchronous = FULL"); } } restore { idx_.db(), prevAuto };
    (void) idx_.db().exec ("PRAGMA wal_autocheckpoint = 0");
    // the removal's batches commit without their own sync (WAL, synchronous=NORMAL: still atomic); the bounded checkpoints
    // sync. A power loss can only bring back rows of a root the user data already marks removed - the next indexing
    // removes them again (B5-05). The index (a cache) only; restored to FULL afterwards.
    (void) idx_.db().exec ("PRAGMA synchronous = NORMAL");
    const auto idxBytes = [&] { std::error_code ec; const auto n = std::filesystem::file_size (std::filesystem::u8path (idx_.db().path()), ec); return ec ? (std::uint64_t) 0 : (std::uint64_t) n; }();
    // the bound: 32 MiB and 25 % of the index (L-P7); a floor of 1 MiB for indexes under 4 MiB (a commit has a fixed
    // cost of a few dozen pages: below that floor the batches would be one row each)
    const std::uint64_t bound = std::max<std::uint64_t> (kRemovalWalFloor, std::min<std::uint64_t> (kRemovalWalBound, idxBytes / 4));
    // batches are sized against a target below the bound: the SHM grows in 32 KiB steps and a batch's page count varies
    const double target = std::max (64.0 * 1024, 0.85 * (double) bound - 128.0 * 1024);
    auto peak = [&] (std::uint64_t v) { auto p = removalWalPeak_.load(); while (v > p && ! removalWalPeak_.compare_exchange_weak (p, v)) {} };
    auto stop = [&] { return closed_.load() || cancelRequested_.load() || quitting_.load(); };
    // G2S-01: the batch size adapts to the MEASURED WAL growth per row (rows with real keys cost far more than bare
    // ones), so that WAL + the next batch stays under the bound: the first batch is the minimum, later ones are sized from it
    constexpr std::int64_t kMinBatch = 20;                       // the per-row estimate comes from batches of >= 20 rows
    std::uint64_t unsynced = 0;
    std::int64_t batch = kMinBatch; double perRow = 0;          // the first batch is the minimum (unmeasured)
    for (int guard = 0; guard < 1000000; ++guard)
    {
        if (stop()) { interrupted = true; return {}; }
        auto wal = idx_.db().walShmBytes();
        if ((perRow > 0 && (double) wal + perRow * (double) batch > target) || (perRow == 0 && (double) wal > target))   // G2P-07: also before the first batch
        {   // the next batch would cross the bound: checkpoint first - bounded wait for readers, a few tries, cancellable
            bool ok = false;
            for (int t = 0; t < 4 && ! ok; ++t)
            {
                if (stop()) { interrupted = true; return {}; }
                (void) idx_.db().checkpointBounded (100);
                wal = idx_.db().walShmBytes();
                ok = (double) wal + perRow * (double) kMinBatch <= target;   // a minimum batch fits; sized below
            }
            if (! ok) { interrupted = true; walStop_ = true; return {}; }   // paused and reported; finished later
            batch = perRow > 0 ? std::max<std::int64_t> (kMinBatch, std::min<std::int64_t> (2000, (std::int64_t) (std::max (0.0, target - (double) wal) / perRow))) : kMinBatch;
        }
        const auto before = wal;
        std::int64_t changed = 0;
        {   // the statement and its changes() under the connection's ownership (no other thread's statement between)
            std::lock_guard<std::recursive_mutex> own (idx_.db().ownership());
            // G2P-01: at most ~4 MiB of WAL is left unsynced: then one batch commits with a full sync, so the sync a
            // checkpoint (or a quit) must do first stays small
            const bool fullSync = unsynced >= (4u << 20);
            if (fullSync) (void) idx_.db().exec ("PRAGMA synchronous = FULL");
            const auto d = idx_.db().run ("DELETE FROM files WHERE id IN (SELECT id FROM files WHERE root_id = ? LIMIT ?)", { rootId, batch });
            if (fullSync) (void) idx_.db().exec ("PRAGMA synchronous = NORMAL");
            if (! d.ok && d.code == 9 /* SQLITE_INTERRUPT */) { interrupted = true; return {}; }   // a quit: rolled back, resumed later
            if (! d.ok) return fs::Status::fail ("index", d.message);
            if (fullSync) unsynced = 0;
            changed = idx_.db().scalarInt ("SELECT changes()").value_or (batch);
        }
        const auto after = idx_.db().walShmBytes();
        peak (after);
        removalBatchRows_ = batch;
        if (after > before) unsynced += after - before; else unsynced = 0;   // a checkpoint (which syncs) restarted the WAL
        if (changed >= kMinBatch && after > before) perRow = std::max (perRow, (double) (after - before) / (double) changed);
        if (perRow > 0) batch = std::max<std::int64_t> (kMinBatch, std::min<std::int64_t> (2000, (std::int64_t) (std::max (0.0, target - (double) after) / perRow)));
        if (testRemovalPhase) testRemovalPhase ("batch");
        if (changed <= 0 || ! idx_.db().scalarInt ("SELECT 1 FROM files WHERE root_id = ? LIMIT 1", { rootId }))
        {
            if (stop()) interrupted = true;                       // G2P-03: an interrupted probe is not "complete"
            break;
        }
    }
    return {};
}

void AppModel::dropRootFromDuplicates (const std::string& rootId)
{   // B6-01 on Windows CI (B5_04): a FULL rebuild before the batches took seconds at 600k rows and could not be stopped by
    // close(); instead every existing group is re-checked without the removed roots, through the pcm index
    bool ok = false; const auto removed = removedRootsJson (&ok);
    if (! ok) return;
    // cost: one pcm-index probe per existing duplicate group (dup_pcm is small next to the files)
    (void) rootId;
    if (! idx_.db().run ("DELETE FROM dup_pcm WHERE (SELECT count(*) FROM files f WHERE f.pcm_id = dup_pcm.pcm_id AND f.state = 'present'"
                         " AND f.root_id NOT IN (SELECT value FROM json_each (?))) <= 1", { removed }).ok)
        (void) idx_.db().run ("INSERT OR REPLACE INTO meta (key, value) VALUES ('duplicates_stale', '1')", {});   // G2S-10: rebuilt later
}

store::DbResult AppModel::rebuildDuplicatesSafe()
{   // B7-01: duplicates are rebuilt only with a READ list of removed sources (after close, or if the user data cannot be
    // read, the previous groups stay - never rebuilt as if nothing were removed)
    // G2S-02: a full rebuild cannot be stopped - never started once a quit began; the index records that the groups
    // are stale and the next indexing run rebuilds them (a cache: nothing of the owner's is lost)
    if (quitting_.load())
    {
        (void) idx_.db().run ("INSERT OR REPLACE INTO meta (key, value) VALUES ('duplicates_stale', '1')", {});
        return { false, 0, "skipped: quitting (rebuilt at the next indexing)" };
    }
    bool ok = false; const auto removed = removedRootsJson (&ok);
    if (! ok) return { false, 0, "removed sources unreadable: duplicates not rebuilt" };
    auto r = idx_.rebuildDuplicates (removed);
    if (r.ok) (void) idx_.db().run ("DELETE FROM meta WHERE key = 'duplicates_stale'", {});
    return r;
}

std::string AppModel::removedRootsJson (bool* ok)
{   // the ids of removed sources as a JSON array (one bound parameter for json_each); *ok = false when it could not be
    // read (B6-05: a caller that caches its result must not treat that as "nothing removed")
    mj::Value a = mj::Value::array();
    std::vector<store::Row> rr;
    if (ok) *ok = true;
    if (closed_.load() || ! ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL", {}, rr).ok) { if (ok) *ok = false; return mj::write (a); }
    for (auto& x : rr) if (std::holds_alternative<std::string> (x[0])) a.a.push_back (mj::Value::string (std::get<std::string> (x[0])));
    return mj::write (a);
}

void AppModel::purgeRemovedLeftovers()
{   // B5-05: a removal cut short (quit, Cancel, a crash) leaves rows of a root marked removed; they are finished here,
    // on the indexing thread, before anything is scanned (cancellable like the scan itself)
    std::vector<store::Row> rr;
    purgePaused_ = false;
    if (! ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL AND kind = 'source'", {}, rr).ok) return;
    bool any = false;
    for (auto& x : rr)
    {
        const auto id = std::holds_alternative<std::string> (x[0]) ? std::get<std::string> (x[0]) : std::string();
        if (id.empty()) continue;
        (void) deleteRootQuarantine (id);                        // B6-01: never left behind
        if (! idx_.db().scalarInt ("SELECT 1 FROM files WHERE root_id = ? LIMIT 1", { id })) continue;
        bool interrupted = false; any = true;
        if (! deleteRootRows (id, interrupted).ok || interrupted) { purgePaused_ = true; break; }   // G2S-10: reported
    }
    if (any && ! purgePaused_) rebuildDuplicatesSafe();             // an interrupted purge never starts a full rebuild
    if (any) { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }
}

fs::Status AppModel::removeSourceImpl (const std::string& rootId)
{
    const auto r = reg_.find (rootId);
    if (! r || r->kind != fs::RootKind::Source) return fs::Status::fail ("not_a_source");
    if (applyStatus().running) return fs::Status::fail ("busy", "index changes are being applied - try again when they are done");   // B2-17
    if (auto u = ud_.db().run ("UPDATE roots SET removed_at = ? WHERE id = ? AND kind = 'source'", { (std::int64_t) std::time (nullptr), rootId }); ! u.ok) return fs::Status::fail ("user_data", u.message);
    // B2-17: the index rows (a cache) go in bounded transactions (N20 bounded saves), then the root's quarantine entries.
    // B5-04: a quit (close) or Cancel stops it between batches; the rest is hidden everywhere (the root is marked
    // removed) and is finished at the start of the next indexing run (B5-05, purgeRemovedLeftovers)
    { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }   // the root's audio leave the similarity index at once
    // B6-01: its quarantine entries and its share of the duplicate groups go FIRST, so even an interrupted removal leaves
    // nothing of it visible (Health, "Duplicates only")
    auto phase = [] (const char* p) { if (testRemovalPhase) testRemovalPhase (p); };
    phase ("marked");
    auto cutShort = [&]
    {   // a quit interrupted an index statement (the index is a cache; the root is already marked removed and hidden)
        fs::Status st; st.detail = "interrupted: the source is removed; the rest of its index rows are cleared at the next indexing";
        phase ("rows_interrupted");
        return st;
    };
    if (auto st = deleteRootQuarantine (rootId); ! st.ok) return (quitting_.load() || closed_.load()) ? cutShort() : st;
    phase ("quarantine");
    dropRootFromDuplicates (rootId);                              // bounded by the existing duplicate groups (not a full rebuild)
    phase ("duplicates");
    bool interrupted = false;
    const auto rowsSt = deleteRootRows (rootId, interrupted);   // bounded WAL, checkpoints between batches (SLD-G2a-001)
    phase (interrupted ? "rows_interrupted" : "rows");
    if (! rowsSt.ok) return rowsSt;
    if (interrupted)
    {
        fs::Status st;
        st.detail = walStop_ ? "paused: the index journal could not be checkpointed (it is in use); the source is removed and the rest of its index rows are cleared at the next indexing"
                             : "interrupted: the source is removed; the rest of its index rows are cleared at the next indexing";
        return st;
    }
    rebuildDuplicatesSafe();
    { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }
    return {};
}

fs::Status AppModel::restoreSource (const std::string& rootId)
{
    if (closed_.load()) return fs::Status::fail ("closed");
    if (auto u = ud_.db().run ("UPDATE roots SET removed_at = NULL WHERE id = ? AND kind = 'source'", { rootId }); ! u.ok) return fs::Status::fail ("user_data", u.message);
    // B6-04: rows an interrupted removal left are visible again until the next indexing reconciles them; every view agrees
    if (! scanRunning_.load()) rebuildDuplicatesSafe();
    { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }
    return {};                                                         // the next indexing reads it again
}

std::string AppModel::backup (std::string& error)
{
    if (closed_.load()) { error = "closed"; return {}; }

    char stamp[32]; const std::time_t t = std::time (nullptr); std::strftime (stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", std::gmtime (&t));
    std::string rel;
    if (auto r = ud_.writeBackup (*writer_, "data", stamp, rel); ! r.ok) { error = r.message; return {}; }
    if (std::string d; ! verifyBackup (rel, d)) { error = "backup_written_but_invalid: " + rel + ": " + d; return {}; }
    return rel;
}

namespace
{
bool readDataFile (const fsys::path& p, std::string& out, std::uint64_t cap)
{
    std::error_code ec; const auto n = fsys::file_size (p, ec);
    if (ec || n > cap) return false;
    std::ifstream in (p, std::ios::binary); out.resize ((size_t) n);
    return n == 0 || (bool) in.read (out.data(), (std::streamsize) n);
}
store::DbResult validateBackupText (const std::string& json)
{
    store::UserData probe;
    if (auto r = probe.openInMemory(); ! r.ok) return r;
    return probe.importJson (json, {}, true);
}
} // namespace

bool AppModel::verifyBackup (const std::string& rel, std::string& detail)
{
    if (closed_.load()) { detail = "closed"; return false; }
    if (rel.find ("..") != std::string::npos || rel.rfind ("backups/", 0) != 0) { detail = "not_a_backup_path"; return false; }
    std::string json;
    if (! readDataFile (fsys::u8path (dataDir_) / fsys::u8path (rel), json, store::RestoreLimits().maxBytes)) { detail = "unreadable_or_too_large"; return false; }
    const auto r = validateBackupText (json);
    detail = r.ok ? (r.message.empty() ? "valid" : "valid (" + r.message + ")") : r.message;
    return r.ok;
}

std::string AppModel::autoBackup (bool force, std::string& error)
{
    if (closed_.load()) { error = "closed"; return {}; }
    const auto changes = ud_.db().totalChanges();
    if (! force && changes == lastAutoChanges_) return {};
    std::string json;
    if (auto r = ud_.exportJson (json); ! r.ok) { error = r.message; return {}; }
    if (auto v = validateBackupText (json); ! v.ok) { error = "export_invalid_not_written: " + v.message; return {}; }
    std::int64_t slot = 0;
    { std::vector<store::Row> rows; if (ud_.db().query ("SELECT value FROM settings WHERE key = 'auto_backup_slot'", {}, rows).ok && ! rows.empty())
          if (auto* s = std::get_if<std::string> (&rows[0][0]))
          {   // B2-13: user data is restorable from an untrusted backup - only a plain number counts, reduced into 0..9
              char* end = nullptr; const long long v = std::strtoll (s->c_str(), &end, 10);
              if (end && *end == '\0' && ! s->empty()) slot = ((v % kAutoBackupSlots) + kAutoBackupSlots) % kAutoBackupSlots;
          } }
    const std::string rel = "backups/auto-" + std::to_string (slot) + ".json";
    if (auto w = ud_.writeValidatedSlot (*writer_, "data", rel, json); ! w.ok) { error = w.message; return {}; }
    if (auto u = ud_.db().run ("INSERT INTO settings (key, value) VALUES ('auto_backup_slot', ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value",
                               { std::to_string ((slot + 1) % kAutoBackupSlots) }); ! u.ok) { error = u.message; return {}; }
    lastAutoChanges_ = ud_.db().totalChanges();
    return rel;
}

std::vector<AppModel::BackupInfo> AppModel::listBackups()
{
    std::vector<BackupInfo> out;
    if (closed_.load()) return out;
    std::error_code ec;
    for (auto it = fsys::directory_iterator (fsys::u8path (dataDir_) / "backups", ec); ! ec && it != fsys::directory_iterator(); it.increment (ec))
    {
        if (! it->is_regular_file (ec) || it->path().extension() != ".json") continue;
        BackupInfo b; b.rel = "backups/" + [&] { const auto u = it->path().filename().u8string(); return std::string (u.begin(), u.end()); }();
        b.bytes = (std::int64_t) it->file_size (ec);
        b.modified = (std::int64_t) it->last_write_time (ec).time_since_epoch().count();
        b.automatic = b.rel.rfind ("backups/auto-", 0) == 0;
        out.push_back (b);
    }
    std::sort (out.begin(), out.end(), [] (const BackupInfo& a, const BackupInfo& b) { return a.modified > b.modified; });
    return out;
}

std::string AppModel::workerStatus()
{
    std::string err;
    auto lease = pool_->lease ("scan", err, 10000);   // a lease, so the worker can later make room for audition
    if (! lease) return "worker unavailable: " + err;
    auto* w = lease.get();
    mj::Value req = mj::Value::object(); req.set ("op", mj::Value::string ("selfcheck"));
    const auto r = w->call (req, 10000);
    if (r.kind != worker::CallResult::Ok) return std::string ("worker selfcheck failed: ") + worker::kindName (r.kind);
    const auto il = r.result.get ("integrity_rid").i;
    std::string s = "worker ok";
    if (il == 0x1000) s += ", Low integrity";
    else if (il >= 0) s += ", integrity " + std::to_string (il);
    if (r.result.get ("in_job").b) s += ", job memory limit " + std::to_string (r.result.get ("job_memory_limit").i >> 20) + " MB";
    return s;
}

// ------------------------------------------------------------------------------------------------- L0c C1 lifecycle
AppModel::~AppModel()
{
    // a destructor cannot abandon members: it waits as long as it takes (the shell calls close() with a deadline first)
    if (! close (10000)) close (-1);
}

bool AppModel::joinScan (int deadlineMs)
{
    {   // B4-02: the slot may be held without a scan thread (a removal on a caller's thread): wait for it too
        std::unique_lock<std::mutex> g (lifeMu_);
        if (deadlineMs < 0) lifeCv_.wait (g, [this] { return ! scanRunning_.load(); });
        else if (! lifeCv_.wait_for (g, std::chrono::milliseconds (deadlineMs), [this] { return ! scanRunning_.load(); })) return false;
    }
    if (scanThread_.joinable()) scanThread_.join();
    return true;
}

void AppModel::requestStop()
{   // SLD-G2a-001: the first step of a quit - every background activity is told to stop now, in parallel with the UI's
    // own teardown; nothing is closed yet
    quitting_.store (true);                                     // G2S-02: sticky - no unbounded step starts after this
    cancelScan();                                               // scan, describe/facts passes, source removal (slot owner)
    if (applier_) applier_->cancel();
    // the statement or checkpoint running on the INDEX writer now stops at its next step (Windows CI: one removal batch
    // or checkpoint could take seconds there); a cache - its transaction rolls back, the work resumes next session.
    // Never the user data.
    idx_.db().interrupt();
}

bool AppModel::close (int deadlineMs)
{
    // SLD-G2a-001: an end-to-end deadline. Every wait for background work is bounded by it; the index (a cache) closes
    // without a checkpoint, so no large WAL is paid at close. Releasing threads that have already stopped and closing the
    // stores cannot be interrupted (G2S-06): it is measured, and lastClose() says "closed, past the deadline" if it ran late.
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return (int) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count(); };
    auto left = [&] { if (deadlineMs < 0) return -1; return std::max (0, deadlineMs - elapsed()); };
    auto outcome = [&] (bool complete, const char* phase)
    {
        std::lock_guard<std::mutex> g (closeMu_);
        lastClose_.complete = complete; lastClose_.phase = phase; lastClose_.elapsedMs = elapsed(); lastClose_.deadlineMs = deadlineMs;
        return complete;
    };
    quitting_.store (true);
    closed_.store (true);
    requestStop();                                              // signalled at once (L-P12)
    if (! joinScan (left())) return outcome (false, "indexing / source removal still stopping");
    if (applier_)
    {   // the runner stops between batches; a batch stalled in storage keeps it - bounded by the deadline
        while (applier_->status().running)
        {
            if (deadlineMs >= 0 && left() == 0) return outcome (false, "background apply still stopping (storage)");
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        applier_->stop();                                       // joins the thread (it closes its own index connection)
        applier_.reset();
    }
    // nothing of this session runs any more: release in reverse dependency order
    auditioner_.reset();
    cache_.reset();
    pool_.reset();                                              // no caller is left, so no call can end as a crash
    discover_.setNoCheckpointOnClose();                         // SLD-G2a-001: the index is a cache - never checkpointed at close
    counter_.setNoCheckpointOnClose();
    idx_.db().setNoCheckpointOnClose();
    discover_.close();
    counter_.close();                                           // a count in flight saw closed_ and stopped (progress handler)
    idx_.db().close();
    ud_.db().close();                                           // user data: full durability rules (Db gate, intent) unchanged
    storeLock_.reset();
    writer_.reset();
    folderLock_.reset();                                        // WO-L-D15: the data-folder lock is released last
    const int took = elapsed();                                 // G2S-06: one reading for the result and its phase
    const bool late = deadlineMs >= 0 && took > deadlineMs;
    std::lock_guard<std::mutex> g (closeMu_);
    lastClose_.complete = ! late; lastClose_.phase = late ? "closed, past the deadline (storage)" : "closed"; lastClose_.elapsedMs = took; lastClose_.deadlineMs = deadlineMs;
    return ! late;
}

AppModel::CloseOutcome AppModel::lastClose() const { std::lock_guard<std::mutex> g (closeMu_); return lastClose_; }

bool AppModel::startScan (const std::vector<std::string>& rootIds, std::function<void (const scan::Progress&)> onProgress,
                          std::function<void (const std::string&)> onDone)
{
    if (closed_.load() || rootIds.empty()) return false;
    { bool idle = false; if (! scanRunning_.compare_exchange_strong (idle, true)) return false; }   // B3-19: one owner of the slot (scan or source removal)
    if (scanThread_.joinable()) scanThread_.join();             // the previous scan has ended (it released the slot)
    beginIndexing();
    scanThread_ = std::thread ([this, rootIds, onProgress = std::move (onProgress), onDone = std::move (onDone)]
    {
        std::string summary;
        purgeRemovedLeftovers();                                // B5-05: finishes a removal a quit cut short
        if (purgePaused_) summary += "removed sources: clearing their index rows paused (" + std::string (walStop_ ? "the index journal is in use" : "stopped") + "); continued at the next indexing  ";
        if (! closed_.load() && ! cancelRequested_.load() && idx_.db().scalarInt ("SELECT 1 FROM meta WHERE key = 'duplicates_stale'").value_or (0))
            (void) rebuildDuplicatesSafe();                     // G2S-02: groups a quit left stale
        for (auto& id : rootIds)
        {
            if (closed_.load()) break;
            const auto r = scanSource (id, onProgress);
            summary += id + ": " + (r.completed ? "complete" : r.cancelled ? "cancelled" : r.offline ? "offline" : "stopped " + r.error)
                     + " (" + std::to_string (r.identified) + " new, " + std::to_string (r.unchanged) + " unchanged, " + std::to_string (r.missing) + " missing, "
                     + std::to_string (r.unsupported + r.failed + r.quarantined) + " not playable)  ";
            if (r.cancelled) break;
        }
        if (! closed_.load() && ! cancelRequested_.load())
        {   // L0c C6: older container facts are upgraded in the background after indexing (bounded per run; resumable)
            const auto u = upgradeFactsImpl (5000, {});
            if (u.upgraded || u.remaining) summary += " facts upgraded: " + std::to_string (u.upgraded) + (u.remaining ? ", " + std::to_string (u.remaining) + " left" : std::string());
            if (! closed_.load() && ! cancelRequested_.load())
            {   // L0d D1: similarity descriptors for audio indexed without one (bounded per run; resumable)
                const auto d = describeImpl (5000, {});
                if (d.described || d.remaining) summary += " similarity: " + std::to_string (d.described) + " analysed" + (d.remaining ? ", " + std::to_string (d.remaining) + " left" : std::string());
            }
        }
        if (! closed_.load() && onDone) onDone (summary);
        { std::lock_guard<std::mutex> g (lifeMu_); scanRunning_.store (false); }
        lifeCv_.notify_all();
    });
    return true;
}

// ------------------------------------------------------------------------------------------------- L0c C6 facts upgrade
AppModel::FactsUpgradeReport AppModel::upgradeFacts (int maxItems, std::function<void (int, int)> onProgress)
{
    FactsUpgradeReport rep;
    if (closed_.load()) { rep.error = "closed"; return rep; }
    if (scanRunning_.load()) { rep.error = "busy: indexing is running (the upgrade follows it)"; return rep; }
    return upgradeFactsImpl (maxItems, std::move (onProgress));
}

AppModel::FactsUpgradeReport AppModel::upgradeFactsImpl (int maxItems, std::function<void (int, int)> onProgress)
{
    FactsUpgradeReport rep;
    const std::int64_t want = store::kFactsVersion;
    // B3-04 (same shape as describe): resume after the previous run's last content hash and wrap around, so content
    // that fails every time never blocks the rest
    const std::string sel = "SELECT f.content_hash, f.root_id, f.rel_path, f.fs_volume, f.fs_id_hi, f.fs_id_lo, f.size, f.mtime_ns, f.ctime_ns"
                            " FROM container_facts c JOIN files f ON f.content_hash = c.content_hash AND f.state = 'present' AND f.weak_id = 0"
                            " WHERE c.facts_version < ? AND f.root_id NOT IN (SELECT value FROM json_each (?))";   // B5-05
    bool removedOk = false; const auto removed = removedRootsJson (&removedOk);
    if (! removedOk) { rep.error = "user data: the removed sources could not be read"; return rep; }   // B6-05 / B7
    std::vector<store::Row> rows;
    std::string cursor; { std::lock_guard<std::mutex> g (cursorMu_); cursor = factsCursor_; }
    const auto limit = (std::int64_t) std::max (0, maxItems);
    if (auto q = discover_.query (sel + " AND c.content_hash > ? GROUP BY c.content_hash ORDER BY c.content_hash LIMIT ?", { want, removed, cursor, limit }, rows); ! q.ok)
    { rep.error = "index: " + q.message; return rep; }
    if ((std::int64_t) rows.size() < limit && ! cursor.empty())
    {
        std::vector<store::Row> more;
        if (auto q = discover_.query (sel + " AND c.content_hash <= ? GROUP BY c.content_hash ORDER BY c.content_hash LIMIT ?", { want, removed, cursor, limit - (std::int64_t) rows.size() }, more); ! q.ok)
        { rep.error = "index: " + q.message; return rep; }
        for (auto& m : more) rows.push_back (std::move (m));
    }
    auto i64 = [] (const store::Value& v) { return std::holds_alternative<std::int64_t> (v) ? std::get<std::int64_t> (v) : (std::int64_t) 0; };
    auto str = [] (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); };
    int done = 0;
    for (auto& r : rows)
    {
        if (closed_.load() || cancelRequested_.load()) { rep.cancelled = true; break; }
        const auto hash = str (r[0]), rootId = str (r[1]), rel = str (r[2]);
        { std::lock_guard<std::mutex> g (cursorMu_); factsCursor_ = hash; }
        const auto root = reg_.find (rootId);
        mj::Value req = mj::Value::object(); std::string err;
        if (! root || ! worker::sourceRef (reg_, root->path + "/" + rel, req, err)) { ++rep.failed; continue; }
        req.set ("op", mj::Value::string ("facts_upgrade"));
        auto lease = pool_->lease ("scan", err, 30000);
        if (! lease) { ++rep.failed; continue; }
        const auto res = lease.get()->call (req, 0);
        if (res.fatal()) { lease.retire(); ++rep.failed; continue; }
        if (res.kind != worker::CallResult::Ok) { ++rep.failed; continue; }
        auto facts = res.result;
        const auto fs = facts.get ("fs");
        const bool same = facts.get ("stable").b && fs.get ("volume").i == i64 (r[3]) && fs.get ("id_hi").i == i64 (r[4]) && fs.get ("id_lo").i == i64 (r[5])
                          && fs.get ("size").i == i64 (r[6]) && fs.get ("mtime_ns").i == i64 (r[7]) && fs.get ("ctime_ns").i == i64 (r[8]);   // B2-03: ChangeTime too
        if (! same) { ++rep.skippedChanged; continue; }                       // not the indexed file any more: the next scan
        for (auto it = facts.o.begin(); it != facts.o.end(); ) it = it->first == "fs" ? facts.o.erase (it) : it + 1;
        if (auto w = idx_.db().run ("UPDATE container_facts SET json = ?, facts_version = ? WHERE content_hash = ? AND facts_version < ?",
                                    { mj::write (facts), want, hash, want }); ! w.ok) { rep.error = "index: " + w.message; break; }
        ++rep.upgraded;
        if (onProgress) onProgress (++done, (int) rows.size());
    }
    rep.remaining = (int) discover_.scalarInt ("SELECT count(*) FROM container_facts WHERE facts_version < ?", { want }).value_or (0);
    return rep;
}

// ------------------------------------------------------------------------------------------------- L0b WP5 indexing
scan::ScanReport AppModel::scanSource (const std::string& rootId, std::function<void (const scan::Progress&)> onProgress)
{
    if (closed_.load() && ! scanRunning_.load()) { scan::ScanReport c; c.cancelled = true; return c; }
    if (ud_.db().scalarInt ("SELECT count(*) FROM roots WHERE id = ? AND removed_at IS NOT NULL", { rootId }).value_or (0))
    { scan::ScanReport c; c.error = "removed"; return c; }                 // L0c C3: a removed source is not indexed

    scan::WorkerIdentifier id (*pool_);
    scan::Scanner sc (idx_, reg_, id);
    if (onProgress) sc.onProgress = std::move (onProgress);
    { std::lock_guard<std::mutex> g (scanMu_); activeScan_ = &sc; }
    if (closed_.load()) sc.cancel();                            // L0c C1: a close that signalled before this registration
    scan::ScanOptions o;
    o.externalCancel = &cancelRequested_;
    if (cancelRequested_.load()) { scan::ScanReport c; c.cancelled = true; { std::lock_guard<std::mutex> g (scanMu_); activeScan_ = nullptr; } return c; }
    auto r = sc.scanRoot (rootId, o);
    { std::lock_guard<std::mutex> g (scanMu_); activeScan_ = nullptr; }
    // whatever the outcome (complete, cancelled, offline, stopped): Discover's same-audio set follows the index, and
    // the WAL is folded back (L-P7: WAL + temp stay small). N20 R3-11: bounded like the in-scan checkpoints - it waits
    // at most 1 s for active readers, then leaves the WAL for the next checkpoint (it never holds the caller for 5 s)
    if (auto d = rebuildDuplicatesSafe(); ! d.ok && r.error.empty()) r.error = "duplicates: " + d.message;
    // L0c C3: path labels of new or moved rows (a cache; bounded batches on this thread)
    for (int guard = 0; guard < 10000 && ! closed_.load() && ! quitting_.load() && relabel (5000) > 0; ++guard) {}
    { std::lock_guard<std::mutex> g (simMu_); simDirty_ = true; }        // L0d D1: the similarity view follows the index
    if (! quitting_.load()) idx_.db().checkpointBounded (1000);
    return r;
}

void AppModel::cancelScan()
{
    cancelRequested_.store (true);
    std::lock_guard<std::mutex> g (scanMu_);
    if (activeScan_) activeScan_->cancel();
}

void AppModel::requestApply() { if (applier_ && ! closed_.load()) applier_->request(); }
void AppModel::cancelApply() { if (applier_) applier_->cancel(); }
void AppModel::setApplyListener (std::function<void()> f) { applyListener_ = std::move (f); if (applier_) applier_->setOnChange (applyListener_); }
scan::ApplyRunner::Status AppModel::applyStatus() const { return applier_ ? applier_->status() : scan::ApplyRunner::Status {}; }
std::string AppModel::applyStatusText() const
{   // N20 R22-07: from the runner's own state only (atomics) - never waits for a batch holding the user data
    if (! applier_) return {};
    const auto s = applier_->status();
    const std::string phase = s.phase == 'R' ? " (replaced files)" : s.phase == 'A' ? " (ambiguous moves)" : s.phase == 'M' ? " (moves)" : "";
    if (s.running)
        return "Applying index changes" + phase + ": " + std::to_string (s.done) + " of " + std::to_string (s.total) + "; resumes automatically if interrupted (Pause stops it after the current batch)";
    if (! s.error.empty()) return "index changes not applied yet (retried after the next indexing): " + s.error;
    // N20 R22-01: a paused apply is never shown as finished
    if (s.paused)
        return "Index changes PAUSED: " + std::to_string (s.done) + " of " + std::to_string (s.total) + " applied" + phase
             + ". Not finished - they resume when you index again or restart the app; re-attach offers of that pass are on hold until then.";
    return {};
}

scan::FollowReport AppModel::applyIndexEvents()
{
    scan::FollowReport rep;
    if (auto r = scan::applyIndexEvents (ud_, idx_, rep); ! r.ok) rep.error = r.message;   // N20 R20-01: reported, retried next time
    return rep;
}

// ------------------------------------------------------------------------------------------------- L0b WP5 Discover
std::string AppModel::discoverWhere (const DiscoverFilter& f, std::vector<store::Value>& args, std::string* error)
{
    std::string w = "f.state = 'present' AND f.content_hash IS NOT NULL";
    // N20 R1-21: only sources that are online now (rows of offline roots are kept, but not offered as playable)
    {
        std::string in;
        std::set<std::string> removed;
        { std::vector<store::Row> rr; if (ud_.db().query ("SELECT id FROM roots WHERE removed_at IS NOT NULL", {}, rr).ok) for (auto& x : rr) removed.insert (std::get<std::string> (x[0])); }
        for (auto& r : reg_.roots()) if (r.kind == fs::RootKind::Source && ! removed.count (r.id)) { in += in.empty() ? "?" : ", ?"; args.push_back (r.id); }
        w += in.empty() ? " AND 0" : " AND f.root_id IN (" + in + ")";
    }
    std::string word;
    auto addWord = [&]
    {
        if (word.empty()) return;
        std::string esc; for (char c : word) { if (c == '%' || c == '_' || c == '\\') esc += '\\'; esc += c; }
        w += " AND f.rel_path LIKE ? ESCAPE '\\'"; args.push_back ("%" + esc + "%"); word.clear();
    };
    for (char c : f.text) { if (c == ' ' || c == '\t') addWord(); else word += c; }
    addWord();
    if (! f.format.empty()) { w += " AND f.format = ?"; args.push_back (f.format); }
    if (! f.rootId.empty()) { w += " AND f.root_id = ?"; args.push_back (f.rootId); }
    if (f.duplicatesOnly) w += " AND f.pcm_id IN (SELECT pcm_id FROM dup_pcm)";
    // measured flags only (exact facts): a fixed bit per flag, never caller text
    static const std::map<std::string, int> facts {
        { "digital_silence", store::kFactDigitalSilence }, { "identical_channels", store::kFactIdenticalChannels }, { "inverted_copy", store::kFactInvertedCopy },
        { "silent_channel", store::kFactSilentChannel }, { "flat_top", store::kFactFlatTop }, { "float", store::kFactFloat },
        { "grid_below_container", store::kFactGridBelowContainer } };
    if (! f.fact.empty())
    {
        const auto it = facts.find (f.fact);
        w += it == facts.end() ? std::string (" AND 0") : " AND (f.facts_flags & " + std::to_string (it->second) + ") != 0";
    }
    // L0c C3: the rule and the archive filter (two-phase: user-data terms become bound key sets)
    std::string e;
    const auto more = organiseWhere (f, args, e);
    if (! e.empty()) { if (error) *error = e; return "0"; }       // an invalid rule matches nothing and says why
    return w + more;
}

namespace
{
// the cache key of a count: the WHERE text and every bound value (two independent hashes)
std::pair<std::size_t, std::size_t> countKey (const std::string& w, const std::vector<store::Value>& args)
{
    std::string key = w;
    for (auto& a : args)
    {
        key += '\x1f';
        if (std::holds_alternative<std::int64_t> (a)) key += "i" + std::to_string (std::get<std::int64_t> (a));
        else if (std::holds_alternative<double> (a)) key += "d" + std::to_string (std::get<double> (a));
        else if (std::holds_alternative<std::string> (a)) key += "s" + std::get<std::string> (a);
        else key += "n";
    }
    return { std::hash<std::string>{} (key), std::hash<std::string>{} (std::to_string (key.size()) + "#" + key) };
}
} // namespace

std::function<void()> AppModel::testDuringCount;
std::function<void (const char*)> AppModel::testOpLog;
std::function<void (const char*)> AppModel::testStartPause;

AppModel::ExactCount AppModel::countExact (const DiscoverFilter& f, const std::atomic<bool>* cancel)
{
    ExactCount out;
    auto stopped = [&] { return closed_.load() || (cancel && cancel->load()); };
    if (stopped()) { out.state = ExactCount::Cancelled; return out; }
    // the revision BEFORE the key sets and the count: index commits by any other connection (data_version of THIS
    // connection) and every user-data change (its single connection: data_version + total_changes)
    auto revision = [&]
    {
        const auto iv = counter_.scalarInt ("PRAGMA data_version"), u1 = ud_.db().scalarInt ("PRAGMA data_version"), u2 = ud_.db().scalarInt ("SELECT total_changes()");
        return (iv && u1 && u2) ? std::array<std::int64_t, 3> { *iv, *u1, *u2 } : std::array<std::int64_t, 3> { -1, -1, -1 };
    };
    const auto before = revision();
    if (before[0] < 0) { out.error = closed_.load() ? "closed" : "revision unavailable"; out.state = closed_.load() ? ExactCount::Cancelled : ExactCount::Failed; return out; }
    std::vector<store::Value> args; std::string we;
    const auto w = discoverWhere (f, args, &we);
    if (! we.empty()) { out.error = we; return out; }
    const auto [h, h2] = countKey (w, args);
    {
        std::lock_guard<std::mutex> g (exactMu_);
        if (before != exactVer_) { exactCache_.clear(); exactVer_ = before; }
        else if (auto it = exactCache_.find (h); it != exactCache_.end() && it->second.first == h2) { out.state = ExactCount::Exact; out.n = it->second.second; out.cached = true; return out; }
    }
    std::vector<store::Row> rows;
    const auto r = counter_.queryInterruptible ("SELECT count(*) FROM files f WHERE " + w, args, rows, stopped);
    if (stopped()) { out.state = ExactCount::Cancelled; return out; }
    if (! r.ok || rows.empty() || ! std::holds_alternative<std::int64_t> (rows[0][0])) { out.error = r.ok ? "no result" : r.message; return out; }
    out.n = std::get<std::int64_t> (rows[0][0]);
    if (testDuringCount) testDuringCount();
    if (revision() != before) { out.state = ExactCount::Stale; return out; }   // the data changed while counting: not exact
    out.state = ExactCount::Exact;
    std::lock_guard<std::mutex> g (exactMu_);
    if (before == exactVer_) { if (exactCache_.size() >= 64) exactCache_.clear(); exactCache_[h] = { h2, out.n }; }
    return out;
}

std::int64_t AppModel::discoverCount (const DiscoverFilter& f, std::string* error)
{
    std::vector<store::Value> args; std::string we;
    const auto w = discoverWhere (f, args, &we);
    if (! we.empty()) { if (error) *error = we; return 0; }
    // L-P2: an exact count is computed once per filter and state of the data - paging the same view, or returning to
    // it, does not count again. Valid while the index (PRAGMA data_version on the read connection: commits by any other
    // connection) and the user data (data_version + total_changes, as for the key sets) are unchanged.
    std::string key = w;
    for (auto& a : args)
    {
        key += '\x1f';
        if (std::holds_alternative<std::int64_t> (a)) key += "i" + std::to_string (std::get<std::int64_t> (a));
        else if (std::holds_alternative<double> (a)) key += "d" + std::to_string (std::get<double> (a));
        else if (std::holds_alternative<std::string> (a)) key += "s" + std::get<std::string> (a);
        else key += "n";
    }
    const auto h = std::hash<std::string>{} (key);
    const auto h2 = std::hash<std::string>{} (std::to_string (key.size()) + "#" + key);   // second, independent check
    const auto iv = discover_.scalarInt ("PRAGMA data_version"), u1 = ud_.db().scalarInt ("PRAGMA data_version"), u2 = ud_.db().scalarInt ("SELECT total_changes()");
    const bool versioned = iv && u1 && u2;
    const std::array<std::int64_t, 3> ver { iv.value_or (-1), u1.value_or (-1), u2.value_or (-1) };
    if (versioned)
    {
        std::lock_guard<std::mutex> g (countMu_);
        if (ver != countVer_) { countCache_.clear(); countVer_ = ver; }
        else if (auto it = countCache_.find (h); it != countCache_.end() && it->second.first == h2) return it->second.second;
    }
    std::vector<store::Row> rows;
    const auto r = discover_.query ("SELECT count(*) FROM files f WHERE " + w, args, rows);
    if (! r.ok || rows.empty()) { if (error) *error = r.message; return 0; }
    const auto n = std::get<std::int64_t> (rows[0][0]);
    if (versioned)
    {
        std::lock_guard<std::mutex> g (countMu_);
        if (ver == countVer_) { if (countCache_.size() >= 64) countCache_.clear(); countCache_[h] = { h2, n }; }
    }
    return n;
}

std::vector<AppModel::DiscoverRow> AppModel::discoverPage (const DiscoverFilter& f, std::int64_t offset, int limit, std::string* error)
{
    std::vector<DiscoverRow> out;
    if (offset < 0 || limit < 1 || limit > 1000) { if (error) *error = "bad_page"; return out; }
    std::vector<store::Value> args; std::string we;
    const auto w = discoverWhere (f, args, &we);
    if (! we.empty()) { if (error) *error = we; return out; }
    args.push_back ((std::int64_t) limit); args.push_back (offset);
    std::vector<store::Row> rows;
    const auto r = discover_.query ("SELECT f.id, f.root_id, f.rel_path, f.format, f.content_hash, f.pcm_id, f.size,"
                                    " (SELECT count(*) FROM files d WHERE d.pcm_id = f.pcm_id AND d.state = 'present')"
                                    " FROM files f WHERE " + w
                                    + " ORDER BY f.root_id, f.rel_path LIMIT ? OFFSET ?", args, rows);
    if (! r.ok) { if (error) *error = r.message; return out; }
    auto str = [] (const store::Value& v) { return std::holds_alternative<std::string> (v) ? std::get<std::string> (v) : std::string(); };
    for (auto& x : rows)
    {
        DiscoverRow d; d.id = std::get<std::int64_t> (x[0]); d.rootId = str (x[1]); d.rel = str (x[2]); d.format = str (x[3]);
        d.contentHash = str (x[4]); d.pcmId = str (x[5]); d.size = std::get<std::int64_t> (x[6]);
        d.sameAudio = d.pcmId.empty() ? 0 : std::get<std::int64_t> (x[7]) - 1;
        out.push_back (std::move (d));
    }
    return out;
}

bool AppModel::auditionItem (std::int64_t fileRowId, audition::Item& it, std::string& error)
{
    if (closed_.load()) { error = "closed"; return false; }

    std::vector<store::Row> rows;
    if (auto r = discover_.query ("SELECT root_id, rel_path, content_hash, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns FROM files WHERE id = ? AND state = 'present'",
                                  { fileRowId }, rows); ! r.ok || rows.size() != 1)
    { error = "not_indexed"; return false; }
    auto& x = rows[0];
    it.rootId = std::get<std::string> (x[0]); it.rel = std::get<std::string> (x[1]);
    it.contentHash = std::holds_alternative<std::string> (x[2]) ? std::get<std::string> (x[2]) : std::string();
    it.fileId = { (std::uint64_t) std::get<std::int64_t> (x[3]), (std::uint64_t) std::get<std::int64_t> (x[4]), (std::uint64_t) std::get<std::int64_t> (x[5]) };
    it.size = (std::uint64_t) std::get<std::int64_t> (x[6]); it.mtimeNs = std::get<std::int64_t> (x[7]);
    const auto root = reg_.find (it.rootId);
    if (! root) { error = "root_offline"; return false; }
    {   // N20 R2-14: a source unplugged during the session is reported offline, not as a failed decode
        const auto st = plat::statNoFollow (root->path);
        if (! st.ok || fs::FileIdentity { st.volume, st.idHigh, st.idLow } != root->identity) { error = "root_offline"; return false; }
    }
    it.rootPath = root->path; it.rootIdentity = root->identity;
    if (it.contentHash.empty()) { error = "no_content_identity"; return false; }
    return true;
}

// ------------------------------------------------------------------------------------------------ N19 §6 C
namespace
{
// N20 R1-09: one spelling per location - '/' separators, no "./", no empty components or trailing '/'; on Windows the
// comparison is case-insensitive (NTFS default) through a lowered key
std::string normRel (const std::string& rel)
{
    std::string out, comp;
    bool bad = false;
    auto flush = [&]
    {
#ifdef _WIN32
        while (! comp.empty() && (comp.back() == '.' || comp.back() == ' ') && comp != "." && comp != "..") comp.pop_back();   // NTFS drops them
#endif
        if (comp == "..") bad = true;                                        // N20 R2-16: never resolved, refused
        else if (! comp.empty() && comp != ".") out += (out.empty() ? "" : "/") + comp;
        comp.clear();
    };
    for (char c : rel) { if (c == '/' || c == '\\') flush(); else comp += c; }
    flush();
    return bad ? std::string() : out;
}
std::string relKey (const std::string& rel)
{
    auto k = normRel (rel);
#ifdef _WIN32
    for (auto& c : k) c = (char) std::tolower ((unsigned char) c);
#endif
    return k;
}
} // namespace

fs::Status AppModel::recordFailedPublication (const std::string& rootId, const std::string& rel, const std::string& reason)
{
    const auto root = reg_.find (rootId);
    if (! root || ! fs::isWritable (root->kind)) return fs::Status::fail ("not_a_writable_root", rootId);
    if (normRel (rel).empty()) return fs::Status::fail ("bad_path", rel);
    const auto abs = s8 (p8 (root->path) / p8 (normRel (rel)));
    const auto r = ud_.db().run ("INSERT INTO invalid_publications (root_id, rel, abs_path, reason, at) VALUES (?, ?, ?, ?, ?)",
                                 { rootId, relKey (rel), abs, reason, (std::int64_t) std::time (nullptr) });
    return r.ok ? fs::Status::good() : fs::Status::fail ("not_recorded", r.message);
}

AppModel::PublicationStatus AppModel::publicationStatus (const std::string& rootId, const std::string& rel)
{
    PublicationStatus st;
    const auto k = relKey (rel);
    if (k.empty()) { st.invalid = true; st.reason = "unresolvable path (not used as an export)"; return st; }   // N20 R2-16
    std::vector<store::Row> rows;
    // the path itself or anything inside a recorded folder (keys are normalised the same way)
    ud_.db().query ("SELECT abs_path, reason FROM invalid_publications WHERE root_id = ? AND (rel = ? OR substr (?, 1, length (rel) + 1) = rel || '/') ORDER BY id DESC LIMIT 1",
                    { rootId, k, k }, rows);
    if (! rows.empty()) { st.invalid = true; st.absPath = std::get<std::string> (rows[0][0]); st.reason = std::get<std::string> (rows[0][1]); }
    return st;
}
} // namespace sld::app
