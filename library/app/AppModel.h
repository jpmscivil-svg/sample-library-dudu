// The library session behind the shell: roots (data / assets / sources / exports), the two stores and the worker pool.
// Portable by default: the data root is "<folder of the exe>/Sample Library Dudu Data" unless --data <dir> is given.
#pragma once
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "worker/WorkerHost.h"
#include "scan/Scanner.h"
#include "scan/Follow.h"
#include "scan/ApplyRunner.h"
#include "audition/Audition.h"
#include "organise/Group.h"
#include "similarity/Descriptor.h"
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace sld::app
{
struct RootRow { std::string id, path, kind, state; };

class AppModel
{
public:
    AppModel() = default;
    ~AppModel();
    AppModel (const AppModel&) = delete;
    AppModel& operator= (const AppModel&) = delete;
    // L0c C1 (D2 4.1, B1-04): ordered shutdown of everything the session owns - cancel the scan and the apply, join
    // their threads, then the audition engine, the workers and the stores (discover, index, user data), the session
    // lock and the writer. Every thread is AppModel's. Returns false if the threads did not stop within deadlineMs
    // (e.g. a storage stall): nothing was closed then, and the caller should end the process without destroying the
    // model (equivalent to a kill, which the stores' commit-intent rules cover). Idempotent; after it, every entry
    // point refuses ("closed").
    // SLD-G2a-001: true when everything closed within the deadline (deadlineMs < 0: no deadline). On false, lastClose()
    // names the phase: either a wait that did not end (nothing is destroyed; call close again) or stores that closed late.
    bool close (int deadlineMs = 10000);
    struct CloseOutcome { bool complete = false; std::string phase; int elapsedMs = 0; int deadlineMs = 0; };
    CloseOutcome lastClose() const;
    void requestStop();                                         // a quit's first step: every background activity stops now
    std::uint64_t removalWalPeak() const { return removalWalPeak_.load(); }   // WAL+SHM peak of source removals (bytes)
    static constexpr std::uint64_t kRemovalWalFloor = 1u << 20;  // the bound for indexes under 4 MiB
    static constexpr std::uint64_t kRemovalWalBound = 32u << 20; // SLD-G2a-001: removal WAL+SHM bound (and <= 25 % of the index)
    bool closed() const { return closed_.load(); }
    // L0c C1: indexing on AppModel's own thread (the shell keeps none). onProgress runs on that thread; onDone runs on
    // it at the end with a one-line summary per root (the shell posts it to the message thread). One scan at a time.
    bool startScan (const std::vector<std::string>& rootIds, std::function<void (const scan::Progress&)> onProgress,
                    std::function<void (const std::string& summary)> onDone);
    bool scanning() const { return scanRunning_.load(); }
    // L0c C6 facts upgrade (design D2 4.7): rows whose container facts are older than store::kFactsVersion are
    // re-analysed by a scan worker ("facts_upgrade": RMS + sampler metadata) and updated only while the file is still
    // the indexed one (FsInstanceId, size, LastWrite); a newer version is never overwritten. Resumable (the next run
    // picks up what is left), cancellable (close / cancel), progress per item. Runs after indexing on the scan thread;
    // callable directly while no indexing runs.
    struct FactsUpgradeReport { int upgraded = 0, skippedChanged = 0, failed = 0, remaining = 0; bool cancelled = false; std::string error; };
    FactsUpgradeReport upgradeFacts (int maxItems, std::function<void (int done, int total)> onProgress = {});
    // Opens (creating if needed) the data root and the stores, then re-registers the saved roots.
    bool open (const std::string& dataDir, const std::string& exePath, std::string& error);
private:
    bool openImpl (const std::string& dataDir, const std::string& exePath, std::string& error);
public:
    std::string dataDir() const { return dataDir_; }
    std::string appDir() const { return appDir_; }

    // L0b T-ID-4 (N01 §5.2): a folder with the identity of an OFFLINE saved source is that source come back under
    // another path (relabelled drive): it is reattached under its own id (status detail "relabelled:<id>"). A folder
    // whose bounded read-only signature (names/kinds/sizes of its first two levels) equals a saved source's but whose
    // identity differs may be a clone or copy: with SameAs::Ask it is NOT added ("possible_clone_or_copy"), and the
    // owner decides; SameAs::NewRoot adds it as a separate root. Nothing is ever merged automatically.
    enum class SameAs { Ask, NewRoot };
    fs::Status addSource (const std::string& path, SameAs choice = SameAs::Ask);
    fs::Status setAssets (const std::string& path);    // must be outside the app folder and the data root
    fs::Status addExport (const std::string& path);
    std::vector<RootRow> roots();
    // L0c C3: stop using a source (metadata only - index rows dropped, user data kept, the folder stays protected and
    // untouched; state "removed" in roots()); restoreSource undoes it (the next indexing reads it again)
    fs::Status removeSource (const std::string& rootId);     // synchronous (holds the indexing slot)
    // B4-02: the same on the model's own thread; onDone runs there (not after close). false if busy / closed.
    bool startRemoveSource (const std::string& rootId, std::function<void (const fs::Status&)> onDone);
    fs::Status restoreSource (const std::string& rootId);
    // L0c C9 (D2 4.5): a manual backup is written (streamed, never replacing anything) and then VERIFIED - read back and
    // checked by the restore's own validation in a private in-memory store. A written backup that fails verification is
    // kept and reported (error starts with "backup_written_but_invalid"); it is never counted as a good backup.
    std::string backup (std::string& error);           // returns the backup file (relative to the data root)
    // A backup file of the data root (e.g. "backups/auto-3.json") checked exactly as a restore would check it.
    bool verifyBackup (const std::string& rel, std::string& detail);
    // Rolling automatic backups: 10 slots backups/auto-0..9.json, the oldest replaced. The new content is validated
    // BEFORE it replaces a slot (an invalid export replaces nothing, so the newest valid backup always stays). Without
    // `force`, nothing is written unless the user data changed since the last automatic backup. Returns the slot file.
    std::string autoBackup (bool force, std::string& error);
    static constexpr int kAutoBackupSlots = 10;
    struct BackupInfo { std::string rel; std::int64_t bytes = 0; std::int64_t modified = 0; bool automatic = false; };
    // ---- L0c C7 Health (design D1 C7): READ-ONLY overview. The only actions are ones that are already safe and explicit:
    // re-scan (startScan), backup, resolving a re-attach offer. Invalid publications are shown with their path and are
    // never usable. Lists are bounded (kHealthListCap each; totals are exact).
    static constexpr int kHealthListCap = 500;
    struct HealthReport
    {
        struct Root { std::string id, path, kind, state; std::int64_t present = 0, missing = 0, notPlayable = 0; };
        struct Quarantined { std::string location, op, reason, detail; std::int64_t at = 0; };
        struct Offer { std::int64_t id = 0; std::string location, reason; std::int64_t at = 0; };
        struct Invalid { std::string rootId, rel, absPath, reason; std::int64_t at = 0; };
        std::vector<Root> roots;
        std::vector<Quarantined> quarantine; std::int64_t quarantineTotal = 0;
        std::vector<Offer> offers; std::int64_t offersTotal = 0;
        std::vector<Invalid> invalidPublications; std::int64_t invalidTotal = 0;
        std::int64_t duplicateAudio = 0, duplicateFiles = 0;
        std::map<std::string, std::int64_t> facts;            // flag name -> present files carrying it
        std::int64_t factsToUpgrade = 0;
        std::int64_t lastBackup = 0, lastAutoBackup = 0, backups = 0; bool newestBackupInvalid = false;   // file times (file-clock ticks: compare only), count
        std::vector<std::string> advice;                      // plain next steps, in order
        std::string error;
    };
    HealthReport health();
    // ---- L0d D4 settings and error reports. Owner settings are user data (keys "ui.*", values <= 1 KiB). An error report is
    // a plain-text file the owner may send: versions, worker status, health advice and the shell's recent messages; it
    // is written only into the data root (reports/), never sent anywhere (no network code exists).
    std::string setting (const std::string& key, const std::string& fallback);
    double gainSetting();                                       // ui.gain, validated 0..1 (fallback 0.7)
    bool setSetting (const std::string& key, const std::string& value, std::string& error);
    std::string writeErrorReport (const std::vector<std::string>& recentMessages, std::string& error);   // returns the data-root path
    // resolves a re-attach offer (accept = restore the departed item's data at its location, never over other content)
    store::DbResult resolveOffer (std::int64_t offerId, bool accept);
    std::vector<BackupInfo> listBackups();
    std::string workerStatus();                         // selfcheck of a scan worker, one line

    // ---- L0b WP5: indexing, Discover, audition --------------------------------------------------------------------
    // scanSource() may run on a background thread; while it runs the caller must not add or change roots (the shell
    // disables those controls). applyIndexEvents() runs on the caller's (message) thread after the scan: it carries
    // location-scoped user data across moves and turns replacements into re-attach offers (exactly once).
    scan::ScanReport scanSource (const std::string& rootId, std::function<void (const scan::Progress&)> onProgress = {});
    void cancelScan();                                  // stays in force until beginIndexing() (N20 R1-12)
    void beginIndexing() { cancelRequested_.store (false); }
    scan::FollowReport applyIndexEvents();
    // N20 bounded saves (design v2 4.3): the GUI applies index events on a background thread (set before open(); tests
    // and the CLI use the synchronous applyIndexEvents() - the same bounded batches)
    bool backgroundApply = false;
    void requestApply();                                // coalesced; no-op without backgroundApply
    void cancelApply();                                 // between batches; resumes at the next requestApply()
    scan::ApplyRunner::Status applyStatus() const;
    std::string applyStatusText() const;                // "" when nothing is pending (never waits for the user data)
    void setApplyListener (std::function<void()> f);    // runner thread; set before open()
    const std::string& startNote() const { return startNote_; }   // N20 R20-01: something the owner should know after open

    struct DiscoverFilter
    {
        std::string text;            // space-separated words, each must occur in the path (case-insensitive ASCII)
        std::string format;          // "wav" | "aiff" | "flac" | "" (any)
        std::string rootId;          // "" = all sources
        bool duplicatesOnly = false; // same audio (PcmId) as another indexed file
        std::string fact;            // "" | digital_silence | identical_channels | inverted_copy | silent_channel | flat_top | float | grid_below_container
        // L0c C3: a validated rule (organise/Rule.h) - a smart collection's or a saved search's, or typed
        std::string rule;
        // L0c C3: soft-archived audio is hidden unless asked for (the count of hidden items is reported)
        bool showArchived = false;
    };
    struct DiscoverRow { std::int64_t id = 0; std::string rootId, rel, format, contentHash, pcmId; std::int64_t size = 0, sameAudio = 0; };
    std::int64_t discoverCount (const DiscoverFilter& f, std::string* error = nullptr);
    // SLD-G2a (N25) asynchronous exact count: the count of a Discover view, on its OWN read connection (never the
    // connection that serves pages, so a long count never delays a page), interruptible by `cancel` and by close().
    // Exact = the count of a consistent snapshot taken while neither the index nor the user data changed (data_version /
    // total_changes compared before and after); Stale = it changed meanwhile (the number is then not presented as exact).
    struct ExactCount { enum State { Exact, Stale, Cancelled, Failed } state = Failed; std::int64_t n = 0; std::string error; bool cached = false; };
    ExactCount countExact (const DiscoverFilter& f, const std::atomic<bool>* cancel = nullptr);
    static std::function<void()> testDuringCount;          // tests only: runs after the count, before the revision re-check
    std::vector<DiscoverRow> discoverPage (const DiscoverFilter& f, std::int64_t offset, int limit, std::string* error = nullptr);
    bool auditionItem (std::int64_t fileRowId, audition::Item& out, std::string& error);
    // ---- L0d D1 similarity (N01 §8; L-P3): descriptor v1 per PcmId computed by a scan worker after indexing (bound to the
    // indexed file, like the facts upgrade); queries are brute force over z-scored vectors with aspect weights and an
    // explanation (each aspect's share of the distance). An external one-shot reference (any file the owner points at,
    // outside the library) is analysed by a worker too - nothing is parsed in this process.
    struct DescribeReport { int described = 0, skippedChanged = 0, failed = 0, remaining = 0; bool cancelled = false; std::string error; };
    DescribeReport describe (int maxItems, std::function<void (int done, int total)> onProgress = {});
    struct SimilarHit { DiscoverRow row; float distance = 0; std::array<float, 3> share {}; bool identical = false; };   // share: timbre, envelope, pitch; identical: same descriptor
    struct SimilarQuery { int k = 20; float timbre = 1, envelope = 1, pitch = 1; bool sameFamily = false; };
    std::vector<SimilarHit> similarTo (const DiscoverRow& row, const SimilarQuery& q, std::string* error = nullptr);
    // B3-05: waits at most leaseWaitMs for a free worker ("busy" otherwise); `cancel` stops the wait and the analysis
    std::vector<SimilarHit> similarToFile (const std::string& absPath, const SimilarQuery& q, std::string* error = nullptr,
                                           const std::atomic<bool>* cancel = nullptr, int leaseWaitMs = 500);

    // ---- L0c C3 Organise (design D2 4.2/4.3) ---------------------------------------------------------------------------
    // Edits name the rows the owner SAW (id + the PcmId shown). Default scope is the audio (PcmId): an edit lands on the
    // audio the owner heard, wherever it lives. Each item has its own outcome - nothing is skipped silently:
    //   "ok"; "changed" (the row's audio is no longer what was shown - re-scan); "not_current" (no longer an indexed
    //   playable file); "protected" (protected items are excluded from archiving and from edits of several items).
    struct EditOutcome { std::int64_t id = 0; std::string pcmId, result; };
    struct EditReport { int ok = 0; std::vector<EditOutcome> skipped; std::string error; };
    enum class ItemField { Rating, Favourite, Archived, Protected };
    // Scope::Location ("this file here", C2 / design D2 4.2): the file is re-checked first - one worker request per
    // directory compares its FsInstanceId, size, LastWrite and ChangeTime (handle metadata only, no re-hash) with the
    // index; then, in the user-data transaction, the index row is re-read and must still carry the identity that was
    // checked. Extra outcomes: "changed" (re-scan), "offline", "busy" (open for writing elsewhere), "weak_identity"
    // (this file system gives no stable id - location edits are refused there), "check_failed" (no worker answer).
    // Location scope exists for favourite, protected, tags and collections (rating/archive/labels are audio facts).
    enum class Scope { Audio, Location };
    static std::function<void()> testAfterLocationCheck;   // tests only: runs between the file check and the transaction
    static std::function<void (const char*)> testRemovalPhase;   // tests only: phases of a source removal (timing on CI)
    EditReport setItemField (const std::vector<DiscoverRow>& rows, ItemField field, int value, Scope scope = Scope::Audio);
    EditReport tagItems (const std::vector<DiscoverRow>& rows, const std::string& tag, bool add, Scope scope = Scope::Audio);
    EditReport collectItems (const std::vector<DiscoverRow>& rows, const std::string& collection, bool add, Scope scope = Scope::Audio);
    EditReport setLabel (const std::vector<DiscoverRow>& rows, const std::string& family, const std::string& role, const std::string& articulation);
    EditReport clearLabel (const std::vector<DiscoverRow>& rows);
    struct ItemLabel { std::string family, role, articulation, evidence; bool overridden = false; };
    ItemLabel labelOf (const DiscoverRow& row);
    // L0c C6: the grouping inputs of Discover rows (index facts v2 + effective labels); rows that are not current are left out
    std::vector<organise::GroupItem> groupItems (const std::vector<DiscoverRow>& rows);
    // smart collections / saved searches: the rule is validated now AND on every later use
    bool saveSmartCollection (const std::string& name, const std::string& rule, std::string& error);
    bool saveSearch (const std::string& name, const std::string& rule, std::string& error);
    struct NamedRule { std::string name, rule; bool smart = false; };
    std::vector<NamedRule> smartCollections();
    std::vector<NamedRule> savedSearches();
    std::int64_t archivedHidden (const DiscoverFilter& f);      // items the filter matches that are hidden as archived
    // path labels in the index (a cache): rows whose lexicon version or path changed; returns rows labelled
    int relabel (int maxRows = 5000);

    // ---- N19 §6 C: failed publications retained at an export name -----------------------------------------------
    // Recorded with the actual path and reason; publicationStatus() reports such a path as NOT a valid export, so no
    // export listing, Load, drag or open may use it. Nothing removes it automatically. The portable single-file kit
    // (.dudukitz) is the default kit export; a collected folder is made only when explicitly chosen (Kit Builder, L0c).
    enum class KitExportFormat { PortableArchive, CollectedFolder };
    static constexpr KitExportFormat kDefaultKitExport = KitExportFormat::PortableArchive;
    struct PublicationStatus { bool invalid = false; std::string absPath, reason; };
    fs::Status recordFailedPublication (const std::string& rootId, const std::string& rel, const std::string& reason);
    PublicationStatus publicationStatus (const std::string& rootId, const std::string& rel);
    // true when a publish failed AND its content was left at the export name (the case that must be recorded)
    static bool retainedAtExportName (const fs::Status& s) { return ! s.ok && s.error == "publish_rollback_failed" && s.detail.find ("is NOT a valid export") != std::string::npos; }
    audition::Auditioner& auditioner() { return *auditioner_; }
    audition::Cache& auditionCache() { return *cache_; }

    fs::RootRegistry& registry() { return reg_; }
    fs::SafeWriter& writer() { return *writer_; }
    store::UserData& userData() { return ud_; }
    store::Index& index() { return idx_; }                // tests / diagnostics
    worker::WorkerPool& pool() { return *pool_; }
    // Test hook: runs after a new root's row is committed and before anything else (crash-consistency tests).
    std::function<void()> testAfterRootCommit;
    std::function<void()> testAfterSnapshot;      // test hook: after the bootstrap snapshot, before the writable open
    // WO-L-D15 test seams (inert unless a test sets them; product code never does):
    // testOpLog is told, in order, every operation open() performs in the data folder up to the first store writes:
    // create_folder, artefact_open / artefact_create / artefact_create_failed, data_lock_attempt, data_lock_held /
    // data_lock_refused, store_file_create, store_lock_attempt, store_lock_held / store_lock_refused, store_write
    // (userdata.sqlite, then index.sqlite)
    static std::function<void (const char*)> testOpLog;
    // testStartPause is called at named points of a start and may block there: "after_failed_create" (the artefact could
    // not be created, before the fallback re-observation), "after_store_created" (first start: userdata.sqlite exists,
    // StoreLock not yet taken), "after_store_lock" (first start: StoreLock held, nothing written into the store yet)
    static std::function<void (const char*)> testStartPause;
    std::uint64_t snapshotBudget = store::Db::kBootstrapBudget;
    const store::Db::Checkpoint& lastCheckpoint() const { return lastCheckpoint_; }
    const std::string& bootstrapWal() const { return bootWal_; }     // what the bootstrap snapshot recovered from the WAL

private:
    fs::Status addRoot (const std::string& path, fs::RootKind kind, const std::string& prefix, std::string* idOut = nullptr);
    std::string dataDir_, appDir_, exe_;
    fs::RootRegistry reg_;
    std::unique_ptr<fs::SafeWriter> writer_;
    std::unique_ptr<store::DataFolderLock> folderLock_;  // WO-L-D15: declared first: released last, when the session ends
    std::unique_ptr<store::StoreLock> storeLock_;  // declared first: released only after every store has closed
    store::UserData ud_;
    store::Index idx_;
    std::unique_ptr<worker::WorkerPool> pool_;
    store::Db discover_;                            // second, read-only connection: Discover reads while a scan writes
    store::Db counter_;                             // SLD-G2a: third, read-only connection: the asynchronous exact count
    std::mutex exactMu_;
    std::array<std::int64_t, 3> exactVer_ { -2, -2, -2 };
    std::map<std::size_t, std::pair<std::size_t, std::int64_t>> exactCache_;   // like countCache_, for counter_
    std::unique_ptr<audition::Cache> cache_;
    std::unique_ptr<audition::Auditioner> auditioner_;  // declared after pool_: destroyed before it
    std::unique_ptr<scan::ApplyRunner> applier_;        // declared after ud_/idx_: stopped and joined before they close
    std::function<void()> applyListener_;
    std::mutex scanMu_; scan::Scanner* activeScan_ = nullptr;
    std::atomic<bool> cancelRequested_ { false };
    std::vector<RootRow> failed_;
    std::string discoverWhere (const DiscoverFilter& f, std::vector<store::Value>& args, std::string* error = nullptr);
    struct ResolvedRow { std::int64_t id = 0; std::string pcmId, rootId, rel, state; };
    FactsUpgradeReport upgradeFactsImpl (int maxItems, std::function<void (int, int)> onProgress);
    DescribeReport describeImpl (int maxItems, std::function<void (int, int)> onProgress);
    bool ensureSimilarityIndex (std::string& error);
    std::vector<SimilarHit> similarHits (const similarity::Vec& v, std::int64_t excludePcmKey, int familyId, const SimilarQuery& q);
    std::mutex simMu_; similarity::Index simIndex_; bool simDirty_ = true;
    std::vector<std::string> simPcm_; std::map<std::string, int> simFamilies_;
    std::vector<int> simFamOf_;
    std::vector<std::string> simUnreadable_;                    // B3-17: stored descriptors that did not decode (dropped by the next describe)
    std::mutex cursorMu_; std::string describeCursor_, factsCursor_;   // B3-04: resumable passes (next run starts after these)                                 // B3-03: each key's EFFECTIVE family (your label first)
    std::string resolveRow (const DiscoverRow& shown, ResolvedRow& now);   // "" = still the row that was shown
    struct LocIdent { ResolvedRow now; std::string dir; std::int64_t vol = 0, hi = 0, lo = 0, size = 0, mt = 0, ct = 0; bool weak = false; std::string why; };
    std::string locIdentity (const DiscoverRow& shown, LocIdent& out);    // resolveRow + the index's identity values
    void checkLocations (std::vector<LocIdent>& items);                    // sets why per item ("" = passed)
    // runs fn(key) per passed item inside one user-data transaction, after re-reading the index identity (TOCTOU)
    EditReport locationEdit (const std::vector<DiscoverRow>& rows, const std::string& kind, bool protectBlocks,
                             const std::function<store::DbResult (const std::string& location)>& fn);
    bool userSet (const std::string& sql, const store::Row& args, std::string& jsonOut, std::string& error);
    static constexpr std::size_t kKeySetCacheBytes = 32u << 20;   // L-P2: cached key sets (counted against the UI budget)
    std::mutex countMu_; std::map<std::size_t, std::pair<std::size_t, std::int64_t>> countCache_; std::array<std::int64_t, 3> countVer_ { -1, -1, -1 };
    std::mutex keySetMu_; std::map<std::string, std::string> keySets_; std::size_t keySetBytes_ = 0;
    std::pair<std::int64_t, std::int64_t> keySetVer_ { -1, -1 };
    std::string organiseWhere (const DiscoverFilter& f, std::vector<store::Value>& args, std::string& error);   // rule + archive terms
    store::Db::Checkpoint lastCheckpoint_;
    std::string bootWal_;
    std::string startNote_;
    std::int64_t lastAutoChanges_ = -1;
    std::atomic<bool> closed_ { false }, scanRunning_ { false };
    std::thread scanThread_;
    std::mutex lifeMu_; std::condition_variable lifeCv_;
    fs::Status removeSourceImpl (const std::string& rootId);
    fs::Status deleteRootRows (const std::string& rootId, bool& interrupted);
    fs::Status deleteRootQuarantine (const std::string& rootId);
    mutable std::mutex closeMu_; CloseOutcome lastClose_; std::atomic<std::uint64_t> removalWalPeak_ { 0 }; bool walStop_ = false;
    std::atomic<bool> quitting_ { false };
    bool purgePaused_ = false;                      // G2S-10: the last leftover purge stopped before the end (reported)          // SLD-G2a-001 (G2S-02): set by requestStop()/close(); never cleared
    std::atomic<std::int64_t> removalBatchRows_ { 0 }; // last batch size of a removal (adaptive; tests/diagnostics)
    void purgeRemovedLeftovers();
    std::string removedRootsJson (bool* ok = nullptr);
    store::DbResult rebuildDuplicatesSafe();
    void dropRootFromDuplicates (const std::string& rootId);
    bool joinScan (int deadlineMs);
    std::vector<std::string> bootRoots_;          // complete root records seen by the bootstrap snapshot
};
} // namespace sld::app
