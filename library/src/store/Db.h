// Sample Library Dudu - thin SQLite wrapper. Databases live only inside the registered DATA root; they are opened with
// SQLITE_OPEN_NOFOLLOW, refused if the file (or its -wal/-shm/-journal) is a link or has more than one hard link, and
// temp storage is kept in memory so SQLite never creates files outside the data root (G0-ter correction 3).
#pragma once
#include "fs/SafeWriter.h"
#include <atomic>
#include <cstdint>
#include <optional>
#include <functional>
#include <mutex>
#include <condition_variable>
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
    // WO-L-D15 fallback (StoreLock alone, no data-folder lock): open() creates NOTHING - the sidecars must already exist
    // (else sidecar_create_failed, as on a folder nothing can be created in) and SQLite may not create the database
    void setCreateNothing (bool on) { createNothing_ = on; }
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
        bool mainPresent = false, walPresent = false, intentPresent = false;
        std::uint64_t mainVol = 0, mainIdx = 0, mainSize = 0, walVol = 0, walIdx = 0, walSize = 0, intentVol = 0, intentIdx = 0, intentSize = 0;
        std::int64_t mainMtime = 0, walMtime = 0, intentMtime = 0;
        bool operator== (const Fingerprint& o) const;
        std::string text() const;
    };
    // bounds the snapshot IMAGE (+ WAL frame index); it is not the startup peak: the saved root records are bounded
    // separately (AppModel: <= 4 MiB of text, read only after that check) and copied a few times. N17 (ADV-8).
    static constexpr std::uint64_t kBootstrapBudget = 256ull << 20;   // within the owner-approved 800 MB UI budget
    DbResult openSnapshot (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, std::string* walInfo = nullptr,
                           std::uint64_t budgetBytes = kBootstrapBudget, Fingerprint* fingerprintOut = nullptr,
                           bool uncommittedTailIgnored = false);   // N20 R24-04: diagnose of the INDEX only (see Diagnose.cpp)
    static DbResult fingerprint (const fs::RootRegistry& reg, const std::string& rootId, const std::string& relPath, Fingerprint& out);
    // Test hooks: called between reading the main file and the -wal; allocation gate (return false = allocation fails)
    static std::function<void()> testBetweenSnapshotReads;
    // WO-L-D15 operation log (tests only, inert unless set): told "store_write" at the first write of every writable open
    // (before the -wal/-shm sidecars are created), so a store write is logged where it happens, whoever calls open()
    static std::function<void (const char*)> testWriteLog;
    static std::function<bool (std::uint64_t)> testAllocationGate;
    static bool testForceStreamedSnapshot;     // N20 R25-05 tests: the streamed snapshot even when the image would fit
    static std::uint64_t testDiagnoseBudget;
    // L0c C1 test hook: runs inside every unlocked section, after its I/O, before it is left (stall injection in tests)
    static std::function<void (const char* site)> testUnlockedHook;   // N22 tests: diagnose's in-memory snapshot budget (0 = kBootstrapBudget)
    // N11 SLD-G1a-018: TRUNCATE checkpoint with its real outcome (sqlite3_wal_checkpoint_v2), not only a return code.
    struct Checkpoint { int rc = 0; int busy = 0; int logFrames = -1; int checkpointed = -1; bool complete() const { return rc == 0 && busy == 0 && logFrames == checkpointed; } };
    Checkpoint checkpoint();
    Checkpoint checkpointBounded (int waitMs); // N20 R2-07: waits at most waitMs for readers, then gives up (BUSY)
    std::int64_t walBytes() const;             // N20: current size of this database's -wal file (0 if none/unknown)
    static constexpr int kBusyTimeoutMs = 5000;
    // Re-checks the database files and their directory (no links, single link, same location). Fail closed on error.
    DbResult verifyFiles() const;
    void close();
    // SLD-G2a-001: for a DERIVED cache only (the index): the closing connection does not checkpoint, so close() never
    // waits for a large WAL; SQLite recovers the committed WAL at the next open. Never used for user data.
    void setNoCheckpointOnClose();
    // SLD-G2a-001: for a DERIVED cache only (the index), at a quit: the statement or checkpoint running on this
    // connection now stops at its next step (SQLITE_INTERRUPT). G2P-02: it is STICKY until close - every later statement
    // (except ROLLBACK) and checkpoint is refused with SQLITE_INTERRUPT, so code that ignored one failed read can never
    // commit what it computed from it: its COMMIT is refused and the transaction rolls back. Any thread; never blocks.
    void interrupt();
    // bytes of the -wal and -shm files of this database now (0 when absent)
    std::uint64_t walShmBytes() const;
    bool isOpen() const { return db_ != nullptr; }

    DbResult exec (const std::string& sql);                                            // no parameters, any number of statements
    DbResult run (const std::string& sql, const Row& params);                         // one statement with parameters
    DbResult query (const std::string& sql, const Row& params, std::vector<Row>& out, std::vector<std::string>* columns = nullptr);
    // SLD-G2a async count: query() that `stop` can interrupt (polled by SQLite's progress handler every ~1000 VM steps);
    // an interrupted statement returns SQLITE_INTERRUPT and nothing else. For READ connections used by one thread.
    DbResult queryInterruptible (const std::string& sql, const Row& params, std::vector<Row>& out, const std::function<bool()>& stop);
    std::int64_t lastInsertId() const;
    std::int64_t totalChanges() const;          // L0c C9: rows changed through this connection since it opened
    std::optional<std::int64_t> scalarInt (const std::string& sql, const Row& params = {});

    // RAII transaction (N09 SLD-G1a-004): owns ONLY a transaction it actually started. If a transaction is already
    // open on the connection, or BEGIN fails, the Tx is inactive: commit() fails and the destructor does nothing, so an
    // outer transaction is never committed or rolled back by an inner scope. Not copyable or movable.
    // N20 bounded saves (design 4.3): EXPLICIT OWNERSHIP of a connection shared by threads (the user-data store has one
    // connection, EXCLUSIVE; the index connection is shared by the UI and the scan thread). Every call takes `own_`;
    // a Tx holds it from BEGIN to COMMIT/ROLLBACK, so no other thread's statement ever runs inside - or reads the
    // uncommitted state of - another thread's transaction. Recursive: a thread's own calls inside its Tx proceed.
    std::recursive_mutex& ownership() const { return own_; }
    // N20 bounded saves (design v2 4.1): the LIVE user-data store's commit-intent record. Before SQLite writes the first
    // frame of any commit, a synced 64-byte record beside the store names where that commit starts (the tracked end of
    // the last commit + the WAL header's salts); the record is cleared (synced) once the commit is in the WAL. The
    // bootstrap snapshot then accepts bytes after the last verified commit ONLY when such a record names exactly that
    // place: a commit that was interrupted (SQLite discards it). The WAL never has a tail when a commit starts: it is
    // truncated (and synced) when the live store opens - before any write - and after any commit that failed once its
    // record was written. Call once, right after open(), before migrations or any other write.
    DbResult enableCommitIntent();
    bool commitIntentEnabled() const;
    std::string writesDisabled() const;      // N20 R21-05: non-empty = this session writes nothing (why)
    // the parsed record (shared with the bootstrap snapshot and the tests)
    struct IntentRecord { bool valid = false, headerPresent = false; std::uint64_t walEnd = 0; std::uint32_t salt1 = 0, salt2 = 0; std::uint64_t seq = 0; };
    static bool parseIntent (const std::uint8_t* bytes, size_t n, IntentRecord& out);
    static void encodeIntent (const IntentRecord& r, std::uint8_t out[64]);
    class Tx
    {
    public:
        explicit Tx (Db& d);
        // N20 R25-01: a transaction whose commit does NOT wait for the WAL's sync while it holds the connection: the
        // commit is written with synchronous=NORMAL (still atomic: SQLite's WAL commit), the commit-intent record stays
        // armed (it still names where this commit started), and the owner calls Db::syncDeferred() AFTER the commit -
        // without the connection - to make it durable. Any later write syncs first (armIfWriting). For bulk background
        // work only (the bounded apply): a UI thread never waits for that sync while it holds the connection.
        enum class Sync { Full, Deferred };
        Tx (Db& d, Sync mode);
        ~Tx();
        Tx (const Tx&) = delete;
        Tx& operator= (const Tx&) = delete;
        bool active() const { return active_; }
        const DbResult& beginResult() const { return begin_; }
        DbResult commit();
        DbResult rollback();
    private:
        Db& db_; std::unique_lock<std::recursive_mutex> hold_; bool active_ = false; DbResult begin_; bool deferred_ = false;
        void restoreSync();
    };
    // makes the last deferred commit durable (fsync of the WAL WITHOUT holding the connection), then clears its record
    DbResult syncDeferred();
    void prearm();                             // N20 R25-01: arm the next commit's record without the connection
                                               // (N22: first opens a new WAL generation the next batch would start)
    bool prearmValid() const;                  // R26-03: is the record armed ahead still valid (no arm/commit since)?
    // a READ transaction (BEGIN DEFERRED ... COMMIT) that holds the ownership lock for its whole life (one consistent
    // snapshot; no other thread's statement in between)
    class ReadTx
    {
    public:
        explicit ReadTx (Db& d);
        ~ReadTx();
        ReadTx (const ReadTx&) = delete;
        ReadTx& operator= (const ReadTx&) = delete;
        const DbResult& beginResult() const { return begin_; }
    private:
        Db& db_; std::unique_lock<std::recursive_mutex> hold_; bool active_ = false; DbResult begin_;
    };
    bool inTransaction() const;

    std::string path() const { return path_; }
    sqlite3* raw() const { return db_; }

