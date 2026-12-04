// L0c C5 kit preview - see Preview.h.
#include "kit/Preview.h"
#include "worker/Dispatcher.h"
#include "util/Base64.h"
#include <cmath>
#include <cstring>

namespace sld::kit
{
namespace
{
std::size_t expectedBytes (std::int64_t frames, int channels) { return (std::size_t) (frames + 2 * sd::SampleData::kPad) * (std::size_t) channels * sizeof (float); }
void paramsFromKit (const sd::Kit& k, sd::OwnedParams& p)   // as the pinned plugin's Processor::kitToParams
{
    p.masterDb.store ((float) k.masterDb);
    for (int i = 0; i < sd::kV1Pads; ++i)
    {
        const auto& pd = k.pads[(size_t) i]; auto& pp = p.pad[(size_t) i];
        pp.level.store ((float) pd.levelDb); pp.pan.store ((float) pd.pan); pp.tune.store ((float) pd.tuneSemis);
        pp.mute.store (pd.mute ? 1.0f : 0.0f); pp.solo.store (pd.solo ? 1.0f : 0.0f); pp.cutoff.store ((float) pd.filter.cutoffHz);
    }
    for (int m = 0; m < sd::kNumMacros; ++m) p.macro[(size_t) m].store ((float) k.macros[(size_t) m].value);
}
} // namespace

// ================================================================================================= decoding
bool sameChunkFile (const mj::Value& a, const mj::Value& b)
{   // B2-02: ChangeTime too - an in-place rewrite that keeps size and LastWrite still moves it
    for (const char* k : { "volume", "id_hi", "id_lo", "size", "mtime", "ctime" }) if (a.get (k).type != mj::Type::Int || a.get (k).i != b.get (k).i) return false;
    return true;
}

SamplePtr decodeInWorker (worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::string& absPath,
                          const std::string& expectHash, const std::string& expectPcm, std::size_t bytesLeft, std::string& why,
                          const std::atomic<bool>* cancel)
{
    mj::Value src = mj::Value::object(); std::string err;
    if (! worker::sourceRef (reg, absPath, src, err)) { why = err == "outside_library_roots" ? "offline" : err; return nullptr; }
    worker::WorkerPool::Lease lease;
    for (int waited = 0; ! lease && waited < 30000; waited += 200)       // B2-09: cancellable while waiting for a worker
    {
        if (cancel && cancel->load()) { why = "cancelled"; return nullptr; }
        lease = pool.lease ("scan", err, 200);
    }
    if (! lease) { why = err.empty() ? "no_worker" : err; return nullptr; }
    auto call = [&] (mj::Value req, worker::CallResult& r) -> bool
    {
        for (auto& kv : src.o) req.set (kv.first, kv.second);
        r = lease.get()->call (req, 120000, cancel);                      // B2-09: a cancel stops the running job
        if (cancel && cancel->load()) { if (r.fatal()) lease.retire(); why = "cancelled"; return false; }
        if (r.fatal()) { lease.retire(); why = std::string ("worker_") + worker::kindName (r.kind); return false; }
        if (r.kind != worker::CallResult::Ok) { why = r.detail; return false; }
        return true;
    };
    // 1. playability + identity, exactly as the core decides (status, channels, finite, checksum)
    worker::CallResult fp;
    { mj::Value req = mj::Value::object(); req.set ("op", mj::Value::string ("fingerprint")); if (! call (req, fp)) return nullptr; }
    const auto& R = fp.result;
    if (R.get ("status").s != "ok") { why = "not_playable:" + R.get ("status").s; return nullptr; }
    if (! R.get ("stable").b) { why = "changed"; return nullptr; }
    const int nch = (int) R.get ("channels").i; const std::int64_t frames = R.get ("frames").i; const double rate = R.get ("rate").d;
    if (nch < 1 || nch > 2) { why = "not_playable:more than 2 channels"; return nullptr; }
    if ((! expectHash.empty() && R.get ("content_hash").s != expectHash) || (! expectPcm.empty() && R.get ("pcm_id").s != expectPcm)) { why = "changed"; return nullptr; }
    if (frames <= 0) { why = "not_playable:empty"; return nullptr; }
    if (frames * nch > kMaxLayerSamples) { why = "too_large: more than 64 Mi samples in one layer"; return nullptr; }
    if (expectedBytes (frames, nch) > bytesLeft) { why = "preview_budget"; return nullptr; }
    auto sd = std::make_shared<sd::SampleData>();
    sd->channels = nch; sd->frames = frames; sd->rate = rate; sd->sourcePath = juce::String::fromUTF8 (absPath.c_str());
    for (int c = 0; c < nch; ++c) sd->chan[c].assign ((size_t) frames + 2 * sd::SampleData::kPad, 0.0f);
    // 2. the playback values, chunk by chunk, every chunk bound to the same file
    constexpr std::int64_t kChunk = 1 << 20;
    std::string bytes;
    for (std::int64_t start = 0; start < frames; start += kChunk)
    {
        worker::CallResult kd;
        mj::Value req = mj::Value::object();
        req.set ("op", mj::Value::string ("kit_decode")); req.set ("start", mj::Value::integer (start)); req.set ("frames", mj::Value::integer (std::min (kChunk, frames - start)));
        if (! call (req, kd)) return nullptr;
        const auto& K = kd.result;
        const auto n = K.get ("frames").i;
        if (! sameChunkFile (K.get ("fs"), R.get ("fs")) || ! K.get ("stable").b || K.get ("channels").i != nch || K.get ("total_frames").i != frames
            || K.get ("start").i != start || n != std::min (kChunk, frames - start)) { why = "changed"; return nullptr; }
        if (K.get ("nonfinite").i != 0) { why = "not_playable:nonfinite"; return nullptr; }
        if (! b64::decode (K.get ("pcm").s, bytes) || bytes.size() != (size_t) n * (size_t) nch * 4) { why = "worker_protocol"; return nullptr; }
        for (int c = 0; c < nch; ++c)
            std::memcpy (sd->chan[c].data() + sd::SampleData::kPad + start, bytes.data() + (size_t) c * (size_t) n * 4, (size_t) n * 4);
    }
    sd->pcmDigest = R.get ("pcm_id").s; sd->fileHash = R.get ("content_hash").s;
    return sd;
}

PreviewLoad loadPreview (worker::WorkerPool& pool, const fs::RootRegistry& reg, const sd::Kit& kit,
                         const std::map<std::string, SamplePtr>& keep, std::size_t budget, const std::atomic<bool>* cancel)
{
    PreviewLoad L;
    L.samples.assign ((size_t) sd::kMaxPads, {});
    std::size_t keepBytes = 0; for (auto& [d, s] : keep) if (s) keepBytes += s->bytes();
    std::size_t newBytes = 0;                                   // decoded now (not in keep)
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        const auto& pad = kit.pads[(size_t) p];
        if (! pad.used) continue;
        auto& row = L.samples[(size_t) p];
        row.assign (pad.layers.size(), nullptr);
        for (size_t l = 0; l < pad.layers.size(); ++l)
        {
            const auto where = "pad " + std::to_string (p + 1) + " layer " + std::to_string (l + 1);
            if (cancel && cancel->load()) { L.cancelled = true; return L; }
            const auto& s = pad.layers[l].sample;
            const auto digest = s.pcmDigest.toStdString();
            if (digest.empty()) { L.issues.push_back ({ where, "unidentified", "no verified identity" }); ++L.notLoaded; continue; }
            if (auto it = L.byDigest.find (digest); it != L.byDigest.end()) { row[l] = it->second; continue; }
            if (auto it = keep.find (digest); it != keep.end() && it->second && it->second->fileHash == s.fileHash.toStdString())
            {   // the delta only: already loaded for the kit that is playing
                row[l] = it->second; L.byDigest[digest] = it->second; L.bytes += it->second->bytes(); ++L.reused; continue;
            }
            std::string why;
            const auto left = budget > keepBytes + newBytes ? budget - keepBytes - newBytes : 0;
            auto sp = decodeInWorker (pool, reg, s.absPath.toStdString(), s.fileHash.toStdString(), digest, left, why, cancel);
            if (why == "cancelled") { L.cancelled = true; return L; }
            if (! sp)
            {
                L.issues.push_back ({ where, why == "preview_budget" ? "not_loaded" : why, why == "preview_budget" ? "not loaded (preview budget)" : "" });
                ++L.notLoaded; continue;
            }
            newBytes += sp->bytes(); L.bytes += sp->bytes();
            L.peakBytes = std::max (L.peakBytes, keepBytes + newBytes);
            row[l] = sp; L.byDigest[digest] = sp; ++L.loaded;
        }
    }
    L.peakBytes = std::max (L.peakBytes, keepBytes + newBytes);
    return L;
}

