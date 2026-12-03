// Sample Library Dudu - thin SQLite wrapper. Databases live only inside the registered DATA root; they are opened with
// SQLITE_OPEN_NOFOLLOW, refused if the file (or its -wal/-shm/-journal) is a link or has more than one hard link, and
// temp storage is kept in memory so SQLite never creates files outside the data root (G0-ter correction 3).
#pragma once
#include "fs/SafeWriter.h"
#include <cstdint>
#include <optional>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace sld::store
{
using Value = std::variant<std::monostate, std::int64_t, double, std::string>;
using Row = std::vector<Value>;

struct DbResult
{
    bool ok = true;
    int code = 0;               // SQLite result code
    std::string message;
};

class Db
{
public:
    Db() = default;
    ~Db();
    Db (const Db&) = delete;
    Db& operator= (const Db&) = delete;

    // Opens (creating if needed) `relPath` inside the data root `rootId` of `reg`.
    DbResult open (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath);
    // N20 R4-02: a private, empty in-memory database (nothing on disk) - used to verify a backup without creating a folder
    DbResult openMemory();
    // N11 SLD-G1a-018 / N13 SLD-G1a-020: a private, read-only, in-memory snapshot of the database as SQLite would
    // recover it: the main file plus every COMMITTED transaction in the -wal (salts + cumulative checksums). Nothing is
    // created, locked or written. Both files are held open for the whole read (Windows: deny-write, so a live writer
    // gives store_in_use) and must be unchanged afterwards. Every size is checked against `budgetBytes` BEFORE any
    // allocation (image + frame index + one page; the WAL is streamed, never copied). The snapshot is REFUSED - never
    // silently accepted - when committed data could be missing: a non-empty WAL whose header cannot be verified, or a
    // complete commit frame of the current WAL generation at or after the first damaged frame. A torn tail that holds
    // no complete commit (an interrupted, never acknowledged transaction) is ignored, exactly as SQLite ignores it.
    struct Fingerprint
    {
        bool mainPresent = false, walPresent = false;
        std::uint64_t mainVol = 0, mainIdx = 0, mainSize = 0, walVol = 0, walIdx = 0, walSize = 0;
        std::int64_t mainMtime = 0, walMtime = 0;
        bool operator== (const Fingerprint& o) const;
        std::string text() const;
    };
    // bounds the snapshot IMAGE (+ WAL frame index); it is not the startup peak: the saved root records are bounded
    // separately (AppModel: <= 4 MiB of text, read only after that check) and copied a few times. N17 (ADV-8).
    static constexpr std::uint64_t kBootstrapBudget = 256ull << 20;   // within the owner-approved 800 MB UI budget
    DbResult openSnapshot (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string* walInfo = nullptr,
                           std::uint64_t budgetBytes = kBootstrapBudget, Fingerprint* fingerprintOut = nullptr);
    static DbResult fingerprint (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, Fingerprint& out);
    // Test hooks: called between reading the main file and the -wal; allocation gate (return false = allocation fails)
    static std::function<void()> testBetweenSnapshotReads;
    static std::function<bool (std::uint64_t)> testAllocationGate;
    // N11 SLD-G1a-018: TRUNCATE checkpoint with its real outcome (sqlite3_wal_checkpoint_v2), not only a return code.
    struct Checkpoint { int rc = 0; int busy = 0; int logFrames = -1; int checkpointed = -1; bool complete() const { return rc == 0 && busy == 0 && logFrames == checkpointed; } };
    Checkpoint checkpoint();
    Checkpoint checkpointBounded (int waitMs); // N20 R2-07: waits at most waitMs for readers, then gives up (BUSY)
    std::int64_t walBytes() const;             // N20: current size of this database's -wal file (0 if none/unknown)
    static constexpr int kBusyTimeoutMs = 5000;
    // Re-checks the database files and their directory (no links, single link, same location). Fail closed on error.
    DbResult verifyFiles() const;
    void close();
    bool isOpen() const { return db_ != nullptr; }

    DbResult exec (const std::string& sql);                                            // no parameters, any number of statements
    DbResult run (const std::string& sql, const Row& params);                         // one statement with parameters
    DbResult query (const std::string& sql, const Row& params, std::vector<Row>& out, std::vector<std::string>* columns = nullptr);
    std::int64_t lastInsertId() const;
    std::optional<std::int64_t> scalarInt (const std::string& sql, const Row& params = {});

    // RAII transaction (N09 SLD-G1a-004): owns ONLY a transaction it actually started. If a transaction is already
    // open on the connection, or BEGIN fails, the Tx is inactive: commit() fails and the destructor does nothing, so an
    // outer transaction is never committed or rolled back by an inner scope. Not copyable or movable.
    class Tx
    {
    public:
        explicit Tx (Db& d);
        ~Tx();
        Tx (const Tx&) = delete;
        Tx& operator= (const Tx&) = delete;
        bool active() const { return active_; }
        const DbResult& beginResult() const { return begin_; }
        DbResult commit();
        DbResult rollback();
    private:
        Db& db_; bool active_ = false; DbResult begin_;
    };
    bool inTransaction() const;

    std::string path() const { return path_; }
    sqlite3* raw() const { return db_; }

private:
    sqlite3* db_ = nullptr;
    std::string path_;
    std::unique_ptr<fs::DirLock> lock_;
    const fs::RootRegistry* reg_ = nullptr;
    std::string rootId_, rel_;
};

// Returns the absolute OS path of rootId/relPath after validating every component and the files SQLite will touch.
DbResult validatedDbPath (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string& outPath, bool readOnly = false);
// N13 SLD-G1a-020: one session per store, held from BEFORE the bootstrap snapshot until the session ends, so no other
// instance can change the root authority between the snapshot and the writable open. Taken on the existing database
// file without writing it: Windows LockFileEx on a byte far beyond any SQLite lock range; POSIX flock (independent of
// SQLite's fcntl locks).
class StoreLock
{
public:
    static std::unique_ptr<StoreLock> acquire (const std::string& dbPath, std::string& error);
    ~StoreLock();
    StoreLock (const StoreLock&) = delete;
    StoreLock& operator= (const StoreLock&) = delete;
private:
    StoreLock() = default;
    std::intptr_t native_ = -1;
};

} // namespace sld::store