private:
    struct Intent;
    friend struct IntentHooks;
    std::shared_ptr<Intent> intent_;           // shared_ptr: deleter bound where Intent is complete
    std::shared_ptr<void> snap_;               // N20 R25-05: the streamed snapshot's held files (after the connection closes)
    std::string snapName_;
    void afterCall (bool ok);                  // N20 v2: records the outcome of a commit whose intent was written
    bool armIfWriting (sqlite3_stmt* st);
    std::string intentRefusal() const;
    void afterCheckpoint (int rc = 0);
    int ckptMode() const;                    // N22 R31-01: TRUNCATE, or PASSIVE after a failed TRUNCATE until the next commit
    void flushDeferred();
    void closeIntent();                        // L0c C1: the record file closed, then the Intent released
    bool syncUnsyncedCheckpoint();             // N20 R26-01/R27-02: pages a deferred checkpoint copied, synced first
    void prearmRecord();                       // the record for the next commit, written and synced without the connection
    DbResult openGenerationCommit();           // N22: a content-neutral first commit of a WAL generation (no sync inside)
    DbResult openGeneration (std::unique_lock<std::recursive_mutex>& own);   // N22/R29-01: on a durably empty WAL (own: held)
    mutable std::recursive_mutex own_;
    // L0c C1 (D2 4.1): sections that release own_ to sync or write the record; close() waits for them without own_
    bool enterUnlocked();
    void leaveUnlocked();
    std::mutex gateMu_;
    std::condition_variable gateCv_;
    int unlocked_ = 0;
    bool closing_ = false;
    std::uint64_t session_ = 0;
    sqlite3* db_ = nullptr;
    std::mutex liveMu_; sqlite3* live_ = nullptr;        // SLD-G2a-001: what interrupt() may reach (cleared before close)
    std::atomic<bool> sticky_ { false };                 // G2P-02: after interrupt(), every statement but ROLLBACK is refused
    bool refused (const std::string& sql) const;
    std::string path_;
    bool createNothing_ = false;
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

