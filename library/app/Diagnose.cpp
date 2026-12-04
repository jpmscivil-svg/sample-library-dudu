#include "Diagnose.h"
#include "SavedRoots.h"
#include "fs/SafeWriter.h"
#include "store/Db.h"
#include "store/Stores.h"
#include "util/MiniJson.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#endif

namespace fsys = std::filesystem;
namespace sld::app
{
namespace
{
fsys::path p8 (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
mj::Value str (const std::string& s) { return mj::Value::string (s); }
struct SavedRoot;
std::vector<SavedRoot> savedRoots (const std::string& json, bool* ok);
std::vector<std::string> savedRootPaths (const std::string& json);
std::string verifyBackup (const std::string& json, const std::vector<std::string>& roots);
std::int64_t sizeOr (const fsys::path& p, std::int64_t none = -1) { std::error_code ec; const auto n = fsys::file_size (p, ec); return ec ? none : (std::int64_t) n; }
bool readSmall (const fsys::path& p, std::string& out, std::uint64_t cap)
{
    std::error_code ec; const auto n = fsys::file_size (p, ec);
    if (ec || n > cap) return false;
    // N20 R7-05: read into a buffer of exactly the file's size (growing by doubling peaked at twice the size)
    std::ifstream in (p, std::ios::binary);
    out.clear(); out.resize ((size_t) n);
    if (n > 0 && ! in.read (out.data(), (std::streamsize) n)) { out.clear(); return false; }
    return in.peek() == std::char_traits<char>::eof();                // nothing beyond the size seen
}
// a running session holds the store without read sharing (Windows): that is "in use", not damage
bool inUseByAnotherOpen (const fsys::path& p)
{
#ifdef _WIN32
    HANDLE h = CreateFileW (p.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION || GetLastError() == ERROR_LOCK_VIOLATION;
    CloseHandle (h);
#else
    (void) p;
#endif
    return false;
}
std::string header (const fsys::path& p)
{
    std::ifstream in (p, std::ios::binary); char h[100] {}; in.read (h, 100);
    const auto got = in.gcount();
    if (got == 0) return "empty";
    if (got < 100 || std::string (h, 16) != std::string ("SQLite format 3\0", 16)) return "not_sqlite";
    return (h[18] == 2 && h[19] == 2) ? "sqlite_wal" : "sqlite_rollback_journal";
}

// one store, read only: file states, then the bootstrap snapshot (memory copy; nothing written)
mj::Value store (fs::RootRegistry& reg, const fsys::path& dir, const std::string& name, bool& ok, std::vector<std::string>& advice,
                std::vector<store::Row>* savedRootRows = nullptr, bool* savedRootsRead = nullptr, std::string* boundsExceeded = nullptr)
{
    mj::Value s = mj::Value::object();
    const auto main = dir / name;
    const auto sz = sizeOr (main), wal = sizeOr (dir / (name + "-wal")), jr = sizeOr (dir / (name + "-journal"));
    s.set ("file_bytes", mj::Value::integer (sz)); s.set ("wal_bytes", mj::Value::integer (wal)); s.set ("journal_bytes", mj::Value::integer (jr));
    // N20 R19-05: an ABSENT index (never created yet, e.g. after a refused first start) is created at the next start and
    // filled by indexing - not a problem to report; an absent user-data store still is
    if (sz < 0 && name == "index.sqlite" && wal < 0 && jr < 0)
    {
        s.set ("state", str ("absent_created_at_start"));
        advice.push_back ("Note: the index does not exist yet; the app creates it at the next start and indexing fills it.");
        return s;
    }
    if (sz < 0) { s.set ("state", str ("missing")); ok = false; return s; }
    if (inUseByAnotherOpen (main)) { s.set ("state", str ("in_use")); ok = false; return s; }
    const auto h = header (main);
    s.set ("header", str (h));
    if (h != "sqlite_wal") { s.set ("state", str (h == "empty" ? "zero_bytes" : h)); ok = false; return s; }
    if (jr > 0) { s.set ("state", str ("rollback_journal_present")); ok = false; return s; }
    store::Db db; std::string walInfo;
    store::Db::Fingerprint fpSnap, fpBefore;                    // N20 R26-05: re-checked when the check is done
    (void) store::Db::fingerprint (reg, "data", name, fpBefore);   // N20 R27-01: compared on any refusal
    auto r = db.openSnapshot (reg, "data", name, &walInfo, (store::Db::testDiagnoseBudget ? store::Db::testDiagnoseBudget : store::Db::kBootstrapBudget), &fpSnap);
    // N20: a store held by a running session (Windows: the session's handles refuse the snapshot read) is IN USE, not
    // unreadable - seen on Windows CI as "unreadable / store_in_use" (TMUT.F)
    if (! r.ok && r.message == "store_in_use") { s.set ("wal_info", str (walInfo)); s.set ("state", str ("in_use")); ok = false; return s; }
    // N20 bounded saves (design v2 4.4): the index has no commit-intent record (a rebuildable cache that SQLite's own
    // recovery repairs at the next start: an unfinished write is dropped there). N20 R21-04/R23-01/R24: only a tail of
    // UNCOMMITTED frames counts as an unfinished write; then (R24-04) the committed part is read exactly as SQLite's
    // recovery will, and checked like any other store - "interrupted_write" only if that check passes (fail closed)
    bool tailIgnored = false; std::string tailDetail;
    if (! r.ok && name == "index.sqlite" && r.message.rfind ("wal_unverifiable", 0) == 0 && r.message.find ("[tail: uncommitted frames only]") != std::string::npos)
    {
        tailDetail = r.message;
        db.close();
        r = db.openSnapshot (reg, "data", name, &walInfo, (store::Db::testDiagnoseBudget ? store::Db::testDiagnoseBudget : store::Db::kBootstrapBudget), &fpSnap, true);
        tailIgnored = r.ok;
    }
    s.set ("wal_info", str (walInfo));
    if (! r.ok)
    {   // N20 R27-01: a refusal while the files changed (a running session saving: store_changed_during_snapshot, a short
        // read, a read check that failed) is "changed during the check", not damage
        store::Db::Fingerprint now;
        if (! store::Db::fingerprint (reg, "data", name, now).ok || ! (now == fpBefore) || r.message.rfind ("store_changed_during_snapshot", 0) == 0)
        { s.set ("state", str ("changed_during_check")); s.set ("detail", str (r.message)); ok = false; return s; }
        s.set ("state", str ("unreadable")); s.set ("detail", str (r.message)); ok = false; return s;
    }
    if (! tailIgnored && walInfo.find ("interrupted") != std::string::npos)
        advice.push_back ("Note: a save of " + name + " was interrupted; it was never completed and is ignored (every completed save is intact).");
    std::vector<store::Row> rows;
    db.query ("PRAGMA quick_check", {}, rows);
    const std::string qc = ! rows.empty() && std::holds_alternative<std::string> (rows[0][0]) ? std::get<std::string> (rows[0][0]) : "unknown";
    s.set ("quick_check", str (qc));
    if (qc != "ok") ok = false;
    s.set ("schema_version", mj::Value::integer (db.scalarInt ("PRAGMA user_version").value_or (-1)));
    if (name == "userdata.sqlite")
    {
        std::vector<store::Row> roots; mj::Value ra = mj::Value::array();
        db.query ("SELECT id, kind, path FROM roots ORDER BY id LIMIT 200", {}, roots);
        for (auto& x : roots)
        {
            mj::Value o = mj::Value::object();
            for (int i = 0; i < 3; ++i) o.set (i == 0 ? "id" : i == 1 ? "kind" : "path", str (std::holds_alternative<std::string> (x[(size_t) i]) ? std::get<std::string> (x[(size_t) i]) : std::string ("?")));
            ra.a.push_back (o);
        }
        s.set ("roots", ra);
        if (savedRootRows)
        {   // N20 R14-03: the full saved root records (as AppModel::open reads them), for the start-up replay below
            std::vector<store::Row> cols;
            db.query ("SELECT name FROM pragma_table_info('roots')", {}, cols);
            bool hasId = false; for (auto& c : cols) hasId |= ! c.empty() && std::holds_alternative<std::string> (c[0]) && std::get<std::string> (c[0]) == "fs_volume";
            // N20 R16-04: open()'s bootstrap bounds are measured FIRST (as open() does, in SQL); records beyond them are
            // not read - the replay below is then given the measured figures, so it refuses exactly as a start would
            std::vector<store::Row> sz;
            const std::string idCols = hasId ? " + coalesce(length(CAST(fs_volume AS BLOB)), 0) + coalesce(length(CAST(fs_id_hi AS BLOB)), 0) + coalesce(length(CAST(fs_id_lo AS BLOB)), 0)" : "";
            const auto qs = db.query ("SELECT count(*), coalesce(sum(coalesce(length(CAST(id AS BLOB)), 0) + coalesce(length(CAST(path AS BLOB)), 0) + coalesce(length(CAST(kind AS BLOB)), 0)" + idCols + "), 0),"
                                      " coalesce(max(length(CAST(path AS BLOB))), 0) FROM roots", {}, sz);
            auto num = [&] (size_t i) { return sz.size() == 1 && sz[0].size() == 3 && std::holds_alternative<std::int64_t> (sz[0][i]) ? std::get<std::int64_t> (sz[0][i]) : -1; };
            if (qs.ok && num (0) >= 0 && (num (0) > 100000 || num (1) > (4ll << 20) || num (2) > (128ll << 10)))
            {
                savedRootRows->clear();
                if (savedRootsRead) *savedRootsRead = true;
                if (boundsExceeded) *boundsExceeded = "saved roots unreadable: saved_roots_exceed_bootstrap_limit (" + std::to_string (num (0)) + " roots, " + std::to_string (num (1)) + " bytes; refusing to start without their protection)";
            }
            else
            {
                const auto q = db.query (hasId ? "SELECT id, path, kind, fs_volume, fs_id_hi, fs_id_lo FROM roots ORDER BY added_at"
                                               : "SELECT id, path, kind, NULL, NULL, NULL FROM roots ORDER BY added_at", {}, *savedRootRows);
                if (savedRootsRead) *savedRootsRead = qs.ok && q.ok;
            }
        }
        {   // N19 C / N20 R1-09: failed publications retained at export names, with their paths (never valid exports)
            std::vector<store::Row> ip; mj::Value ia = mj::Value::array();
            db.query ("SELECT abs_path, reason FROM invalid_publications ORDER BY id DESC LIMIT 50", {}, ip);
            for (auto& x : ip) { mj::Value o = mj::Value::object(); o.set ("path", str (std::get<std::string> (x[0]))); o.set ("reason", str (std::get<std::string> (x[1]))); o.set ("valid_export", mj::Value::boolean (false)); ia.a.push_back (o); }
            s.set ("invalid_publications", ia);
        }
        s.set ("reattach_offers", mj::Value::integer (db.scalarInt ("SELECT count(*) FROM reattach_offers").value_or (-1)));
        {   // N20 bounded saves (design v2 4.5): index changes being applied when the app stopped resume at the next start
            std::vector<store::Row> pr;
            db.query ("SELECT value FROM settings WHERE key = 'index_events_progress'", {}, pr);
            if (! pr.empty() && std::holds_alternative<std::string> (pr[0][0]))
            {
                s.set ("index_changes_in_progress", str (std::get<std::string> (pr[0][0])));
                advice.push_back ("Note: applying index changes (moves, replacements) was interrupted; it resumes automatically at the next start. Re-attach offers of that indexing pass are on hold until then.");
            }
        }
    }
    else s.set ("indexed_files", mj::Value::integer (db.scalarInt ("SELECT count(*) FROM files WHERE state = 'present'").value_or (-1)));
    s.set ("state", str (qc == "ok" ? (tailIgnored ? "interrupted_write" : "ok") : "integrity_problem"));
    {   // N20 R26-05: a streamed snapshot reads its files while it is checked - they must still be the files it verified
        store::Db::Fingerprint now;
        if (! store::Db::fingerprint (reg, "data", name, now).ok || ! (now == fpSnap))
        {
            s.set ("state", str ("changed_during_check")); ok = false;
            advice.push_back ("The file " + name + " changed while it was being checked (is the app running?). Nothing was changed by this check - close the app and run it again.");
        }
    }
    if (tailIgnored)
    {
        s.set ("detail", str (tailDetail));
        if (qc == "ok")
            advice.push_back ("Note: the index ends with an unfinished write (most likely a save interrupted by a crash or power cut). The app's start-up drops it; the next indexing pass checks the sources again. Everything the index had committed before it was checked and is consistent. The index is a rebuildable cache - your tags, favourites, ratings and collections are kept in the user data, which is checked separately.");
    }
    return s;
}
} // namespace

Diagnosis diagnose (const std::string& dataDir, int verifyBackups)
{
    // N20 R15-02: a data folder REPLACED BY A LINK (moved, junction left behind): the app refuses it, so it is never
    // "healthy"; the stores are read (read-only) where the link leads, and the lossless way out is named
    if (std::string target; fs::linkTarget (dataDir, target))
    {
        const std::string first = target.empty()
            ? "The data folder is a link (or junction) whose folder is not reachable now. Nothing was changed. Reconnect that folder, then start the app with --data \"<that folder>\"."
            : "The data folder is a link (or junction); the app does not open a data folder through a link. Nothing is lost: start the app with --data \""
              + target + "\" (the folder it leads to). The checks below are of that folder.";
        Diagnosis t;
        std::string again;   // (a link to a link is not followed further)
        if (! target.empty() && ! fs::linkTarget (target, again)) t = diagnose (target, verifyBackups);
        t.healthy = false;
        for (auto& a : t.advice) if (a == "Both stores are readable and consistent. Nothing needs to be done.") a = "Both stores are readable and consistent; nothing needs restoring.";
        t.advice.insert (t.advice.begin(), first);
        mj::Value rep; std::string pe;
        if (t.json.empty() || ! mj::parse (t.json, rep, pe) || rep.type != mj::Type::Object) { rep = mj::Value::object(); rep.set ("format", str ("sld-diagnosis-1")); rep.set ("read_only", mj::Value::boolean (true)); }
        rep.set ("data_folder", str (dataDir));
        rep.set ("data_folder_is_link_to", str (target));
        if (rep.get ("state").type != mj::Type::String || rep.get ("state").s == "healthy") rep.set ("state", str (target.empty() ? "data_folder_link_unreachable" : "stores_intact_data_folder_is_a_link"));
        mj::Value adv = mj::Value::array(); for (auto& a : t.advice) adv.a.push_back (str (a));
        rep.set ("advice", adv);
        t.json = mj::write (rep);
        return t;
    }
    Diagnosis d;
    mj::Value rep = mj::Value::object();
    rep.set ("format", str ("sld-diagnosis-1"));
    rep.set ("data_folder", str (dataDir));
    rep.set ("read_only", mj::Value::boolean (true));
    const auto dir = p8 (dataDir);
    std::error_code ec;
    if (! fsys::is_directory (dir, ec))
    {
        rep.set ("state", str ("no_data_folder"));
        d.advice.push_back ("The data folder does not exist. Starting the app with this folder creates a new, empty library.");
        d.json = mj::write (rep); return d;
    }
    // top level (bounded) and leftovers - listed, never touched
    mj::Value top = mj::Value::array(), left = mj::Value::array(); int n = 0;
    for (auto& e : fsys::directory_iterator (dir, ec))
    {
        if (++n > 200) break;
        const auto name = s8 (e.path().filename());
        mj::Value o = mj::Value::object(); o.set ("name", str (name)); o.set ("dir", mj::Value::boolean (e.is_directory (ec))); o.set ("bytes", mj::Value::integer (e.is_directory (ec) ? 0 : sizeOr (e.path(), 0)));
        top.a.push_back (o);
        if (name == "scratch" || name == "selftest" || name.rfind (".sld-", 0) == 0 || name.find ("staging") != std::string::npos) left.a.push_back (str (name));
    }
    rep.set ("entries", top); rep.set ("leftovers_kept", left);
    fs::RootRegistry reg;
    auto a = reg.add ("data", dataDir, fs::RootKind::Data);
    bool locationNotProvable = false;   // N20 R12-03: then never "healthy", whatever the stores say
    if (! a.ok && a.error == "location_not_provable")
    {   // N20 R10-07: the diagnostic only READS - it still reports the stores and backups of a folder the app will no
        // longer open, so the owner gets the restore advice (registered read-only)
        fs::RootRegistry ro;
        if (auto b = ro.add ("data", dataDir, fs::RootKind::Source); b.ok)
        {
            reg = std::move (ro); a = b; locationNotProvable = true;
            rep.set ("data_folder_location", str ("not provable (the app will not open it here): " + dataDir));
            // N20 R11-01: the lossless way out is a COPY of the folder (no restore - that would drop the changes since the backup)
            d.advice.push_back ("The app will not open this data folder at its current location (it cannot prove the location lies outside your sample folders). "
                                "With the app closed, copy the whole data folder to a folder on an ordinary local disk and start the app with --data \"<that folder>\" - "
                                "nothing is lost. Restore a backup only if the checks below report damage.");
        }
    }
    // N20 R13-02: the same volume check as AppModel::open (registration skips it for a data root): on a volume the app
    // refuses (exFAT/FAT, network, cloud folder...) the stores are still read, the verdict is never "healthy", and the
    // lossless way out is the copy
    bool volumeRefused = false;
    if (a.ok && ! locationNotProvable)
        if (auto v = fs::checkWritableVolume (dataDir); ! v.ok)
        {
            volumeRefused = true;
            rep.set ("data_folder_location", str ("volume not supported (the app will not open it here): " + v.error + " " + v.detail));
            d.advice.push_back ("The app will not open this data folder on its current drive (" + v.error + "). With the app closed, copy the whole data folder to a "
                                "folder on an ordinary local disk and start the app with --data \"<that folder>\" - nothing is lost. Restore a backup only if the checks below report damage.");
        }
    if (! a.ok)
    {
        rep.set ("state", str ("data_folder_not_usable")); rep.set ("detail", str (a.error + " " + a.detail));
        d.advice.push_back ("The data folder cannot be used as it is (" + a.error + "). Nothing was changed.");
        d.json = mj::write (rep); return d;
    }
    bool okU = true, okI = true;
    std::vector<store::Row> savedRows; bool savedRead = false; std::string boundsExceeded;
    rep.set ("userdata", store (reg, dir, "userdata.sqlite", okU, d.advice, &savedRows, &savedRead, &boundsExceeded));
    rep.set ("index", store (reg, dir, "index.sqlite", okI, d.advice));
    // N20 R27-01: a store that changed while it was checked (a running session saving) is in use - never damage
    auto busy = [&] (const char* k) { const auto& st = rep.get (k).get ("state").s; return st == "in_use" || st == "changed_during_check"; };
    d.inUse = busy ("userdata") || busy ("index");
    if (d.inUse)
    {
        rep.set ("state", str ("in_use_by_a_running_session"));
        d.advice.push_back ("The library is open in a running Sample Library Dudu. Close it, then run this check again. Nothing was changed.");
        mj::Value adv = mj::Value::array(); for (auto& a : d.advice) adv.a.push_back (str (a));
        rep.set ("advice", adv);
        d.json = mj::write (rep);
        return d;
    }
    // backups, newest first; the newest few are verified by a restore into a throw-away folder outside the data folder
    std::vector<fsys::path> backups;
    for (auto& e : fsys::directory_iterator (dir / "backups", ec)) if (e.path().extension() == ".json") backups.push_back (e.path());
    std::sort (backups.begin(), backups.end(), [] (const fsys::path& a, const fsys::path& b) { return a.filename() > b.filename(); });
    mj::Value ba = mj::Value::array(); std::string goodBackup, newerUnverified, nextGood;
    for (size_t i = 0; i < backups.size() && i < 50; ++i)
    {
        mj::Value o = mj::Value::object(); o.set ("file", str (s8 (backups[i]))); o.set ("bytes", mj::Value::integer (sizeOr (backups[i])));
        if ((int) i < verifyBackups)
        {
            // N20 R7-05/06/07: verification is streamed and writes nothing (about 1x the backup's size in memory), so the
            // diagnostic checks every backup the restore can read (RestoreLimits.maxBytes); a larger one is reported as
            // too large to restore by this version - and is never named in the advice.
            const std::int64_t limit = (std::int64_t) store::RestoreLimits().maxBytes;
            std::string json, verdict = "unreadable";
            const auto bytes = sizeOr (backups[i]);
            if (bytes > limit) verdict = "too_large_to_restore: " + std::to_string (bytes >> 20) + " MiB is above the restore limit of " + std::to_string (limit >> 20) + " MiB";
            else if (readSmall (backups[i], json, (std::uint64_t) limit)) verdict = verifyBackup (json, {});
            // N20 R10: the verdict stays exactly "verified"; a limit of the check is stated beside it
            if (const auto par = verdict.find (" ("); verdict.rfind ("verified", 0) == 0 && par != std::string::npos)
            { o.set ("restore_check", str ("verified")); o.set ("restore_check_note", str (verdict.substr (par + 2, verdict.size() - par - 3))); }
            else o.set ("restore_check", str (verdict));
            const bool verified = verdict.rfind ("verified", 0) == 0;
            if (verified && ! goodBackup.empty() && nextGood.empty()) nextGood = s8 (backups[i]);   // N20 R10-06
            if (verified && goodBackup.empty()) goodBackup = s8 (backups[i]);
            // N20 R6-04/R7-07: a NEWER backup that cannot be restored by this version is named as such, not passed over
            if (verdict.rfind ("too_large_to_restore", 0) == 0 && goodBackup.empty() && newerUnverified.empty()) newerUnverified = s8 (backups[i]);
        }
        ba.a.push_back (o);
    }
    rep.set ("backups", ba);
    // N20 R9-07: what "verified" covers, stated
    rep.set ("restore_check_covers", str ("structure, columns, value types, per-row rules (NOT NULL, CHECK), duplicate keys and references (up to 2 million "
                                          "keys - beyond that the verdict says so and the restore checks them), and every table's checksum"));
    // N20 R14-03: replay the session start's registration of the saved roots on a scratch registry (reads only - the
    // same function AppModel::open uses), so a library the app would refuse is never "healthy"
    bool rootsRefused = false, someNotUsed = false;
    if (okU && savedRead)
    {
        fs::RootRegistry scratch = reg; std::vector<RootRow> notUsed; std::string why = boundsExceeded;
        if (! boundsExceeded.empty() || ! registerSavedRoots (scratch, savedRows, notUsed, why))
        {
            rootsRefused = true;
            rep.set ("saved_roots", str ("the app will not start with this library: " + why));
            const bool dataInside = why.find ("not_disjoint") != std::string::npos && why.find (dataDir) != std::string::npos;
            const bool tooLarge = why.find ("saved_roots_exceed_bootstrap_limit") != std::string::npos;   // N20 R15-04
            d.advice.push_back ("The app will not start with this library: " + why + ". Nothing is lost. "
                                + std::string (tooLarge ? "The saved folder records are larger than this version reads at start: keep this folder exactly as it is and ask for help (no restore is needed)."
                                               : dataInside ? "The data folder lies inside (or around) one of your sample folders: with the app closed, copy the whole data folder to a "
                                                            "folder outside every sample folder, on an ordinary local disk, and start the app with --data \"<that folder>\"."
                                                          : "Make that folder available again as it was (reconnect its drive; if a link was left in its place, put the folder back) and start the app again."));
        }
        else if (auto v = scratch.revalidate(); ! v.ok)
        {
            rootsRefused = true;
            rep.set ("saved_roots", str ("the app will not start with this library: " + v.error + " " + v.detail));
            d.advice.push_back ("The app will not start with this library: " + v.error + " " + v.detail + ". Nothing is lost. Make the folder named there available "
                                "again as it was and start the app again.");
        }
        else
        {
            mj::Value nu = mj::Value::array();
            for (auto& n : notUsed) { mj::Value o = mj::Value::object(); o.set ("path", str (n.path)); o.set ("kind", str (n.kind)); o.set ("state", str (n.state)); nu.a.push_back (o); }
            rep.set ("saved_roots_not_used", nu);
            if (! notUsed.empty())
            {
                someNotUsed = true;   // the app starts, but says which saved folders it will not use (and why)
                std::string list; for (auto& n : notUsed) list += (list.empty() ? "" : "; ") + n.kind + " " + n.path + " - " + n.state;
                d.advice.push_back ("Note: the app starts, but does not use these saved folders this time: " + list + ".");
            }
        }
    }
    d.healthy = okU && okI && ! locationNotProvable && ! volumeRefused && ! rootsRefused;
    rep.set ("state", str (d.healthy ? "healthy" : ! okU ? "user_data_needs_attention" : ! okI ? "index_needs_attention"
                                     : locationNotProvable ? "stores_intact_location_not_provable" : volumeRefused ? "stores_intact_volume_not_supported"
                                     : "stores_intact_saved_roots_unresolved"));
    if (d.healthy) d.advice.push_back (someNotUsed ? "Both stores are readable and consistent; nothing needs restoring."
                                                   : "Both stores are readable and consistent. Nothing needs to be done.");
    else if (okU && okI)   // only the location: the copy advice above is the whole answer
        d.advice.push_back (rootsRefused ? "Both stores are readable and consistent - only the saved folders above stop the app; nothing needs restoring."
                                         : "Both stores are readable and consistent - only the folder's location or drive stops the app; the copy is all that is needed.");
    else
    {
        d.advice.push_back ("Nothing in this folder was changed by this check, and the app will not repair it automatically.");
        // N20 R19-02: user data refused only because its WAL ends with frames the snapshot cannot prove obsolete is most
        // likely intact (a save interrupted by a crash): the owner is told to keep it and ask for help FIRST - a restore
        // loses every change made after the backup
        const auto& udState = rep.get ("userdata");
        // (not for a damaged WAL header - that is real damage: R20 concern)
        const bool walOnly = ! okU && udState.get ("detail").type == mj::Type::String && udState.get ("detail").s.rfind ("wal_unverifiable", 0) == 0
                             && udState.get ("detail").s.find ("header damaged") == std::string::npos;
        if (walOnly)
            d.advice.push_back ("The user data was most likely interrupted while saving (a crash or a kill during a save); it is very likely intact. "
                                "Keep this folder exactly as it is and ask for help before restoring anything: a restore from a backup loses every change made after that backup.");
        if (! okU && ! goodBackup.empty())
            d.advice.push_back (std::string (walOnly ? "Only if help cannot recover it: " : "") + "Your user data can be restored from the newest verified backup into a NEW folder: SampleLibraryDudu --recover \"" + goodBackup
                                + "\" \"<new data folder>\" - then start the app with --data \"<new data folder>\". Sources are re-checked by identity; the index is rebuilt by indexing.");
        // N20 R10-06: the check does not cover duplicate keys (the restore finds them and removes what it created) - so
        // the next verified backup is named as the fallback
        if (! okU && ! goodBackup.empty() && ! nextGood.empty())
            d.advice.push_back ("Use the next backup only if that fails (a failed restore leaves nothing behind): SampleLibraryDudu --recover \"" + nextGood
                                + "\" \"<new data folder>\" - it lacks the changes made after it.");
        if (! okU && goodBackup.empty()) d.advice.push_back ("No verified backup that this version can restore was found. Keep this folder as it is and ask for help before changing anything in it.");
        if (! okU && ! newerUnverified.empty())   // N20 R7-07: after the restore instruction, never as the one to restore
            d.advice.push_back ("Note: a newer backup exists but is larger than this version can restore (" + fsys::path (p8 (newerUnverified)).filename().string()
                                + "); keep it. A restore from an older backup lacks the changes made after that backup.");
        // N20 R8-05: with intact user data, a restore would only lose the changes made since the backup
        if (okU && ! okI) d.advice.push_back ("Only the index is affected. Your user data is intact - do NOT restore a backup (that would lose the changes made since it). The index holds nothing that cannot be rebuilt from your sources; keep this folder and ask for help rebuilding the index.");
        if (! okU && ! goodBackup.empty())   // N20 R20-07: only where a restore was advised
            d.advice.push_back ("Keep the original folder until the restored library has been checked.");
    }
    mj::Value adv = mj::Value::array(); for (auto& a : d.advice) adv.a.push_back (str (a));
    rep.set ("advice", adv);
    d.json = mj::write (rep);
    return d;
}

namespace
{
// the roots a backup records (every kind): path and, when recorded, identity (volume + file id)
struct SavedRoot { std::string path; bool haveId = false; fs::FileIdentity id; std::string rid, kind; };
std::vector<SavedRoot> savedRoots (const std::string& json, bool* ok = nullptr)
{
    // N20 R6-05: only the roots table is read (the whole-document parse was most of recover's memory)
    // N20 R7-01: `ok` is false when the roots cannot be read - callers that must prove a location then refuse
    std::vector<SavedRoot> out; std::vector<std::string> cols; std::vector<mj::Value> rows;
    if (ok) *ok = false;
    if (! store::UserData::backupTable (json, "roots", cols, rows).ok) return out;
    int cp = -1, cv = -1, ch = -1, cl = -1, ci = -1, ck = -1;
    for (size_t i = 0; i < cols.size(); ++i)
    {
        const auto& n = cols[i];
        if (n == "path") cp = (int) i; else if (n == "fs_volume") cv = (int) i; else if (n == "fs_id_hi") ch = (int) i; else if (n == "fs_id_lo") cl = (int) i;
        else if (n == "id") ci = (int) i; else if (n == "kind") ck = (int) i;
    }
    if (cp < 0) return out;
    if (ok) *ok = true;
    for (auto& r : rows)
    {
        SavedRoot sr;
        if ((size_t) cp < r.a.size() && r.a[(size_t) cp].type == mj::Type::String) sr.path = r.a[(size_t) cp].s;
        // N20 R16-01: id and kind too (for the start-up replay); an unknown kind stays protected ("source")
        sr.rid = ci >= 0 && (size_t) ci < r.a.size() && r.a[(size_t) ci].type == mj::Type::String ? r.a[(size_t) ci].s : "saved-" + std::to_string (out.size());
        sr.kind = ck >= 0 && (size_t) ck < r.a.size() && r.a[(size_t) ck].type == mj::Type::String ? r.a[(size_t) ck].s : std::string ("source");
        if (cv >= 0 && ch >= 0 && cl >= 0 && (size_t) std::max ({ cv, ch, cl }) < r.a.size() && r.a[(size_t) cv].type == mj::Type::Int)
        { sr.haveId = true; sr.id = { (std::uint64_t) r.a[(size_t) cv].i, (std::uint64_t) r.a[(size_t) ch].i, (std::uint64_t) r.a[(size_t) cl].i }; }
        out.push_back (sr);
    }
    return out;
}
std::vector<std::string> savedRootPaths (const std::string& json) { std::vector<std::string> p; for (auto& r : savedRoots (json)) p.push_back (r.path); return p; }
// N20 R2-03: inside a saved root by its recorded path OR by its identity (renamed folder, other drive letter)
bool insideSavedRoot (const std::string& path, const std::vector<SavedRoot>& roots, std::string& which, bool parentOfNewFolder = false)
{
    // N20 R3-07 / R4-02: fail CLOSED. Unless the folder is reached without a final link AND its whole ancestor chain to
    // the volume root can be read, it is NOT proven to lie outside the saved roots, so it is treated as inside one.
    if (! fs::identityChainProven (path, parentOfNewFolder)) { which = "(location not provable: a link, or an ancestor that cannot be read: " + path + ")"; return true; }
    auto norm = [] (std::string x)
    {
        for (auto& c : x) { if (c == '\\') c = '/';
#ifdef _WIN32
                            c = (char) std::tolower ((unsigned char) c);
#endif
                          }
        while (x.size() > 1 && x.back() == '/') x.pop_back();
        return x;
    };
    const auto me = norm (path);
    for (auto& r : roots)
    {
        if ((! r.path.empty() && fs::insideByIdentity (path, r.path)) || (r.haveId && fs::insideIdentity (path, r.id))) { which = r.path; return true; }
        if (r.path.empty()) continue;
        // N20 R16-01: where the saved path LEADS now (a link at any level of it - a library moved with a link left behind)
        if (fs::FileIdentity t; fs::resolvedIdentity (r.path, t) && fs::insideIdentity (path, t)) { which = r.path + " (where it leads now)"; return true; }
        // and by path text: at or below the saved path (a write through the old path lands in whatever is there now)
        const auto them = norm (r.path);
        if (me == them || (me.size() > them.size() && me.compare (0, them.size(), them) == 0 && (them == "/" || me[them.size()] == '/'))) { which = r.path; return true; }
    }
    return false;
}
// a backup is verified by the restore's own checks without writing anything (N20 R7-05/06: validate-only, streamed - no
// copy of the store is built; an empty in-memory store only supplies the schema). Structure, columns, value types,
// limits and every table's manifest digest are checked; foreign keys are checked when the backup is actually restored.
std::string verifyBackup (const std::string& json, const std::vector<std::string>&)
{
    store::UserData u;
    if (auto o = u.openInMemory(); ! o.ok) return "unverified: " + o.message;
    const auto r = u.importJson (json, {}, true);
    if (r.ok && r.message == "duplicate_keys_unchecked") return "verified (duplicate keys and references not checked: too many to check within the memory budget - the restore checks them)";
    return r.ok ? "verified" : "rejected: " + r.message;
}
} // namespace

RecoverResult recoverInto (const std::string& backupFile, const std::string& newDataDir)
{
    // N20 R1-05: nothing is created until the backup is verified and the target is proven to lie outside every root the
    // backup records (a data folder inside a source would write into it); on a later failure only what this call
    // created is removed.
    RecoverResult r;
    // N20 R5-06: a trailing separator names the same folder ("…/Restored/" was refused as open_failed)
    std::string target = newDataDir;
    while (target.size() > 1 && (target.back() == '/' || target.back() == '\\') && ! (target.size() == 3 && target[1] == ':')) target.pop_back();
    const std::string& newDataDirN = target;
    const auto dst = p8 (newDataDirN);
    std::error_code ec;
    const bool existed = fsys::exists (dst, ec);
    if (existed && ! fsys::is_empty (dst, ec)) { r.error = "target_not_empty"; r.detail = newDataDirN; return r; }
    const auto where = existed ? newDataDirN : s8 (dst.parent_path());
    if (auto v = fs::checkWritableVolume (where); ! v.ok) { r.error = v.error; r.detail = v.detail; return r; }
    std::string json;
    // N20 R7-07: a backup above the restore limit is refused with its reason, not as "unreadable"
    if (std::error_code sec; fsys::file_size (p8 (backupFile), sec) > store::RestoreLimits().maxBytes && ! sec)
    { r.error = "backup_too_large"; r.detail = backupFile + " is above the restore limit of " + std::to_string (store::RestoreLimits().maxBytes >> 20) + " MiB"; return r; }
    // N20 R5-08: the same size limit as the restore itself (it was 64 MiB here vs 512 MiB in RestoreLimits)
    if (! readSmall (p8 (backupFile), json, store::RestoreLimits().maxBytes)) { r.error = "backup_unreadable"; r.detail = backupFile; return r; }
    // N20 R7-01: nothing is created until the WHOLE backup has passed the restore's checks (streamed, validate-only) and
    // its saved roots could be read - a damaged backup is refused here, before any folder exists
    {
        store::UserData probe;
        if (auto o = probe.openInMemory(); ! o.ok) { r.error = "backup_rejected"; r.detail = o.message; return r; }
        if (auto v = probe.importJson (json, {}, true); ! v.ok) { r.error = "backup_rejected"; r.detail = v.message; return r; }
    }
    bool rootsOk = false;
    const auto saved = savedRoots (json, &rootsOk);             // parsed once
    if (! rootsOk) { r.error = "backup_rejected"; r.detail = "saved roots unreadable"; return r; }
    {   // the target (or, before it exists, its parent) lies in a saved root - by path or by identity (N20 R2-03)
        std::string which;
        // N20 R12-04: the parent of a new target without the "nothing mounted below" rule; the target is re-proven once created
        if (insideSavedRoot (where, saved, which, ! existed)) { r.error = "target_inside_saved_root"; r.detail = newDataDirN + " / " + which; return r; }
    }
    // N20 R6-05: no separate in-memory verification first (that held a second full copy: +1045 MB for a 71.5 MB backup).
    // The import below verifies every table against the manifest and the restored content again before it commits;
    // on any failure it rolls back and only what this call created is removed.
    if (! existed) { fsys::create_directory (dst, ec); if (ec) { r.error = "create_failed"; r.detail = ec.message(); return r; } }
    // N20 R13 (reviewer concern): the undo removes store files only if THIS call created them, and only while the path
    // still leads to the folder the registry pinned - so a mount or swap at the target in between can never make it
    // delete anything elsewhere (inside a source)
    bool storeCreated = false; fs::FileIdentity pinnedId {}; bool havePinned = false;
    auto undo = [&]
    {
        if (storeCreated && havePinned && fs::insideIdentity (newDataDirN, pinnedId) && ! fs::insideIdentity (s8 (dst.parent_path()), pinnedId))
            for (auto n : { "userdata.sqlite", "userdata.sqlite-wal", "userdata.sqlite-shm", "userdata.sqlite-journal" }) fsys::remove (dst / n, ec);
        if (! existed) fsys::remove (dst, ec);                       // only if empty (remove() refuses otherwise; never follows a link)
    };
    {
        fs::RootRegistry reg;
        if (auto a = reg.add ("data", newDataDirN, fs::RootKind::Data); ! a.ok) { r.error = a.error; r.detail = a.detail; undo(); return r; }
        {   // N20 R5-09: re-proven AFTER the folder exists and is registered (pinned by identity from here on): a parent
            // swapped between the first check and the creation is caught here, and nothing is written into it
            std::string which;
            if (insideSavedRoot (newDataDirN, saved, which)) { r.error = "target_inside_saved_root"; r.detail = newDataDirN + " / " + which; undo(); return r; }
            // N20 R6-07: and the path still leads to exactly the folder the registry pinned (the store is opened by that
            // identity); a swap between this check and the open is refused by the store's own identity validation
            const auto pinned = reg.find ("data");
            if (! pinned || ! fs::insideIdentity (newDataDirN, pinned->identity)) { r.error = "target_changed"; r.detail = newDataDirN; undo(); return r; }
            // N20 R16-01: the backup's saved roots registered exactly as a session start would (shared function), then
            // the target as that session's data root - recover never accepts a place a start would refuse
            {
                std::vector<store::Row> rows;
                for (auto& sr : saved)
                {
                    store::Row row { sr.rid, sr.path, sr.kind };
                    if (sr.haveId) { row.push_back ((std::int64_t) sr.id.volume); row.push_back ((std::int64_t) sr.id.idHigh); row.push_back ((std::int64_t) sr.id.idLow); }
                    else { row.push_back (std::monostate {}); row.push_back (std::monostate {}); row.push_back (std::monostate {}); }
                    rows.push_back (std::move (row));
                }
                fs::RootRegistry scratch; std::vector<RootRow> notUsed; std::string why;
                if (! registerSavedRoots (scratch, rows, notUsed, why)) { r.error = "target_location_unresolved"; r.detail = why + " - reconnect that folder, then recover again"; undo(); return r; }
                if (auto t = scratch.add ("recover-target", newDataDirN, fs::RootKind::Data); ! t.ok) { r.error = "target_inside_saved_root"; r.detail = newDataDirN + " / " + t.error + " " + t.detail; undo(); return r; }
            }
            pinnedId = pinned->identity; havePinned = true;
        }
        store::UserData u;
        storeCreated = true;                                         // from here the store files may exist
        if (auto o = u.open (reg, "data"); ! o.ok) { r.error = "store_create_failed"; r.detail = o.message; }
        else if (auto i = u.importJson (json); ! i.ok) { r.error = "backup_rejected"; r.detail = i.message; }
        else { r.rows = u.db().scalarInt ("SELECT count(*) FROM roots").value_or (0); u.db().checkpoint(); r.ok = true; }
    }
    if (! r.ok) undo();
    return r;
}
} // namespace sld::app
