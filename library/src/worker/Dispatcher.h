// Runs one untrusted-file operation through the worker pool with quarantine (N01 §3):
//  * a crash, limit breach, watchdog kill or protocol violation quarantines the item, keyed by FsInstanceId + size +
//    LastWrite; the worker is retired and a fresh one is spawned for the next item;
//  * a quarantined item is skipped while its key is unchanged, retried automatically when size or LastWrite change,
//    and retried on request via release().
#pragma once
#include "WorkerHost.h"
#include "store/Db.h"
#include "util/Platform.h"

namespace sld::worker
{
class Quarantine
{
public:
    explicit Quarantine (store::Db& indexDb) : db_ (indexDb) {}
    // true if the item is quarantined with exactly this key (same size + LastWrite)
    bool isQuarantined (const plat::FileStat& st, std::string* reason = nullptr);
    void add (const plat::FileStat& st, const std::string& location, const std::string& op, const std::string& reason, const std::string& detail);
    void release (const plat::FileStat& st);
    std::int64_t count();
private:
    store::Db& db_;
};

struct ItemResult
{
    enum Status { Done, WorkerError, Quarantined, Skipped, NoWorker, NotARegularFile } status = NoWorker;
    CallResult call;
    std::string detail;
};

class Dispatcher
{
public:
    Dispatcher (WorkerPool& pool, Quarantine& q) : pool_ (pool), q_ (q) {}
    // op: "hash" | "preflight" (role scan). location is recorded with the quarantine entry.
    ItemResult run (const std::string& op, const std::string& path, const std::string& location, int totalTimeoutMs = 0);
private:
    WorkerPool& pool_;
    Quarantine& q_;
};
} // namespace sld::worker
