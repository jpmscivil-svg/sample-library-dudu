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

// N09 SLD-G1a-008: workers are given {root, root_id, rel}, never a bare path: they open the file beneath the root by
// handles. The host derives rel from a path the registry has LOCATED inside a registered root (by identity); a path
// that is not lexically beneath that root's registered path is refused (the worker would refuse links anyway).
bool sourceRef (const fs::RootRegistry& reg, const std::string& path, mj::Value& req, std::string& error);
// Same for an explicit directory (tests, single-folder tools): the directory acts as the root.
mj::Value sourceRefIn (const std::string& dirPath, const std::string& rel);

struct ItemResult
{
    enum Status { Done, WorkerError, Quarantined, Skipped, NoWorker, NotARegularFile } status = NoWorker;
    CallResult call;
    std::string detail;
    bool retriedAfterCrash = false;   // N20 R3-03: the first worker crashed; the result is from a fresh one
};

class Dispatcher
{
public:
    Dispatcher (WorkerPool& pool, Quarantine& q, const fs::RootRegistry& reg) : pool_ (pool), q_ (q), reg_ (reg) {}
    // op: "hash" | "preflight" (role scan). location is recorded with the quarantine entry.
    ItemResult run (const std::string& op, const std::string& path, const std::string& location, int totalTimeoutMs = 0);
private:
    WorkerPool& pool_;
    Quarantine& q_;
    const fs::RootRegistry& reg_;
};
} // namespace sld::worker
