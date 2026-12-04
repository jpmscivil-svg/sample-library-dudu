// Sample Library Dudu - the two stores (N01 §6, C-12):
//  * UserData  (userdata.sqlite) - the single AUTHORITY for everything the owner did: favourites, ratings, likes,
//                protect, soft archive, collections, tags, saved searches, registered roots, settings, history.
//  * Index     (index.sqlite)    - a rebuildable CACHE of what scanning found. Deleting it never loses user data.
// Rolling JSON backups cover ALL user-data tables, carry a schema version and a SHA-256 manifest, and restore into a
// fresh database (T-L10). Schema changes go through numbered, transactional migrations.
#pragma once
#include <mutex>
#include "util/MiniJson.h"
#include "Db.h"
#include <functional>

namespace sld::store
{
struct Migration { int toVersion; std::string sql; };

// Applies every migration with toVersion > current, each in its own transaction; stops at the first failure
// (that step is rolled back and the database stays at the last good version).
DbResult migrate (Db& db, const std::vector<Migration>& steps, int& outVersion);
int schemaVersion (Db& db);

const std::vector<Migration>& userDataMigrations();
const std::vector<Migration>& indexMigrations();
const std::vector<std::string>& userDataTables();     // every table that holds user data (backup scope)
std::vector<std::string> userDataTablesAt (int version);   // L0c (B1-06): the backup scope of an older schema version
bool columnInVersion (const std::string& table, const std::string& column, int version);
std::string hashBackupTable (const mj::Value& table);    // tests: a backup table's manifest digest

struct RestoreLimits
{
    std::size_t maxBytes = 448u << 20;             // backup file. N20 R6-05: restore needs ~1.7x this (streamed): within 800 MB
    std::uint64_t maxRowsPerTable = 20'000'000, maxRowsTotal = 50'000'000;
    std::size_t maxValueBytes = 1u << 20;          // one text value
};

class UserData
{
public:
    DbResult open (const fs::RootRegistry& reg, const std::string& dataRootId, const std::string& rel = "userdata.sqlite",
                   const std::vector<Migration>* extraSteps = nullptr);
    // N20 R4-02: the same schema in a private in-memory database (backup verification: nothing is written anywhere)
    DbResult openInMemory();
    Db& db() { return db_; }
    int version() const { return version_; }

    // Transaction-consistent JSON export of all user-data tables (with schema version and per-table SHA-256).
    DbResult exportJson (std::string& out);
    // Restore into an EMPTY database at the same schema version; verifies the manifest first; all-or-nothing.
    // validateOnly (N20 R7-01/05/06): every check up to and including the manifest digests, nothing written - the store
    // only supplies the schema (an empty in-memory store is enough). Foreign keys are checked by a real restore.
    DbResult importJson (const std::string& json, const RestoreLimits& lim = {}, bool validateOnly = false);
    // N20 R6-05: one table of a backup (column names + rows), read without parsing the whole document
    static DbResult backupTable (const std::string& json, const std::string& table, std::vector<std::string>& columns, std::vector<mj::Value>& rows);
    // Writes a new backup file data/backups/userdata-<stamp>.json via SafeWriter (never overwrites).
    DbResult writeBackup (const fs::SafeWriter& w, const std::string& dataRootId, const std::string& stamp, std::string& outRel);
    DbResult writeValidatedSlot (const fs::SafeWriter& w, const std::string& dataRootId, const std::string& rel, const std::string& json);
    // Deterministic digest of all user-data rows (used by tests to prove nothing was lost or changed).
    std::string contentDigest();
    // N20 bounded saves (design v2 4.2): at most one applier of index events per store (the UI thread's synchronous
    // apply at open and the background ApplyRunner take it)
    std::mutex& applyMutex() { return apply_; }

private:
    Db db_;
    int version_ = 0;
    std::mutex apply_;
};

// Exact duplicates (R1: exact only, SLD-G0b-006 / G0-ter correction 5): GROUPS keyed by ContentHash (same bytes) or
// PcmId (same audio, any container), never an O(n^2) list of pairs.
struct DuplicateGroup { std::string key; std::int64_t total = 0; std::vector<std::string> members; };   // members: "<root>:<relpath>"
struct GroupPage { std::int64_t offset = 0; std::int64_t limit = 1000; std::int64_t memberLimit = 1000; };   // bounded, paginated

// L0b WP7: measured flags as bits on files.facts_flags (exact facts only; never inferred)
constexpr int kFactsVersion = 2;   // L0c: v2 adds RMS per channel and sampler metadata (smpl/inst/INST/MARK/FLAC riff)
enum : int { kFactDigitalSilence = 1, kFactIdenticalChannels = 2, kFactInvertedCopy = 4, kFactSilentChannel = 8, kFactFlatTop = 16,
             kFactFloat = 32, kFactGridBelowContainer = 64 };
int factsFlags (const std::string& factsJson);   // from a worker's facts JSON

class Index
{
public:
    DbResult open (const fs::RootRegistry& reg, const std::string& dataRootId, const std::string& rel = "index.sqlite");
    Db& db() { return db_; }
    DbResult exactGroups (bool byPcm, const GroupPage& page, std::vector<DuplicateGroup>& out);
    std::vector<DuplicateGroup> exactGroups (bool byPcm, int limitGroups = 1000);   // convenience (errors -> empty)
    // dup_pcm := PcmIds of more than one present file (after every scan); files of the roots in excludeRootsJson (a JSON
    // array of root ids: removed sources) do not count (B6-01)
    DbResult rebuildDuplicates (const std::string& excludeRootsJson = "[]");
private:
    Db db_;
};
} // namespace sld::store
