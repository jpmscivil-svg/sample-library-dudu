// L0c C5 kit preview (design D2 4.4; review B1-08, -09, -25; L-P11).
//  * Decoding: every sample is decoded in a scan worker - first the "fingerprint" op (playability and identity exactly
//    as the pinned core's decodeSample decides it: status, <= 2 channels, finite, FLAC checksum; ContentHash + PcmId),
//    then "kit_decode" chunks (the core's playback values, no clamping) on the same lease, each bound to the same file
//    metadata. A sample whose identity differs from the layer's is "changed" and not loaded.
//  * Memory: the preview's samples are carved out of the owner's 256 MB audition budget: audition cache + kit preview
//    <= 256 MB. Bytes are accounted exactly (SampleData::bytes(), one per unique PcmId). A layer above 64 Mi samples
//    (frames x channels) is refused; layers beyond the budget are "not loaded (preview budget)" - shown, never
//    truncated. A kit swap loads only the delta, and the swap peak (kept + new) stays within the budget.
//  * Output: the engine's 17 stereo outputs are preallocated and summed to the device pair ("aux outputs summed in
//    preview"); the only clamp is at the device output, counted.
//  * Real time: MIDI from the UI goes through a lock-free FIFO into a preallocated MidiBuffer; prepare() only while the
//    device is stopped; renderAdd() never allocates, locks or waits. One device callback serves the audition Player
//    and this preview (the shell calls both, then clampDeviceOutput once).
#pragma once
#include "kit/Draft.h"
#include "audition/Audition.h"
#include "worker/WorkerHost.h"
#include "util/MiniJson.h"
#include "sd/Engine.h"
#include <atomic>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

namespace sld::kit
{
constexpr std::size_t kAuditionTotalBytes = 256u << 20;      // owner budget: audition cache + kit preview
constexpr std::size_t kMinAuditionCacheBytes = 32u << 20;    // the audition cache always keeps at least this much
constexpr std::int64_t kMaxLayerSamples = (std::int64_t) 64 << 20;   // frames x channels per layer

using SamplePtr = std::shared_ptr<const sd::SampleData>;

struct PreviewLoad
{
    std::vector<std::vector<SamplePtr>> samples;   // [pad][layer]; null = not loaded (reason in issues)
    std::map<std::string, SamplePtr> byDigest;      // the unique samples of this kit
    std::vector<DraftIssue> issues;
    std::size_t bytes = 0;                           // exact: sum of SampleData::bytes() over byDigest
    std::size_t peakBytes = 0;                       // kept + new during the load (swap peak)
    int loaded = 0, reused = 0, notLoaded = 0;
    bool cancelled = false;
};

// Decodes one sample through a worker (fingerprint + kit_decode). why: "" or a reason.
SamplePtr decodeInWorker (worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::string& absPath,
                          const std::string& expectHash, const std::string& expectPcm, std::size_t bytesLeft, std::string& why,
                          const std::atomic<bool>* cancel = nullptr);   // cancel: checked while waiting, per call and per chunk
// the host's binding of every kit_decode chunk to the fingerprinted file: FsInstanceId, size, LastWrite AND ChangeTime
bool sameChunkFile (const mj::Value& chunkFs, const mj::Value& fingerprintFs);

// Loads every layer of `kit`. `keep` = the samples of the kit currently playing (reused by PcmId - the delta only is
// decoded; they count towards the budget until the swap). budget = the preview's share.
PreviewLoad loadPreview (worker::WorkerPool& pool, const fs::RootRegistry& reg, const sd::Kit& kit,
                         const std::map<std::string, SamplePtr>& keep, std::size_t budget, const std::atomic<bool>* cancel = nullptr);

// Clamp to [-1, 1] at the device output only; returns the number of samples clamped (non-finite -> 0, counted).
std::int64_t clampDeviceOutput (float* const* out, int numChannels, int n) noexcept;

class KitPreview
{
public:
    explicit KitPreview (audition::Cache& cache);
    ~KitPreview();
    std::size_t budget() const { return kAuditionTotalBytes - kMinAuditionCacheBytes; }   // the preview's maximum share
    // device lifecycle (message thread): prepare only while stopped
    void setDeviceRunning (bool running) { running_.store (running); }
    bool deviceRunning() const { return running_.load(); }   // B3-02: producers skip notes nobody would hear now
    bool prepare (double rate, int maxBlock, std::string& error);
    // B2-01: a load first shrinks the audition cache to what the load cannot use (beginLoad, message thread); publish()
    // or endLoad() (cancel / failure) gives it back. load() = beginLoad + loadPreview with the current kit kept.
    void beginLoad();
    void endLoad();
    PreviewLoad load (worker::WorkerPool& pool, const fs::RootRegistry& reg, const sd::Kit& kit, const std::atomic<bool>* cancel = nullptr);
    // publishes the loaded kit (message thread): snapshot, parameters, audition cache budget = total - pinned - retired
    bool publish (const sd::Kit& kit, PreviewLoad&& load, std::string& error);
    std::size_t retiredBytes() const;                         // the previous kit's samples the engine may still hold
    void unload();
    const std::map<std::string, SamplePtr>& current() const { return current_; }
    std::size_t pinnedBytes() const { return pinned_; }
    // any non-audio thread (UI, MIDI input): producers are serialised; dropped (counted) when the FIFO is full
    void noteOn (int note, int velocity) noexcept;
    void noteOff (int note) noexcept { noteOn (note, 0); }
    // audio thread: ADDS the preview (all 17 outputs summed) to out[0..1]; never allocates/locks/waits
    void renderAdd (float* const* out, int numChannels, int n) noexcept;
    // message thread timer (250 ms): frees retired snapshots
    void tick();
    struct Stats { std::uint64_t notesDropped = 0, staleDropped = 0, midiDeferred = 0, blocks = 0; int voices = 0; bool auxSummed = true; };
    Stats stats() const;
    sd::Engine& engine() { return *engine_; }
private:
    audition::Cache& cache_;
    std::unique_ptr<sd::Engine> engine_;
    std::unique_ptr<sd::OwnedParams> params_;
    void applyCacheBudget();
    std::map<std::string, SamplePtr> current_, retired_;
    bool loading_ = false;                                     // B4-01: between beginLoad and endLoad / publish (message thread)
    std::size_t pinned_ = 0;
    std::atomic<bool> running_ { false }, prepared_ { false }, haveKit_ { false };
    double rate_ = 48000; int maxBlock_ = 0;
    // 17 preallocated stereo outputs
    std::vector<std::vector<float>> bufL_, bufR_;
    std::vector<float*> ptrL_, ptrR_;
    // MIDI: SPSC ring of packed events (note | vel << 8), drained into a preallocated MidiBuffer
    static constexpr int kFifo = 1024, kMaxEventsPerBlock = 32;   // UI notes: a bounded amount of engine work per block
    std::array<std::uint32_t, kFifo> fifo_ {};
    std::atomic<std::uint32_t> w_ { 0 }, r_ { 0 };
    std::mutex producerMu_;                                   // producers only (non-real-time threads)
    juce::MidiBuffer midi_;
    std::atomic<std::uint64_t> dropped_ { 0 }, staleDropped_ { 0 }, deferred_ { 0 }, blocks_ { 0 };
    double clockMs_ = 0;
};
} // namespace sld::kit