std::int64_t clampDeviceOutput (float* const* out, int numChannels, int n) noexcept
{
    std::int64_t clamped = 0;
    for (int c = 0; c < numChannels; ++c)
    {
        float* x = out[c]; if (! x) continue;
        for (int i = 0; i < n; ++i)
        {
            const float v = x[i];
            if (! std::isfinite (v)) { x[i] = 0.0f; ++clamped; }
            else if (v > 1.0f) { x[i] = 1.0f; ++clamped; }
            else if (v < -1.0f) { x[i] = -1.0f; ++clamped; }
        }
    }
    return clamped;
}

// ================================================================================================= KitPreview
KitPreview::KitPreview (audition::Cache& cache) : cache_ (cache), engine_ (std::make_unique<sd::Engine>()), params_ (std::make_unique<sd::OwnedParams>())
{
    engine_->setParams (params_->ptrs());
}

KitPreview::~KitPreview() { cache_.setBudget (kAuditionTotalBytes); }

bool KitPreview::prepare (double rate, int maxBlock, std::string& error)
{
    if (running_.load()) { error = "the audio device is running: prepare only while it is stopped"; return false; }
    if (rate <= 0 || maxBlock < 1 || maxBlock > 65536) { error = "bad device format"; return false; }
    rate_ = rate; maxBlock_ = maxBlock;
    bufL_.assign ((size_t) sd::kNumOutputs, std::vector<float> ((size_t) maxBlock, 0.0f)); bufR_ = bufL_;
    ptrL_.resize ((size_t) sd::kNumOutputs); ptrR_.resize ((size_t) sd::kNumOutputs);
    for (int o = 0; o < sd::kNumOutputs; ++o) { ptrL_[(size_t) o] = bufL_[(size_t) o].data(); ptrR_[(size_t) o] = bufR_[(size_t) o].data(); }
    midi_.clear(); midi_.ensureSize ((size_t) kMaxEventsPerBlock * 16);
    {   // B3-02: notes queued while no device ran (MIDI input, groove) are stale: they never fire as a burst on start
        std::lock_guard<std::mutex> g (producerMu_);
        const auto w = w_.load (std::memory_order_acquire), r = r_.load (std::memory_order_relaxed);
        if (w != r) staleDropped_.fetch_add (w - r, std::memory_order_relaxed);
        r_.store (w, std::memory_order_release);                 // no consumer runs here (the device is stopped)
    }
    engine_->prepare (rate, maxBlock);
    engine_->lifecycleReset();
    prepared_.store (true);
    return true;
}

