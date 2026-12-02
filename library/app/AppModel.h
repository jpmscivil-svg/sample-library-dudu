// The library session behind the shell: roots (data / assets / sources / exports), the two stores and the worker pool.
// Portable by default: the data root is "<folder of the exe>/Sample Library Dudu Data" unless --data <dir> is given.
#pragma once
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "worker/WorkerHost.h"
#include <functional>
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
    // Opens (creating if needed) the data root and the stores, then re-registers the saved roots.
    bool open (const std::string& dataDir, const std::string& exePath, std::string& error);
    std::string dataDir() const { return dataDir_; }
    std::string appDir() const { return appDir_; }

    fs::Status addSource (const std::string& path);
    fs::Status setAssets (const std::string& path);    // must be outside the app folder and the data root
    fs::Status addExport (const std::string& path);
    std::vector<RootRow> roots();
    std::string backup (std::string& error);           // returns the backup file (relative to the data root)
    std::string workerStatus();                         // selfcheck of a scan worker, one line

    fs::RootRegistry& registry() { return reg_; }
    fs::SafeWriter& writer() { return *writer_; }
    store::UserData& userData() { return ud_; }
    worker::WorkerPool& pool() { return *pool_; }
    // Test hook: runs after a new root's row is committed and before anything else (crash-consistency tests).
    std::function<void()> testAfterRootCommit;
    std::function<void()> testAfterSnapshot;      // test hook: after the bootstrap snapshot, before the writable open
    std::uint64_t snapshotBudget = store::Db::kBootstrapBudget;
    const store::Db::Checkpoint& lastCheckpoint() const { return lastCheckpoint_; }
    const std::string& bootstrapWal() const { return bootWal_; }     // what the bootstrap snapshot recovered from the WAL

private:
    fs::Status addRoot (const std::string& path, fs::RootKind kind, const std::string& prefix);
    std::string dataDir_, appDir_, exe_;
    fs::RootRegistry reg_;
    std::unique_ptr<fs::SafeWriter> writer_;
    std::unique_ptr<store::StoreLock> storeLock_;  // declared first: released only after every store has closed
    store::UserData ud_;
    store::Index idx_;
    std::unique_ptr<worker::WorkerPool> pool_;
    std::vector<RootRow> failed_;
    store::Db::Checkpoint lastCheckpoint_;
    std::string bootWal_;
    std::vector<std::string> bootRoots_;          // complete root records seen by the bootstrap snapshot
};
} // namespace sld::app
