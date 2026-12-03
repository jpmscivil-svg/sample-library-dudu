// N20 bounded saves (design v2 4.3): applies index events on ONE background thread, in bounded batches (Follow.h), so the
// UI stays responsive during large operations (R20-02/R20-05).
//  * Ownership: the thread has its OWN index connection (read only, opened on that thread and closed there); it shares
//    the user-data connection, whose every call and transaction is serialised by the connection's ownership lock
//    (Db::ownership). It never holds the user-data lock while it reads the index (each batch is planned first).
//  * Queue: a single coalescing request flag (bounded: any number of requests while busy is ONE more run).
//  * Cancellation / shutdown: checked between batches; a stopped run resumes from its last committed batch (the cursor is
//    durable). stop() joins the thread; the owner calls it before the stores close.
//  * Progress / errors: atomics and a mutex-guarded error string, read by the UI thread.
#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "Follow.h"

namespace sld::scan
{
class ApplyRunner
{
public:
    using IndexFactory = std::function<std::unique_ptr<store::Index> (std::string& error)>;
    ApplyRunner (store::UserData& ud, IndexFactory openIndex);
    ~ApplyRunner();
    ApplyRunner (const ApplyRunner&) = delete;
    ApplyRunner& operator= (const ApplyRunner&) = delete;

    void request();                 // apply whatever is pending (coalesced)
    void cancel();                  // stop the current run between batches; resumes at the next request()
    void stop();                    // cancel and join (idempotent); no request is accepted afterwards
    struct Status
    {
        bool running = false, pending = false;
        std::int64_t done = 0, total = 0;
        int runs = 0;
        char phase = 0;             // 'R' replaced files, 'A' ambiguous moves, 'M' moves (of the scan being applied)
        bool paused = false;        // the last run was cancelled between batches; the rest is pending (resumes on request)
        std::string error;          // of the last run ("" = none)
        FollowReport last;          // totals of the last finished run
    };
    Status status() const;
    void setOnChange (std::function<void()> f);   // called on the runner thread after each batch and at the end of a run
    ApplyControl control;           // targetMs / test hooks (set before the first request)

private:
    void loop();
    store::UserData& ud_;
    IndexFactory openIndex_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool requested_ = false, stopping_ = false;
    std::atomic<bool> cancel_ { false }, running_ { false };
    std::atomic<std::int64_t> done_ { 0 }, total_ { 0 };
    std::atomic<char> phase_ { 0 };
    int runs_ = 0;
    std::string error_;
    FollowReport last_;
    std::function<void()> onChange_;   // guarded by mu_ (N20 R21-07); the runner calls a copy
    void notify();
    std::thread thread_;
};
} // namespace sld::scan
