// L0b WP5 - audition (N01 §4, L-P4, L-P11, L-P12; owner budget: audition cache <= 256 MB).
//  - Cache: decoded chunks keyed by (ContentHash, start frame), least recently used first out, bounded in bytes.
//  - Auditioner: fetches one chunk from an "audition" worker (priority lease), binds it to the request and to the
//    indexed file (identity, size, LastWrite): audio from a file that is no longer the indexed one is refused, not
//    played and not cached. prefetch() warms the cache in the background (neighbours in the Discover list).
//  - Player: streams an item chunk by chunk through a preallocated single-producer/single-consumer ring; render() is
//    the audio callback body: no allocation, no lock, no wait, no system call (L-P11). Linear resampling to the device
//    rate; mono is played on both sides.
#pragma once
#include "fs/SafeWriter.h"
#include "worker/WorkerHost.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sld::audition
{
constexpr std::size_t kDefaultCacheBytes = 256u << 20;   // owner budget
constexpr int kChunkFrames = 32768;
constexpr int kFirstChunkFrames = 4096;                  // a short first chunk so playback starts quickly (L-P4 cold)

struct Chunk
{
    double rate = 0; int channels = 0; std::int64_t totalFrames = 0, start = 0; int frames = 0; std::int64_t sanitized = 0;
    std::vector<float> pcm;                              // interleaved, channels x frames
    std::size_t bytes() const { return pcm.size() * sizeof (float) + sizeof (Chunk); }
};
using ChunkPtr = std::shared_ptr<const Chunk>;

class Cache
{
public:
    explicit Cache (std::size_t budgetBytes = kDefaultCacheBytes) : budget_ (budgetBytes) {}
    ChunkPtr get (const std::string& contentHash, std::int64_t start);
    void put (const std::string& contentHash, std::int64_t start, ChunkPtr c);
    std::size_t bytes() const { std::lock_guard<std::mutex> g (m_); return bytes_; }
    std::size_t budget() const { std::lock_guard<std::mutex> g (m_); return budget_; }
    void setBudget (std::size_t budgetBytes);           // L0c C5: shrinks/grows the cache's share of the audition budget
    struct Stats { std::uint64_t hits = 0, misses = 0, evictions = 0; };
    Stats stats() const { std::lock_guard<std::mutex> g (m_); return stats_; }
private:
    using Key = std::pair<std::string, std::int64_t>;
    mutable std::mutex m_;
    std::size_t budget_, bytes_ = 0;
    std::list<std::pair<Key, ChunkPtr>> lru_;            // front = most recent
    std::map<Key, std::list<std::pair<Key, ChunkPtr>>::iterator> map_;
    Stats stats_;
};

// What the index says about the item (the binding target).
struct Item
{
    std::string rootId, rootPath; fs::FileIdentity rootIdentity;
    std::string rel, contentHash;
    fs::FileIdentity fileId; std::uint64_t size = 0; std::int64_t mtimeNs = 0;
};

struct Fetch
{
    enum Status { Ok, Changed, NotPlayable, Busy, Failed } status = Failed;
    ChunkPtr chunk; std::string detail; bool fromCache = false; double ms = 0;
};

std::string cacheKey (const Item& item);                 // the cache key of an item (content + file identity)

class Auditioner
{
public:
    Auditioner (worker::WorkerPool& pool, Cache& cache);
    ~Auditioner();
    Fetch fetch (const Item& item, std::int64_t start, int frames, int waitMs = 2000);
    void prefetch (const std::vector<Item>& items);      // replaces any pending prefetch; first chunk of each item
    void cancelPrefetch();
    Cache& cache() { return cache_; }
private:
    void prefetchLoop();
    worker::WorkerPool& pool_; Cache& cache_;
    std::mutex pm_; std::condition_variable pcv_; std::deque<Item> pending_; bool stop_ = false;
    std::thread prefetcher_;
};

// Single-producer / single-consumer float ring (interleaved stereo). Preallocated; push() on the feeder thread,
// pop() on the audio thread.
class Ring
{
public:
    explicit Ring (std::size_t frames);
    std::size_t writable() const;
    std::size_t readable() const;
    std::size_t push (const float* lr, std::size_t frames);   // interleaved stereo
    std::size_t pop (float* lr, std::size_t frames);
    void reset();                                              // only while the consumer is known to be idle
private:
    std::vector<float> buf_; std::size_t cap_;
    std::atomic<std::size_t> w_ { 0 }, r_ { 0 };
};

class Player
{
public:
    explicit Player (Auditioner& a, std::size_t ringFrames = 1u << 17);
    ~Player();
    void prepare (double deviceRate, int maxBlock);          // allocates; not on the audio thread
    void play (const Item& item);                            // stops what is playing; returns at once
    void stop();
    bool playing() const { return playing_.load(); }
    // audio callback body: fills out[0..1][0..n) (stereo). Never allocates, locks, waits or calls the system.
    void render (float* const* out, int numChannels, int n);
    struct Status { std::string state, detail; std::int64_t framesPlayed = 0; double firstChunkMs = 0; bool fromCache = false; };
    Status status() const;
    std::atomic<float> gain { 1.0f };                        // linear; set from the UI thread
private:
    void feedLoop();
    Auditioner& a_;
    Ring ring_;
    std::atomic<double> deviceRate_ { 48000 };               // N20 R20-03: written by the audio device thread, read by the feeder
    std::atomic<double> ratio_ { 1.0 };                      // source frames per device frame
    std::atomic<bool> playing_ { false }, flush_ { false }, ended_ { false };
    std::atomic<std::int64_t> framesPlayed_ { 0 };
    double pos_ = 0; float prev_[2] { 0, 0 }, cur_[2] { 0, 0 }; bool havePrev_ = false;   // audio thread only
    mutable std::mutex m_; std::condition_variable cv_;
    Item next_; bool haveNext_ = false, quit_ = false; std::uint64_t generation_ = 0;
    Status status_;
    std::thread feeder_;
};
} // namespace sld::audition