void KitPreview::beginLoad()
{   // B2-01: while a kit loads, kept + new samples may reach the preview's whole share: the cache gives it up first.
    // The load's own budget already subtracts the retired samples (budget() - retired), so the preview side holds at
    // most max (budget(), pinned + retired). B3-01: saturating. B4-01: the state holds until endLoad / publish, so a
    // tick() during the load keeps the cache small too.
    loading_ = true;
    applyCacheBudget();
}

void KitPreview::endLoad() { loading_ = false; applyCacheBudget(); }   // a cancelled / failed load: the cache gets its share back

PreviewLoad KitPreview::load (worker::WorkerPool& pool, const fs::RootRegistry& reg, const sd::Kit& kit, const std::atomic<bool>* cancel)
{
    beginLoad();
    auto L = loadPreview (pool, reg, kit, current_, budget() - std::min (budget(), retiredBytes()), cancel);
    if (L.cancelled) endLoad();
    return L;
}

std::size_t KitPreview::retiredBytes() const
{
    std::size_t b = 0; for (auto& [d, s] : retired_) if (s) b += s->bytes();
    return b;
}

void KitPreview::applyCacheBudget()
{
    const auto held = loading_ ? std::max (budget(), pinned_ + retiredBytes()) : pinned_ + retiredBytes();
    cache_.setBudget (held < kAuditionTotalBytes ? kAuditionTotalBytes - held : 0);
}