// WO-L-D15: one session per DATA FOLDER, from before the first byte is written into it until the session ends. The lock
// lives on an artefact file directly in the data folder (kName). It is taken fail-immediately (Windows LockFileEx on a
// handle that is not inheritable; POSIX flock on a close-on-exec descriptor, and flock on the data folder itself), so
// it is released when the process ends, including a crash, and never shared with a child process.
// acquire() first opens an existing artefact; only if there is none does it create one exclusively (an artefact
// created meanwhile by another starter is opened instead). It never deletes the artefact and writes nothing into it
// before the lock is held; under the lock a first start marks it "first start pending" (one byte) until the stores are
// made, so an interrupted first start is told apart from a damaged or partly restored library.
class DataFolderLock
{
public:
    static constexpr const char* kName = "library-session.lock";
    enum class Outcome
    {
        Held,           // this process holds the lock
        InUse,          // the artefact exists and another process holds its lock
        CannotOpen,     // the artefact exists but cannot be opened (or is not a plain file)
        CannotCreate,   // there is no artefact and creating one failed clearly (no permission, read-only, disk full)
        Indeterminate,  // any other failure: never treated as "absent"
        Absent          // open-only attempt (create = false): there is no artefact; nothing was created
    };
    struct Result
    {
        Outcome outcome = Outcome::Indeterminate;
        std::string detail;
        std::unique_ptr<DataFolderLock> lock;      // set when Held
    };
    // op (optional) is told every operation in order: artefact_open, artefact_absent, artefact_create,
    // artefact_create_failed, data_lock_attempt, data_lock_held, data_lock_refused (WO-L-D15 operation log; tests only).
    // create = false: an existing artefact is opened and locked, a missing one is reported Absent (nothing is created).
    // POSIX: after the lock is taken the path must still name the locked file (an artefact unlinked or replaced
    // meanwhile is let go and the open is retried), and the data folder itself is then locked too (flock on the
    // verified folder descriptor): an artefact unlinked or replaced during a session can never give a second holder.
    // dirId (optional, POSIX): the registered identity of the data folder. The folder is opened once, checked against it,
    // and the artefact is opened/created RELATIVE to that verified directory (a parent swapped for a link meanwhile
    // can never redirect it). Windows: the caller holds the folder's DirLock (no rename of the chain while held).
    static Result acquire (const std::string& dataDir, const std::function<void (const char*)>& op = {}, bool create = true,
                           const fs::FileIdentity* dirId = nullptr);
    // WO-L-D15: a first start creates userdata.sqlite EMPTY in the verified data folder (exclusively, never through a
    // link) so StoreLock can be taken on it before anything is written into the store; false (with the reason) if it
    // exists or cannot be created
    bool createEmpty (const std::string& name, std::string& error) const;
    // the first-start mark (held lock only): set before a first start creates its store, cleared once the stores are
    // made; firstStartPending() is true while it is set (an interrupted first start under this lock's artefact)
    bool setFirstStartPending (bool pending, std::string& error) const;
    bool firstStartPending() const;
    // true if `path` is the very file this lock is held on (same volume and file id) - a differently cased name of the
    // artefact on a case-insensitive folder; on a case-sensitive folder such a name is another file
    bool isArtefactFile (const std::string& path) const;
    ~DataFolderLock();
    DataFolderLock (const DataFolderLock&) = delete;
    DataFolderLock& operator= (const DataFolderLock&) = delete;
    static bool testForceCreateFailure;           // tests only (C2c): creating the artefact fails as "no permission"
private:
    DataFolderLock() = default;
    std::intptr_t native_ = -1;
    std::string path_, dir_;
    int dirFd_ = -1;               // POSIX: the verified data folder (flock held on it too), for the session
};

} // namespace sld::store
