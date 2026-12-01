// Host side of the worker boundary (N01 §3, owner budget C: at most 2 workers in total, 512 MB each).
//  Windows: restricted token (DISABLE_MAX_PRIVILEGE) at Low integrity, Job Object (job memory limit, kill-on-close,
//           active-process limit 1, no breakaway, UI restrictions), handle list = the two IPC pipes only.
//  Linux (CI only): fork/exec with PDEATHSIG + NO_NEW_PRIVS; the memory limit is enforced by RSS polling and kill.
// A Job Object limits resources only; it is not described as a sandbox.
#pragma once
#include "Ipc.h"
#include "util/MiniJson.h"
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
    CallResult call (mj::Value request, int totalTimeoutMs = 0);
    // Sends a request without waiting (tests use this to provoke a concurrent writer while the worker holds a file).
    bool post (mj::Value request, std::int64_t& idOut);
    CallResult wait (std::int64_t id, int totalTimeoutMs = 0, bool returnOnFirstNonProgress = false);

    bool alive();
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
    bool readerDone_ = false;
    ReadStatus readerStatus_ = ReadStatus::Ok;
    int reapedCode_ = 0; bool reaped_ = false, reapedSignalled_ = false;
};

// Global cap on worker processes (owner budget: 2 in total, any roles).
class WorkerPool
{
public:
    static constexpr int kMaxWorkersTotal = 2;
    WorkerPool (std::string exePath, std::string scratchRoot, WorkerLimits lim = {}, int maxWorkers = kMaxWorkersTotal);
    // Returns a live worker for the role, spawning one if under the cap; nullptr if the cap is reached by other roles.
    Worker* get (const std::string& role, std::string& error);
    void retire (Worker* w);   // kill + remove (after a fatal result)
    int liveCount();
    int maxWorkers() const { return max_; }

private:
    std::string exe_, scratchRoot_;
    WorkerLimits lim_;
    int max_;
    std::vector<std::unique_ptr<Worker>> workers_;
};

// Creates <dataRoot>/scratch/<name> and gives it a Low mandatory label (Windows) so a Low-integrity worker can write it.
bool makeScratchDir (const std::string& dir, std::string& error);
} // namespace sld::worker
