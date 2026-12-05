#include "AsyncCount.h"
#include <chrono>

namespace sld::app
{
AsyncCounter::AsyncCounter (AppModel& m, std::function<void (const Result&)> onResult) : m_ (m), cb_ (std::move (onResult))
{
    t_ = std::thread ([this] { loop(); });
}

AsyncCounter::~AsyncCounter()
{
    { std::lock_guard<std::mutex> g (mu_); stop_ = true; pending_.reset(); ++gen_; cancelRunning_.store (true); }
    cv_.notify_all();
    if (t_.joinable()) t_.join();
}

std::uint64_t AsyncCounter::request (const AppModel::DiscoverFilter& f)
{
    std::lock_guard<std::mutex> g (mu_);
    const auto gen = ++gen_;
    if (pending_) ++stats_.dropped;                          // the waiting request is superseded before it started
    pending_ = std::make_pair (gen, f);
    cancelRunning_.store (true);                             // the running count (an older generation) stops
    ++stats_.requested;
    cv_.notify_all();
    return gen;
}

void AsyncCounter::cancel()
{
    std::lock_guard<std::mutex> g (mu_);
    if (pending_) { pending_.reset(); ++stats_.dropped; }
    ++gen_;                                                  // whatever is running is no longer wanted
    cancelRunning_.store (true);
    cv_.notify_all();
}

bool AsyncCounter::quiesce (int ms)
{
    cancel();
    std::unique_lock<std::mutex> g (mu_);
    return cv_.wait_for (g, std::chrono::milliseconds (std::max (0, ms)), [this] { return ! busy_ && ! pending_; });
}

AsyncCounter::Stats AsyncCounter::stats() const { std::lock_guard<std::mutex> g (mu_); return stats_; }
bool AsyncCounter::busy() const { std::lock_guard<std::mutex> g (mu_); return busy_; }

void AsyncCounter::loop()
{
    std::unique_lock<std::mutex> g (mu_);
    for (;;)
    {
        cv_.wait (g, [this] { return stop_ || pending_.has_value(); });
        if (stop_) return;
        auto [gen, f] = std::move (*pending_);
        pending_.reset();
        cancelRunning_.store (false);                       // under mu_: a request that arrives later sets it again
        busy_ = true; ++stats_.started;
        g.unlock();
        Result r; r.gen = gen;
        const auto t0 = std::chrono::steady_clock::now();
        for (;;)
        {
            ++r.attempts;
            r.count = m_.countExact (f, &cancelRunning_);
            if (r.count.state != AppModel::ExactCount::Stale || r.attempts >= kMaxAttempts || gen != gen_.load()) break;
            { std::lock_guard<std::mutex> s (mu_); ++stats_.retried; }
            // G2N-06: a short, cancellable pause before counting again (the data is changing; 50, 100 ms)
            for (int w = 0; w < 10 * r.attempts && ! cancelRunning_.load(); ++w) std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        r.ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        const bool wanted = gen == gen_.load() && r.count.state != AppModel::ExactCount::Cancelled;
        if (wanted && cb_) cb_ (r);                         // outside the lock: the callback may request again
        g.lock();
        busy_ = false;
        if (wanted) ++stats_.delivered; else ++stats_.dropped;
        if (r.count.state == AppModel::ExactCount::Cancelled) ++stats_.interrupted;
        cv_.notify_all();
    }
}
} // namespace sld::app
