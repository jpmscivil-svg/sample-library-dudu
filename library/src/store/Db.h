// Sample Library Dudu - thin SQLite wrapper. Databases live only inside the registered DATA root; they are opened with
// SQLITE_OPEN_NOFOLLOW, refused if the file (or its -wal/-shm/-journal) is a link or has more than one hard link, and
// temp storage is kept in memory so SQLite never creates files outside the data root (G0-ter correction 3).
#pragma once
#include "fs/SafeWriter.h"
#include <cstdint>
#include <optional>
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
    // N11 SLD-G1a-018: a private, read-only, in-memory snapshot of the database as SQLite itself would recover it: the
    // main file plus every COMMITTED transaction in the -wal (frames validated by salt and cumulative checksum; a torn
    // or foreign tail is ignored exactly as SQLite ignores it). The -shm is never used. Nothing is created, locked or
    // written anywhere (the data folder may be inside a tree whose protection is being decided). On Windows the files
    // are read with a deny-write share mode, so a live writer (another instance) makes the snapshot fail: store_in_use.
    DbResult openSnapshot (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string* walInfo = nullptr);
    // N11 SLD-G1a-018: TRUNCATE checkpoint with its real outcome (sqlite3_wal_checkpoint_v2), not only a return code.
    struct Checkpoint { int rc = 0; int busy = 0; int logFrames = -1; int checkpointed = -1; bool complete() const { return rc == 0 && busy == 0 && logFrames == checkpointed; } };
    Checkpoint checkpoint();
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
DbResult validatedDbPath (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string& outPath);
} // namespace sld::store