bool KitPreview::publish (const sd::Kit& kit, PreviewLoad&& load, std::string& error)
{
    if (load.cancelled) { error = "cancelled"; endLoad(); return false; }
    if (load.bytes > budget()) { error = "preview_budget"; endLoad(); return false; }
    paramsFromKit (kit, *params_);
    auto snap = sd::buildSnapshot (kit, load.samples);
    if (! snap) { error = "snapshot"; endLoad(); return false; }   // B4-01: every failure path ends the load
    engine_->publish (std::move (snap));
    // B2-01: samples of the previous kit stay counted until the engine has let go of them (tick())
    for (auto& [d, sp] : current_) if (! load.byDigest.count (d)) retired_[d] = sp;
    current_ = std::move (load.byDigest);
    pinned_ = load.bytes;
    loading_ = false;
    applyCacheBudget();                                          // audition cache + kit preview (+ retired) <= 256 MB
    haveKit_.store (true);
    return true;
}

void KitPreview::unload()
{
    sd::Kit empty; for (auto& p : empty.pads) p.used = false;
    engine_->publish (sd::buildSnapshot (empty, std::vector<std::vector<SamplePtr>> ((size_t) sd::kMaxPads)));
    for (auto& [d, sp] : current_) retired_[d] = sp;
    current_.clear(); pinned_ = 0; haveKit_.store (false);
    applyCacheBudget();
}

void KitPreview::noteOn (int note, int velocity) noexcept
{
    if (note < 0 || note > 127 || velocity < 0 || velocity > 127) return;
    // several producers (UI, MIDI input, groove clock) are serialised here - never the audio thread, which only reads
    std::lock_guard<std::mutex> g (producerMu_);
    const auto w = w_.load (std::memory_order_relaxed), r = r_.load (std::memory_order_acquire);
    if (w - r >= (std::uint32_t) kFifo) { dropped_.fetch_add (1, std::memory_order_relaxed); return; }
    fifo_[w % kFifo] = (std::uint32_t) note | ((std::uint32_t) velocity << 8);
    w_.store (w + 1, std::memory_order_release);
}

void KitPreview::renderAdd (float* const* out, int numChannels, int n) noexcept
{
    if (! prepared_.load (std::memory_order_acquire) || n <= 0 || numChannels <= 0) return;
    blocks_.fetch_add (1, std::memory_order_relaxed);
    for (int off = 0; off < n; off += maxBlock_)
    {
        const int m = std::min (maxBlock_, n - off);
        midi_.clear();
        auto r = r_.load (std::memory_order_relaxed); const auto w = w_.load (std::memory_order_acquire);
        int taken = 0;
        while (r != w && taken < kMaxEventsPerBlock)
        {
            const auto e = fifo_[r % kFifo];
            const std::uint8_t note = (std::uint8_t) (e & 0x7f), vel = (std::uint8_t) ((e >> 8) & 0x7f);
            const std::uint8_t msg[3] = { (std::uint8_t) (vel ? 0x90 : 0x80), note, (std::uint8_t) (vel ? vel : 64) };
            midi_.addEvent (msg, 3, 0);
            ++r; ++taken;
        }
        r_.store (r, std::memory_order_release);
        if (r != w) deferred_.fetch_add (1, std::memory_order_relaxed);
        sd::Transport t; t.wallClockMs = clockMs_;
        engine_->process (ptrL_.data(), ptrR_.data(), m, midi_, t);
        clockMs_ += 1000.0 * m / rate_;
        // 17 outputs summed to the device pair (aux outputs summed in preview)
        for (int o = 0; o < sd::kNumOutputs; ++o)
        {
            const float* L = ptrL_[(size_t) o]; const float* R = ptrR_[(size_t) o];
            if (numChannels >= 2) { for (int i = 0; i < m; ++i) { out[0][off + i] += L[i]; out[1][off + i] += R[i]; } }
            else for (int i = 0; i < m; ++i) out[0][off + i] += 0.5f * (L[i] + R[i]);
        }
    }
}

void KitPreview::tick()
{
    engine_->collectGarbage();
    // a retired sample is free once only this list still holds it (the engine's snapshots have released it)
    for (auto it = retired_.begin(); it != retired_.end(); ) it = it->second.use_count() <= 1 && ! current_.count (it->first) ? retired_.erase (it) : std::next (it);
    applyCacheBudget();
}

KitPreview::Stats KitPreview::stats() const
{
    Stats s; s.notesDropped = dropped_.load(); s.staleDropped = staleDropped_.load(); s.midiDeferred = deferred_.load(); s.blocks = blocks_.load(); s.voices = engine_->activeVoices();
    return s;
}
} // namespace sld::kit
