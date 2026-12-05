// SLD-G2a (N25): the Discover view's exact count, computed in the background. A request is bound to its filter and to a
// generation; a newer request supersedes it (the running count is interrupted, at most one request waits: coalesced and
// bounded); cancelled or superseded results are never delivered. A count that the data changed under is retried
// (kMaxAttempts) and then delivered as Stale - never as exact. The page itself is fetched by the caller at once; it
// never waits for the count. Synthetic or owner data alike: only AppModel reads (no file is opened here).
#pragma once
#include "AppModel.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace sld::app
{
class AsyncCounter
{
public:
    struct Result { std::uint64_t gen = 0; AppModel::ExactCount count; double ms = 0; int attempts = 0; };
    static constexpr int kMaxAttempts = 3;
    // onResult runs on the counting thread (a UI hands it to its message thread and checks gen there)
    AsyncCounter (AppModel& m, std::function<void (const Result&)> onResult);
    ~AsyncCounter();                                         // cancels and joins
    std::uint64_t request (const AppModel::DiscoverFilter& f);
    void cancel();                                           // pending dropped, running interrupted, nothing delivered
    bool quiesce (int ms);                                   // cancel + wait (bounded) until idle; false = still busy
    std::uint64_t latest() const { return gen_.load(); }
    // counters for tests and the bench
    struct Stats { std::uint64_t requested = 0, started = 0, delivered = 0, dropped = 0, retried = 0, interrupted = 0; };
    Stats stats() const;
    bool busy() const;                                       // a count is running now
    AsyncCounter (const AsyncCounter&) = delete;
    AsyncCounter& operator= (const AsyncCounter&) = delete;
private:
    void loop();
    AppModel& m_;
    std::function<void (const Result&)> cb_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::optional<std::pair<std::uint64_t, AppModel::DiscoverFilter>> pending_;
    std::atomic<std::uint64_t> gen_ { 0 };
    std::atomic<bool> cancelRunning_ { false };
    bool stop_ = false, busy_ = false;
    Stats stats_;
    std::thread t_;
};
} // namespace sld::app
