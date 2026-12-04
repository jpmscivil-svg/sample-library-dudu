// N20 bounded saves (design v2 4.3): see ApplyRunner.h
#include "ApplyRunner.h"

namespace sld::scan
{
ApplyRunner::ApplyRunner (store::UserData& ud, IndexFactory openIndex) : ud_ (ud), openIndex_ (std::move (openIndex))
{
    thread_ = std::thread ([this] { loop(); });
}

ApplyRunner::~ApplyRunner() { stop(); }

void ApplyRunner::request()
{
    { std::lock_guard<std::mutex> g (mu_); if (stopping_) return; requested_ = true; cancel_.store (false); }
    cv_.notify_all();
}

void ApplyRunner::setOnChange (std::function<void()> f) { std::lock_guard<std::mutex> g (mu_); onChange_ = std::move (f); }
void ApplyRunner::notify() { std::function<void()> f; { std::lock_guard<std::mutex> g (mu_); f = onChange_; } if (f) f(); }

void ApplyRunner::cancel() { cancel_.store (true); }

void ApplyRunner::stop()
{
    { std::lock_guard<std::mutex> g (mu_); stopping_ = true; requested_ = false; }
    cancel_.store (true);
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

ApplyRunner::Status ApplyRunner::status() const
{
    Status s;
    std::lock_guard<std::mutex> g (mu_);
    s.running = running_.load(); s.pending = requested_; s.done = done_.load(); s.total = total_.load();
    s.runs = runs_; s.error = error_; s.last = last_; s.phase = phase_.load(); s.paused = ! s.running && last_.cancelled;
    return s;
}

void ApplyRunner::loop()
{
    std::unique_ptr<store::Index> idx;               // owned by this thread: opened, used and closed here
    for (;;)
    {
        {
            std::unique_lock<std::mutex> g (mu_);
            cv_.wait (g, [this] { return requested_ || stopping_; });
            if (stopping_) break;
            requested_ = false;
            running_.store (true); done_.store (0); total_.store (0); phase_.store (0);
        }
        FollowReport rep; std::string err;
        if (! idx) { idx = openIndex_ (err); if (! idx && err.empty()) err = "index_unavailable"; }
        if (idx)
        {
            ApplyControl ctl = control;
            auto userCancel = control.cancelled;
            ctl.cancelled = [this, userCancel] { return cancel_.load() || (userCancel && userCancel()); };
            ctl.progress = [this] (std::int64_t d, std::int64_t t) { done_.store (d); total_.store (t); notify(); };
            ctl.phase = [this] (char p) { phase_.store (p); };
            if (auto r = applyIndexEvents (ud_, idx->db(), rep, ctl); ! r.ok) err = r.message;
        }
        {
            std::lock_guard<std::mutex> g (mu_);
            running_.store (false); ++runs_; error_ = err; last_ = rep; last_.error = err;
        }
        notify();
    }
    idx.reset();
}
} // namespace sld::scan
