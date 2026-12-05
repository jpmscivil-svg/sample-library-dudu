// Host side of the worker boundary (N01 §3, owner budget C: at most 2 workers in total, 512 MB each).
//  Windows: restricted token (DISABLE_MAX_PRIVILEGE) at Low integrity, Job Object (job memory limit, kill-on-close,
//           active-process limit 1, no breakaway, UI restrictions), handle list = the two IPC pipes only.
//  Linux (CI only): fork/exec with PDEATHSIG + NO_NEW_PRIVS; the memory limit is enforced by RSS polling and kill.
// A Job Object limits resources only; it is not described as a sandbox.
#pragma once
#include "Ipc.h"
#include "util/MiniJson.h"
#include "fs/SafeWriter.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace sld::worker
{
struct WorkerLimits
{
    std::uint64_t memoryBytes = 512ull << 20;
    int stallMs = 30000;      // fingerprint/hash watchdog: no progress for this long -> kill
    std::size_t maxQueuedBytes = 32u << 20;   // N09 SLD-G1a-006: unread frames held by the host, all together
    std::uint64_t maxStaleFrames = 10000;     // frames for other request ids during one call
    int sendTimeoutMs = 5000;                 // a request not fully delivered by then -> the worker is killed
};

struct CallResult
{
    enum Kind { Ok, Error, Crashed, Limit, Stalled, Timeout, Protocol, Unavailable } kind = Unavailable;
    mj::Value result;          // Ok: the result object
    std::string detail;        // Error: worker error code; others: diagnostic
    int exitCode = 0;
    bool fatal() const { return kind == Crashed || kind == Limit || kind == Stalled || kind == Timeout || kind == Protocol; }
};
const char* kindName (CallResult::Kind k);

class Worker
{
public:
    // exePath: the product exe (or the test worker). role: scan | audition | render. scratchDir: Low-labelled, writable.
    static std::unique_ptr<Worker> spawn (const std::string& exePath, const std::string& role, const WorkerLimits& lim,
                                          const std::string& scratchDir, std::string& error);
    ~Worker();

    // Sends one request and waits for its result. totalTimeoutMs = 0 means no total limit (only the stall watchdog).
    // cancel (optional): when it becomes true the worker is killed and the call returns Timeout with detail "cancelled"
    CallResult call (mj::Value request, int totalTimeoutMs = 0, const std::atomic<bool>* cancel = nullptr);
    // Sends a request without waiting (tests use this to provoke a concurrent writer while the worker holds a file).
    bool post (mj::Value request, std::int64_t& idOut);
    CallResult wait (std::int64_t id, int totalTimeoutMs = 0, bool returnOnFirstNonProgress = false, const std::atomic<bool>* cancel = nullptr);

    bool alive();
    bool busy() const { return busy_; }
    void kill();
    int pid() const { return pid_; }
    const std::string& role() const { return role_; }

private:
    Worker() = default;
    void readerLoop();
    bool exited (int& code, bool& signalled);
    std::uint64_t residentBytes();

    std::string role_;
    WorkerLimits lim_;
    int pid_ = 0;
    std::int64_t nextId_ = 1;
    bool dead_ = false;
#ifdef _WIN32
    void* process_ = nullptr; void* job_ = nullptr;
#endif
    PipeHandle toChild_ {}, fromChild_ {};
    std::thread reader_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::string> frames_;
    bool readerDone_ = false, queueOverflow_ = false;
    std::size_t queuedBytes_ = 0;
    ReadStatus readerStatus_ = ReadStatus::Ok;
    std::atomic<bool> busy_ { false };   // N20 R1-17: read under the pool mutex, written by the caller thread
    bool sendTimedOut_ = false;
    int reapedCode_ = 0; bool reaped_ = false, reapedSignalled_ = false;
};

// Global cap on worker processes (owner budget: 2 in total, any roles).
// Scratch (N09 SLD-G1a-002): each worker gets a NEW private directory created handle-relative inside the data root by
// SafeWriter (never by path, links refused, an existing name refused), labelled Low through the verified handle on
// Windows; it is removed again (identity-checked, links never followed) when the worker is retired.
// N20 R1-10: the largest memory any worker of this process has used (Windows: job peak at the end of each worker;
// POSIX: resident set sampled while waiting for results)
void notePeak (std::uint64_t bytes);
std::uint64_t peakWorkerBytes();

class WorkerPool
{
public:
    static constexpr int kMaxWorkersTotal = 2;
    WorkerPool (std::string exePath, const fs::SafeWriter* writer = nullptr, std::string dataRootId = {}, WorkerLimits lim = {},
                int maxWorkers = kMaxWorkersTotal);
    ~WorkerPool();
    // Returns a live, idle worker for the role, spawning one if under the cap; nullptr if the cap is reached or the
    // role's worker is busy with another call (N09 SLD-G1a-006: one caller per worker at a time).
    Worker* get (const std::string& role, std::string& error);
    void retire (Worker* w);   // kill + remove (after a fatal result)
    int liveCount();
    int maxWorkers() const { return max_; }
    std::string scratchOf (const Worker* w) const;

    // L0b (N11/N12 G1b entry constraint): an EXCLUSIVE lease of one worker for concurrent callers (the scanner's
    // identification threads). Thread-safe; at most maxWorkers() workers in total; a leased worker is never handed to
    // another caller, never reaped and never retired by anyone but its holder. serial() names the worker instance the
    // lease was granted on (a respawned worker gets a new serial).
    class Lease
    {
    public:
        Lease() = default;
        Lease (Lease&& o) noexcept { *this = std::move (o); }
        Lease& operator= (Lease&& o) noexcept;
        Lease (const Lease&) = delete;
        Lease& operator= (const Lease&) = delete;
        ~Lease();
        Worker* get() const { return w_; }
        explicit operator bool() const { return w_ != nullptr; }
        std::uint64_t serial() const { return serial_; }
        void retire();                 // after a fatal result: kill and remove; the lease becomes empty
    private:
        friend class WorkerPool;
        WorkerPool* pool_ = nullptr; Worker* w_ = nullptr; std::uint64_t serial_ = 0;
    };
    Lease lease (const std::string& role, std::string& error, int waitMs = 0);

private:
    struct Slot { std::unique_ptr<Worker> w; std::string scratchRel, scratchAbs, scratchToken; fs::FileIdentity scratchId; bool viaLease = false;   // created by lease(): may be evicted when idle (get() hands out raw pointers: never evicted)
        bool leased = false; std::uint64_t serial = 0; };
    // N20 R3-03: get()-made workers found dead while idle. They are never handed out again, but the objects are kept
    // until the pool ends (N20 R5-05: never earlier), so a raw pointer a caller may still hold stays valid (its calls fail).
    std::vector<std::unique_ptr<Worker>> deadIdle_;
    void cleanup (Slot& s);
    void release (Worker* w, bool retire);
    void reapLocked();
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::uint64_t serials_ = 0;
    std::string exe_;
    const fs::SafeWriter* writer_;
    std::string dataRoot_;
    WorkerLimits lim_;
    int max_;
    int priorityWaiting_ = 0;
    std::int64_t auditionUsedAt_ = -1;   // N20 R1-17: ms; while recent, other roles leave one slot for audition   // L0b WP5: waiting "audition" leases go before any other role
    int counter_ = 0;
    std::vector<Slot> workers_;
};
void warmSpawnerForTests();   // tests only: the process-wide spawner thread (never destroyed) is started now
} // namespace sld::worker
