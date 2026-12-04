#include "Audition.h"
#include "util/Base64.h"
#include "util/MiniJson.h"
#include "util/Platform.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace sld::audition
{
// ------------------------------------------------------------------------------------------------------------- Cache
namespace { constexpr std::size_t kEntryOverhead = 256; }   // key, list/map nodes, control block (N20 R1-16)

ChunkPtr Cache::get (const std::string& h, std::int64_t start)
{
    std::lock_guard<std::mutex> g (m_);
    const auto it = map_.find ({ h, start });
    if (it == map_.end()) { ++stats_.misses; return nullptr; }
    lru_.splice (lru_.begin(), lru_, it->second);
    ++stats_.hits;
    return it->second->second;
}

void Cache::put (const std::string& h, std::int64_t start, ChunkPtr c)
{
    if (! c || h.empty()) return;
    std::lock_guard<std::mutex> g (m_);
    const Key k { h, start };
    // N20 R1-16/R2-08: an entry costs its samples, its key twice (list + map) and the node/control-block overhead
    auto cost = [] (const Key& key, const ChunkPtr& x) { return x->bytes() + 2 * key.first.size() + kEntryOverhead; };
    if (const auto it = map_.find (k); it != map_.end()) { bytes_ -= cost (it->first, it->second->second); lru_.erase (it->second); map_.erase (it); }
    if (cost (k, c) > budget_) return;                    // never holds more than its budget, even for one chunk
    const auto add = cost (k, c);
    lru_.emplace_front (k, std::move (c)); map_[k] = lru_.begin(); bytes_ += add;
    while (bytes_ > budget_ && ! lru_.empty())
    {
        bytes_ -= cost (lru_.back().first, lru_.back().second); map_.erase (lru_.back().first); lru_.pop_back(); ++stats_.evictions;
    }
}

void Cache::setBudget (std::size_t budgetBytes)
{
    // L0c C5: the kit preview carves its bytes out of the owner's 256 MB audition budget; evicts down to the new budget
    std::lock_guard<std::mutex> g (m_);
    budget_ = budgetBytes;
    auto cost = [] (const Key& key, const ChunkPtr& x) { return x->bytes() + 2 * key.first.size() + kEntryOverhead; };
    while (bytes_ > budget_ && ! lru_.empty())
    {
        bytes_ -= cost (lru_.back().first, lru_.back().second); map_.erase (lru_.back().first); lru_.pop_back(); ++stats_.evictions;
    }
}

// -------------------------------------------------------------------------------------------------------- Auditioner
Auditioner::Auditioner (worker::WorkerPool& pool, Cache& cache) : pool_ (pool), cache_ (cache)
{
    prefetcher_ = std::thread ([this] { prefetchLoop(); });
}

Auditioner::~Auditioner()
{
    { std::lock_guard<std::mutex> g (pm_); stop_ = true; pending_.clear(); }
    pcv_.notify_all();
    prefetcher_.join();
}

std::string cacheKey (const Item& it)
{   // N20 R1-16: the decoded audio belongs to THIS file as indexed (identity, size, LastWrite), not to every file with
    // the same recorded hash - a same-size edit with times put back can never be served for a duplicate elsewhere
    return it.contentHash + "|" + std::to_string (it.fileId.volume) + ":" + std::to_string (it.fileId.idHigh) + ":" + std::to_string (it.fileId.idLow)
         + "|" + std::to_string (it.size) + "|" + std::to_string (it.mtimeNs);
}

Fetch Auditioner::fetch (const Item& it, std::int64_t start, int frames, int waitMs)
{
    const auto t0 = std::chrono::steady_clock::now();
    auto done = [&] (Fetch f) { f.ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count(); return f; };
    if (auto c = cache_.get (cacheKey (it), start)) { Fetch f; f.status = Fetch::Ok; f.chunk = std::move (c); f.fromCache = true; return done (f); }
    std::string err;
    auto lease = pool_.lease ("audition", err, waitMs);
    if (! lease) { Fetch f; f.status = Fetch::Busy; f.detail = err; return done (f); }
    mj::Value q = mj::Value::object(), rid = mj::Value::object();
    q.set ("op", mj::Value::string ("audition_decode"));
    q.set ("root", mj::Value::string (it.rootPath));
    rid.set ("volume", mj::Value::integer ((std::int64_t) it.rootIdentity.volume));
    rid.set ("id_hi", mj::Value::integer ((std::int64_t) it.rootIdentity.idHigh));
    rid.set ("id_lo", mj::Value::integer ((std::int64_t) it.rootIdentity.idLow));
    q.set ("root_id", rid);
    q.set ("rel", mj::Value::string (it.rel));
    q.set ("start", mj::Value::integer (start));
    q.set ("frames", mj::Value::integer (frames));
    const auto r = lease.get()->call (q, 15000);
    Fetch f;
    if (r.kind == worker::CallResult::Error)
    {
        f.detail = r.detail;
        f.status = r.detail.rfind ("not_playable", 0) == 0 ? Fetch::NotPlayable : r.detail == "busy" ? Fetch::Busy
                 : r.detail == "missing" || r.detail == "not_found" ? Fetch::Changed : Fetch::Failed;
        return done (f);
    }
    if (r.kind != worker::CallResult::Ok) { lease.retire(); f.detail = std::string (worker::kindName (r.kind)) + " " + r.detail; return done (f); }
    const auto& v = r.result;
    // bind to the request and to the indexed file
    const auto& echo = v.get ("root_id"); const auto& fsm = v.get ("fs");
    if (v.get ("rel").type != mj::Type::String || v.get ("rel").s != it.rel || echo.type != mj::Type::Object
        || (std::uint64_t) echo.get ("volume").i != it.rootIdentity.volume || (std::uint64_t) echo.get ("id_hi").i != it.rootIdentity.idHigh
        || (std::uint64_t) echo.get ("id_lo").i != it.rootIdentity.idLow)
    { lease.retire(); f.detail = "result_not_for_this_request"; return done (f); }
    const fs::FileIdentity got { (std::uint64_t) fsm.get ("volume").i, (std::uint64_t) fsm.get ("id_hi").i, (std::uint64_t) fsm.get ("id_lo").i };
    if (got != it.fileId || (std::uint64_t) fsm.get ("size").i != it.size || fsm.get ("mtime_ns").i != it.mtimeNs || ! v.get ("stable").b)
    { f.status = Fetch::Changed; f.detail = "the file is no longer the indexed one (rescan)"; return done (f); }
    auto c = std::make_shared<Chunk>();
    c->rate = v.get ("rate").type == mj::Type::Real ? v.get ("rate").d : (double) v.get ("rate").i;
    c->channels = (int) v.get ("channels").i; c->totalFrames = v.get ("total_frames").i; c->start = v.get ("start").i;
    c->frames = (int) v.get ("frames").i; c->sanitized = v.get ("sanitized").i;
    std::string bytes;
    if (c->start != start || c->channels < 1 || c->channels > 2 || c->frames < 0 || c->frames > frames || c->rate < 1000 || c->rate > 768000
        || ! b64::decode (v.get ("pcm").s, bytes) || bytes.size() != (size_t) c->frames * (size_t) c->channels * 4)
    { lease.retire(); f.detail = "bad_audition_result"; return done (f); }
    c->pcm.resize ((size_t) c->frames * (size_t) c->channels);
    for (size_t i = 0; i < c->pcm.size(); ++i)
    {
        std::uint32_t u = 0; for (int b = 0; b < 4; ++b) u |= (std::uint32_t) (unsigned char) bytes[i * 4 + (size_t) b] << (8 * b);
        float x; std::memcpy (&x, &u, 4); c->pcm[i] = std::isfinite (x) ? std::clamp (x, -1.0f, 1.0f) : 0.0f;   // never trust, even after the worker
    }
    cache_.put (cacheKey (it), start, c);
    f.status = Fetch::Ok; f.chunk = std::move (c);
    return done (f);
}

void Auditioner::prefetch (const std::vector<Item>& items)
{
    { std::lock_guard<std::mutex> g (pm_); pending_.assign (items.begin(), items.end()); }
    pcv_.notify_all();
}

void Auditioner::cancelPrefetch() { std::lock_guard<std::mutex> g (pm_); pending_.clear(); }

void Auditioner::prefetchLoop()
{
    for (;;)
    {
        Item it;
        {
            std::unique_lock<std::mutex> g (pm_);
            pcv_.wait (g, [&] { return stop_ || ! pending_.empty(); });
            if (stop_) return;
            it = pending_.front(); pending_.pop_front();
        }
        if (! cache_.get (cacheKey (it), 0)) fetch (it, 0, kFirstChunkFrames, 0);   // never waits for a worker: a prefetch yields
    }
}

// -------------------------------------------------------------------------------------------------------------- Ring
Ring::Ring (std::size_t frames) : buf_ (frames * 2), cap_ (frames) {}
std::size_t Ring::readable() const { return w_.load (std::memory_order_acquire) - r_.load (std::memory_order_acquire); }
std::size_t Ring::writable() const { return cap_ - readable(); }
std::size_t Ring::push (const float* lr, std::size_t n)
{
    const auto w = w_.load (std::memory_order_relaxed), r = r_.load (std::memory_order_acquire);
    n = std::min (n, cap_ - (w - r));
    for (std::size_t i = 0; i < n; ++i) { const auto k = (w + i) % cap_; buf_[2 * k] = lr[2 * i]; buf_[2 * k + 1] = lr[2 * i + 1]; }
    w_.store (w + n, std::memory_order_release);
    return n;
}
std::size_t Ring::pop (float* lr, std::size_t n)
{
    const auto r = r_.load (std::memory_order_relaxed), w = w_.load (std::memory_order_acquire);
    n = std::min (n, w - r);
    for (std::size_t i = 0; i < n; ++i) { const auto k = (r + i) % cap_; lr[2 * i] = buf_[2 * k]; lr[2 * i + 1] = buf_[2 * k + 1]; }
    r_.store (r + n, std::memory_order_release);
    return n;
}
void Ring::reset() { r_.store (w_.load (std::memory_order_acquire), std::memory_order_release); }

// ------------------------------------------------------------------------------------------------------------ Player
Player::Player (Auditioner& a, std::size_t ringFrames) : a_ (a), ring_ (ringFrames)
{
    status_.state = "idle";
    feeder_ = std::thread ([this] { feedLoop(); });
}

Player::~Player()
{
    { std::lock_guard<std::mutex> g (m_); quit_ = true; ++generation_; }
    cv_.notify_all();
    feeder_.join();
}

void Player::prepare (double deviceRate, int maxBlock)
{
    deviceRate_.store (deviceRate > 0 ? deviceRate : 48000);   // N20 R20-03 (the unused scratch buffer is gone)
    (void) maxBlock;
}

void Player::play (const Item& item)
{
    { std::lock_guard<std::mutex> g (m_); next_ = item; haveNext_ = true; ++generation_; status_ = {}; status_.state = "loading"; }
    playing_.store (false); flush_.store (true);
    cv_.notify_all();
}

void Player::stop()
{
    { std::lock_guard<std::mutex> g (m_); haveNext_ = false; ++generation_; status_.state = "stopped"; }
    playing_.store (false); flush_.store (true);
    cv_.notify_all();
}

Player::Status Player::status() const
{
    std::lock_guard<std::mutex> g (m_);
    auto s = status_; s.framesPlayed = framesPlayed_.load();
    if (s.state == "ending" && ! playing_.load()) s.state = "ended";
    return s;
}

void Player::render (float* const* out, int numChannels, int n)
{
    if (flush_.load (std::memory_order_acquire))
    {
        ring_.reset(); pos_ = 1.0; prev_[0] = prev_[1] = cur_[0] = cur_[1] = 0.0f;
        flush_.store (false, std::memory_order_release);
    }
    int i = 0;
    if (playing_.load (std::memory_order_acquire))
    {
        const double ratio = ratio_.load (std::memory_order_relaxed);
        const float g = gain.load (std::memory_order_relaxed);
        for (; i < n; ++i)
        {
            bool starved = false;
            while (pos_ >= 1.0)
            {
                float fr[2];
                if (ring_.pop (fr, 1) == 1) { prev_[0] = cur_[0]; prev_[1] = cur_[1]; cur_[0] = fr[0]; cur_[1] = fr[1]; pos_ -= 1.0; framesPlayed_.fetch_add (1, std::memory_order_relaxed); }
                else { starved = true; break; }
            }
            if (starved)
            {
                if (ended_.load (std::memory_order_acquire)) playing_.store (false, std::memory_order_release);
                break;                                                         // underrun or end: silence for the rest
            }
            const float t = (float) pos_;
            const float l = (prev_[0] + (cur_[0] - prev_[0]) * t) * g, r = (prev_[1] + (cur_[1] - prev_[1]) * t) * g;
            if (numChannels == 1) out[0][i] = 0.5f * (l + r);
            else if (numChannels >= 2) { out[0][i] = l; out[1][i] = r; }
            pos_ += ratio;
        }
    }
    for (int c = 0; c < numChannels; ++c)
        for (int k = (c < 2 ? i : 0); k < n; ++k) out[c][k] = 0.0f;
}

void Player::feedLoop()
{
    std::vector<float> lr;
    for (;;)
    {
        Item it; std::uint64_t gen = 0;
        {
            std::unique_lock<std::mutex> g (m_);
            cv_.wait (g, [&] { return quit_ || haveNext_; });
            if (quit_) return;
            it = next_; haveNext_ = false; gen = generation_;
        }
        auto current = [&] { std::lock_guard<std::mutex> g (m_); return ! quit_ && gen == generation_; };
        // drop everything already queued (including the tail of the previous item, pushed by this same thread before
        // it saw the new generation). The audio thread acknowledges; with no audio callback running, the feeder drains.
        // N20 R1-15: only the CONSUMER (audio thread) moves the read index. Without an audio callback nothing is heard
        // anyway: the feeder waits (still cancellable by a newer play/stop) instead of resetting the ring itself.
        flush_.store (true);
        while (flush_.load() && current()) std::this_thread::sleep_for (std::chrono::milliseconds (1));
        if (! current()) continue;
        ended_.store (false);
        std::int64_t start = 0; bool first = true;
        while (current())
        {
            const int want = first ? kFirstChunkFrames : kChunkFrames;
            const auto f = a_.fetch (it, start, want);
            if (f.status != Fetch::Ok)
            {
                std::lock_guard<std::mutex> g (m_);
                if (gen == generation_) { status_.state = f.status == Fetch::Changed ? "changed" : f.status == Fetch::NotPlayable ? "not playable" : f.status == Fetch::Busy ? "busy" : "failed"; status_.detail = f.detail; }
                playing_.store (false);
                break;
            }
            const auto& c = *f.chunk;
            if (first)
            {
                ratio_.store (c.rate / deviceRate_.load());
                std::lock_guard<std::mutex> g (m_);
                if (gen == generation_) { status_.state = "playing"; status_.firstChunkMs = f.ms; status_.fromCache = f.fromCache; }
            }
            lr.resize ((size_t) c.frames * 2);
            for (int k = 0; k < c.frames; ++k)
            {
                lr[2 * (size_t) k] = c.pcm[(size_t) k * (size_t) c.channels];
                lr[2 * (size_t) k + 1] = c.pcm[(size_t) k * (size_t) c.channels + (size_t) (c.channels - 1)];
            }
            std::size_t done = 0;
            while (done < (size_t) c.frames && current())
            {
                done += ring_.push (lr.data() + 2 * done, (size_t) c.frames - done);
                if (first && done > 0) { playing_.store (true); first = false; }
                if (done < (size_t) c.frames) std::this_thread::sleep_for (std::chrono::milliseconds (2));
            }
            first = false;
            start += c.frames;
            if (c.frames == 0 || start >= c.totalFrames)
            {
                ended_.store (true);
                if (c.frames == 0 && current()) playing_.store (true);   // empty item: the render side ends it at once
                std::lock_guard<std::mutex> g (m_);
                if (gen == generation_ && status_.state == "playing") status_.state = "ending";
                break;
            }
        }
    }
}
} // namespace sld::audition
