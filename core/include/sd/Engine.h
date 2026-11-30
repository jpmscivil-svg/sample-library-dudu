// Sampler Dudu – real-time engine (spec 13 §4.2–4.8).
// Threading: everything in Engine except the "message thread" section runs on the audio thread and never allocates,
// locks or frees. Kit changes arrive as immutable KitSnapshots handed over through a single atomic slot.
#pragma once
#include "sd/Audio.h"
#include "sd/Interp.h"
#include "sd/Kit.h"
#include "sd/Dsp.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <memory>
#include <vector>

namespace sd
{
// ------------------------------------------------------------------------------------------------ snapshot
// High-quality SRC is validated for read ratios (source rate / host rate x pitch) up to this value; above it the
// anti-aliasing is incomplete (docs/SRC.md, GPT-M1-12). Voices above it are counted (EngineStats::highRatioVoices).
constexpr double kValidatedMaxRatio = 4.0;
#define SD_ENGINE_V011 1   // lets regression tests compile against v0.1.0 too (they demonstrate the defects there)
#define SD_ENGINE_V012 1

struct RtLayer
{
    std::shared_ptr<const SampleData> data;   // null = missing/unloadable sample (silent, reported by the loader)
    juce::int64 start = 0, end = 0;           // [start, end) in source frames
    double fadeInFrames = 0, fadeOutFrames = 0;
    bool reverse = false;
    float gain = 1;
    double baseTuneSemis = 0;                 // layer tune + pad cents
    int velLo = 1, velHi = 127;
    int velFadeLo = 0, velFadeHi = 0;         // v2 velocity crossfade widths
    double probability = 1.0;                 // v2 Probability-mode weight
};

struct RtSlot { dsp::BlockType type = dsp::BlockType::None; std::array<float, dsp::kMaxParams> params {}; int kitSlot = 0; };

struct RtPad
{
    bool used = false;
    std::vector<RtLayer> layers;
    LayerMode layerMode = LayerMode::Velocity;
    RandomMode randomMode = RandomMode::Reproducible;
    PlayMode playMode = PlayMode::OneShot;
    float velSens = 1;
    Envelope env;
    int chokeGroup = 0, polyLimit = 4, output = 0;
    // v2 (beta): routing and processing
    int bus = -1;                              // -1 direct to `output`, else bus index (only if that bus is used)
    FilterType filterType = FilterType::Off; float cutoffHz = 20000, resonance = 0;
    PitchEnvelope pitchEnv;
    std::vector<RtSlot> fx;             // enabled slots only (disabled ones are not in the snapshot: zero cost)
};

struct RtBus { bool used = false; int output = 0; float levelDb = 0, pan = 0; bool mute = false, solo = false; std::vector<RtSlot> fx; };
// Macro target resolved at snapshot build (13 §6): kinds below; a/b index the pad/bus and slot, c the block parameter.
struct RtMacroTarget
{
    enum Kind : std::uint8_t { PadLevel, PadPan, PadTune, PadCutoff, PadRes, PadSlot, BusLevel, BusPan, BusSlot, MasterSlot };
    std::uint8_t macro = 0, kind = 0; std::int16_t a = 0, b = 0, c = 0; float min = 0, max = 1;
};

struct NoteTarget { std::int16_t pad; std::int8_t channel; };   // channel 0 = any

struct KitSnapshot
{
    std::uint64_t generation = 0;              // set by Engine::publish (hand-over order)
    std::uint64_t revision = 0;                // authoritative kit revision from the owner; 0 = unversioned (GPT-M1-05)
    std::array<RtPad, kMaxPads> pads;
    std::array<std::vector<NoteTarget>, 128> byNote;
    Quality quality = Quality::High;
    bool highQualityRender = false;   // 13 §4.6: Draft live, High when rendering offline (opt-in)
    int rrResetNote = -1;
    int maxVoices = 64;
    std::array<RtBus, kMaxBuses> buses;        // v2
    std::vector<RtSlot> masterFx;              // v2
    std::vector<std::int16_t> fxPads;          // v2: pads with at least one enabled slot
    std::vector<RtMacroTarget> macroTargets;   // v2
    bool anySoloBus = false;
    int rtRefs = 0;                            // audio thread only: voices + trackers using this snapshot
};

// Builds the real-time view of a kit from already-decoded samples (message/loader thread).
// samples[pad][layer] may be null (missing); hostRate is not needed – ratios are computed at note-on.
std::unique_ptr<KitSnapshot> buildSnapshot (const Kit& kit, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples);

// ------------------------------------------------------------------------------------------------ params
// Pointers into the host parameter store (APVTS raw values) or test-owned atomics. Read once per block.
struct PadParamPtrs { const std::atomic<float>* level = nullptr; const std::atomic<float>* pan = nullptr; const std::atomic<float>* tune = nullptr;
                      const std::atomic<float>* mute = nullptr; const std::atomic<float>* solo = nullptr;
                      const std::atomic<float>* cutoff = nullptr; };   // v2: Hz (20..20000)
struct EngineParamPtrs { std::array<PadParamPtrs, kV1Pads> pad {}; const std::atomic<float>* masterDb = nullptr;
                         std::array<const std::atomic<float>*, kNumMacros> macro {}; };   // v2: macros 0..1

// Test/standalone owner of the atomics behind EngineParamPtrs.
struct OwnedParams
{
    struct P { std::atomic<float> level { 0 }, pan { 0 }, tune { 0 }, mute { 0 }, solo { 0 }, cutoff { 20000 }; };
    std::array<P, kV1Pads> pad;
    std::array<std::atomic<float>, kNumMacros> macro {};
    std::atomic<float> masterDb { 0 };
    EngineParamPtrs ptrs()
    {
        EngineParamPtrs e;
        for (int i = 0; i < kV1Pads; ++i) e.pad[(size_t) i] = { &pad[(size_t) i].level, &pad[(size_t) i].pan, &pad[(size_t) i].tune, &pad[(size_t) i].mute, &pad[(size_t) i].solo, &pad[(size_t) i].cutoff };
        for (int m = 0; m < kNumMacros; ++m) e.macro[(size_t) m] = &macro[(size_t) m];
        e.masterDb = &masterDb;
        return e;
    }
};

// ------------------------------------------------------------------------------------------------ transport
struct Transport
{
    bool hasPosition = false;   // host supplied a project position
    bool playing = false;
    bool looping = false;
    juce::int64 timeInSamples = 0;
    bool hasPpq = false; double ppq = 0, bpm = 120;
    bool hasLoop = false; double loopStartPpq = 0, loopEndPpq = 0;
    double wallClockMs = 0;     // juce::Time::getMillisecondCounterHiRes() at the callback
};

// ------------------------------------------------------------------------------------------------ stats
struct EngineStats
{
    std::atomic<std::int64_t> noteOns { 0 }, voicesStarted { 0 }, steals { 0 }, chokes { 0 }, poolFull { 0 },
        trackersStarted { 0 }, shortened { 0 }, overflowed { 0 }, hardCuts { 0 }, maxActiveTrackers { 0 },
        seeks { 0 }, loopWraps { 0 }, starts { 0 }, stops { 0 }, staleFades { 0 }, lifecycleClears { 0 }, bypassFades { 0 },
        missingSampleHits { 0 }, snapshotsTaken { 0 }, snapshotsRetired { 0 }, snapshotDeferred { 0 }, rrResets { 0 },
        // v0.1.1: transitions the host signalled with a reset (flush) instead of a position jump (GPT-M1-07/08)
        loopWrapsViaReset { 0 }, seeksViaReset { 0 }, startsViaReset { 0 },
        stopAll { 0 },                // v0.2.1: "Stop all sounds" requests served
        stalePublishDropped { 0 },      // GPT-M1-05: snapshot with an older revision than one already published
        highRatioVoices { 0 },          // GPT-M1-12: voices started with a read ratio above the validated range (4)
        discardedOutputVoices { 0 },    // GPT-M1-09: voices started on a disabled output (rendered silently)
        resetsCuttingAudio { 0 },       // GPT-M1-07: host resets that cut audio above -60 dBFS (lastOutPeak > 0.001)
        diagDropped { 0 };              // GPT-V011-04: transport diagnostic events dropped because the FIFO was full
};

// Bounded transport diagnostics (GPT-M1-08): what the host reported around discontinuities, loop boundaries and
// resets. Written by the audio thread into a lock-free FIFO only while enabled; read by a non-audio thread.
struct TransportEvent
{
    enum Kind : std::uint8_t { Start = 1, Stop, Seek, Wrap, FirstAfterReset, NearLoopEnd, Reset, LoopFlagChange,
                               WrapViaReset, SeekViaReset, StartViaReset, Stale };
    std::uint8_t kind = 0, flags = 0;      // flags: 1 playing, 2 looping, 4 hasPpq, 8 hasLoop, 16 hasPosition
    int n = 0;
    std::uint64_t block = 0;               // engine callback counter
    juce::int64 pos = 0, expected = 0;
    double ppq = 0, loopStart = 0, loopEnd = 0, bpm = 0;
    float level = 0;                       // Reset: peak |sample| of the last output sample before the reset (the cut)
};

struct ListenEvent { std::uint8_t note, channel, velocity; std::uint8_t isOn; };

struct EngineConfig
{
    int trackerCapacity = 512;
    int trackerBudgetVoices = 64;        // tracker work per callback, in voice-equivalents (spec 13 §4.4)
    int overflowCapacity = 1024;
    double fadeMs = 5.0, shortFadeMs = 0.5;
    double staleGapMs = 250.0;
    bool ideal = false;                  // test reference: unlimited trackers, no budget
};

// ------------------------------------------------------------------------------------------------ engine
class Engine
{
public:
    explicit Engine (EngineConfig cfg = {});
    ~Engine();

    // ---- message thread (or any non-audio thread; one at a time)
    void prepare (double hostRate, int maxBlock);   // audio must not be running (host contract)
    void releaseResources();
    void setParams (const EngineParamPtrs& p) { params = p; }
    // Wait-free for audio; replaces an untaken pending snapshot; any non-audio thread. A snapshot whose revision is older
    // than one already published is dropped and false returned (GPT-M1-05).
    bool publish (std::unique_ptr<KitSnapshot> s);
    void collectGarbage();                          // frees retired snapshots; any non-audio thread (serialised by a mutex)
    void setListening (bool on) { listening.store (on, std::memory_order_relaxed); }
    void setOffline (bool on) { offline.store (on, std::memory_order_relaxed); }   // host offline render (13 §4.6 switch)
    // Meters (beta, mixer/routing views): computed only while listening (editor open), so a closed editor costs nothing.
    // Peak since the last read, linear; read-and-clear from the UI thread.
    float takeOutputPeak (int o) { return o >= 0 && o < kNumOutputs ? outPeak[(size_t) o].exchange (0.0f, std::memory_order_relaxed) : 0.0f; }
    float takeBusPeak (int b) { return b >= 0 && b < kMaxBuses ? busPeak[(size_t) b].exchange (0.0f, std::memory_order_relaxed) : 0.0f; }
    int readListen (ListenEvent* dest, int max);
    void audition (int pad, int velocity);          // UI pad click: lock-free, played at the next block start; velocity 0 = release
    // v0.2.1 (R3-01 decision): "Stop all sounds" – lock-free request; at the next block start every voice fades out over
    // the 5 ms steal fade (no click), gate and one-shot alike. REAPER does not pass CC 120/123 to VST3 instruments.
    void stopAllSounds() noexcept { stopAllRequested.store (true, std::memory_order_release); }
    const EngineStats& stats() const { return st; }
    size_t memoryFootprintBytes() const;            // engine allocations excluding sample data and shared SRC tables (B-05)
    int activeVoices() const { return activeVoiceCount.load (std::memory_order_relaxed); }
    int activeTrackers() const { return activeTrackerCount.load (std::memory_order_relaxed); }
    std::uint64_t padActivity (int pad) const { return pad >= 0 && pad < kMaxPads ? padHits[(size_t) pad].load (std::memory_order_relaxed) : 0; }

    // ---- audio thread
    // outs: kNumOutputs stereo pairs; outs[o][0/1]. A disabled output is nullptr: its voices play silently (discarded,
    // never mixed into another output – GPT-M1-09). outsL[0]/outsR[0] must be valid. Buffers are cleared here.
    // Only MIDI events with sample positions in [eventFrom, eventTo) are used, shifted by -eventFrom (lets a caller split
    // one host block into sub-blocks without copying the MidiBuffer). Defaults: every event of the block.
    void process (float* const* outsL, float* const* outsR, int numSamples, const juce::MidiBuffer& midi, const Transport& t,
                  int eventFrom = 0, int eventTo = std::numeric_limits<int>::max());
    void processBypassed (float* const* outsL, float* const* outsR, int numSamples);   // fade + silence
    // Host reset (VST3 setProcessing(false) -> JUCE reset()): the host asks for processing state to be discarded, so
    // voices and trackers are cleared, never carried into the next audio (GPT-M1-07). Audio thread or audio stopped.
    void lifecycleReset();

    // ---- diagnostics (any non-audio thread)
    void setTransportDiagnostics (bool on) { diagOn.store (on, std::memory_order_relaxed); }
    int readTransportEvents (TransportEvent* dest, int max);

    // ---- test hooks
    void triggerForTest (int pad, int velocity, int sampleOffsetInNextBlock = 0);

private:
    struct Voice
    {
        bool on = false, released = false, fading = false;
        KitSnapshot* snap = nullptr;
        const SampleData* data = nullptr;
        const RtLayer* layer = nullptr;
        int pad = 0, note = -1, channel = 0, output = 0;
        double pos = 0, baseInc = 1;     // baseInc: source/host rate × layer tune; sign = direction
        float velGain = 1;
        std::uint64_t age = 0;
        // envelope
        int stage = 0; double envLevel = 0, envStep = 0; juce::int64 stageLeft = 0;
        // fade ramp (trackers)
        float ramp = 1, rampStep = 0; int rampLeft = 0;
        float lastAmp = 0;               // for "quietest" steals
        dsp::Svf svf;                    // v2 voice filter state
        juce::int64 penvT = 0;           // v2 pitch envelope: samples since the start
        // all voices of one pad hit share `age` (the hit id); a hit counts towards the pad's polyphony limit while any
        // of its voices is on (GPT-M1-03)
    };
    struct FadePool { std::vector<Voice> v; std::vector<int> order, freeList; };   // order = active, oldest first

    void takePendingSnapshot();
    void releaseSnapshotRef (KitSnapshot* s);
    void handleTransport (const Transport& t, int numSamples);
    void handleMidi (const juce::MidiMessage& m, juce::int64 projectSample, bool posValid);
    void noteOn (int note, int channel, int velocity, juce::int64 projectSample, bool posValid, int ordinalBase);
    void startPadHit (int pad, int note, int channel, int velocity, juce::int64 projectSample, bool posValid);
    int chooseLayers (int pad, const RtPad& p, int velocity, juce::int64 projectSample, bool posValid, int* out);
    void noteOff (int note, int channel);
    Voice* allocVoice (int pad);
    void toTracker (Voice& v, bool isSteal);
    void fadeAll (bool countAsStale);
    void releaseGatePads();
    void hardClear();
    void applyBudget (int n);
    void computePadGains (int n);
    void renderRange (int from, int to, int n);
    template <int Q, bool Stereo> void renderVoice (Voice& v, int from, int to, int n);
    void startEnvelope (Voice& v);
    void releaseEnvelope (Voice& v);
    void removeFinished (FadePool& fp);
    bool startFade (FadePool& fp, const Voice& v, int rampSamples);
    void resetSelection();
    void publishCounts();

    EngineConfig cfg;
    EngineParamPtrs params;
    double hostRate = 48000; int maxBlock = 0;
    const SincBank* sinc = nullptr;

    // snapshot hand-over
    std::atomic<KitSnapshot*> pending { nullptr };
    KitSnapshot* current = nullptr;                       // audio thread
    std::array<KitSnapshot*, 16> retiring {};             // audio thread: replaced but still referenced
    juce::AbstractFifo retireFifo { 64 };
    std::array<KitSnapshot*, 64> retireSlots {};
    std::atomic<std::uint64_t> generationCounter { 0 };
    std::mutex publishMutex;                               // non-audio threads: revision check + hand-over are one step
    std::uint64_t lastRevision = 0;                        // guarded by publishMutex
    std::mutex reclaimMutex;                               // non-audio threads only: hosts may set state from a background thread
    bool pushRetired (KitSnapshot* s);

    // voices / trackers
    std::vector<Voice> voices;
    FadePool trackers, overflow;
    std::uint64_t ageCounter = 0;
    int fadeSamples = 240, shortFadeSamples = 24;

    // v0.2.1 (GPT-BETA-12): gain smoothing with a fixed length in samples (kGainRampMs), independent of the callback
    // size: a new target set at a block start ramps linearly from the current value; the ramp continues across blocks.
    // Identical parameter changes at identical sample positions give identical output at any block size.
    struct GainRamp
    {
        float g0 = 0, step = 0, target = 0; int pos = 0, len = 0;
        float current() const noexcept { return pos >= len ? target : g0 + step * (float) pos; }
        void set (float t, int rampLen, bool jump) noexcept
        {
            if (jump) { g0 = target = t; step = 0; pos = len = 0; return; }
            if (t == target) return;                                  // a running ramp continues unchanged
            const float c = current(); g0 = c; target = t; len = rampLen; pos = 0; step = (t - c) / (float) rampLen;
        }
        float at (int i) const noexcept { const int k = pos + i + 1; return k >= len ? target : g0 + step * (float) k; }
        bool ramping() const noexcept { return pos < len; }
        void advance (int n) noexcept { pos = pos + n >= len ? len : pos + n; }
    };
    static constexpr double kGainRampMs = 5.0;
    int gainRampLen = 240;
    struct PadGain { GainRamp gl, gr; float tuneMul = 1; bool audible = false; dsp::SvfCoeffs svf; };
    std::array<PadGain, kMaxPads> padGain {};
    // v2 mixing: per-pad buffers (pads with processing) and bus buffers, preallocated in prepare (kMixCap samples);
    // blocks longer than kMixCap are processed in pieces
    int mixCap = 0;
    std::vector<float> padBuf, busBuf;                     // [pad][2][mixCap], [bus][2][mixCap]
    std::array<bool, kMaxPads> padTouched {}; std::array<bool, kMaxBuses> busTouched {};
    struct MixState   // heap: ~300 KB (test harnesses live on 1 MB Windows stacks)
    {
        std::array<std::array<dsp::SlotState, kMaxSlots>, kMaxPads> padSlot {};
        std::array<std::array<dsp::SlotState, kMaxSlots>, kMaxBuses> busSlot {};
        std::array<dsp::SlotState, kMaxSlots> masterSlot {};
        std::array<std::array<std::array<float, dsp::kMaxParams>, kMaxSlots>, kMaxPads> padEff {};
        std::array<std::array<std::array<float, dsp::kMaxParams>, kMaxSlots>, kMaxBuses> busEff {};
        std::array<std::array<float, dsp::kMaxParams>, kMaxSlots> masterEff {};
    };
    std::unique_ptr<MixState> mix { std::make_unique<MixState>() };
    struct BusGain { GainRamp gl, gr; };
    std::array<BusGain, kMaxBuses> busGain {}; std::array<bool, kMaxBuses> busGainInit {};
    void clearProcessingState();
    std::uint64_t sampleClock = 0;   // samples since prepare / reset (absolute control-rate phase of processing slots)
    std::array<float, kNumMacros> macroVal {};
    // effective (macro-applied) parameters of the current block
    struct PadOverride { float level = 0, pan = 0, tune = 0, cutoff = 0, res = 0; std::uint8_t has = 0; };
    std::array<PadOverride, kMaxPads> padOv {};
    std::array<float, kMaxBuses> busOvLevel {}, busOvPan {}; std::array<std::uint8_t, kMaxBuses> busOvHas {};
    float* padBufPtr (int pad, int ch) { return padBuf.data() + ((size_t) pad * 2 + (size_t) ch) * (size_t) mixCap; }
    float* busBufPtr (int bus, int ch) { return busBuf.data() + ((size_t) bus * 2 + (size_t) ch) * (size_t) mixCap; }
    void applyMacros();
    void finishMix (int n);
    void processPiece (float* const* outsL, float* const* outsR, int n, const juce::MidiBuffer& midi, const Transport& t, int eventFrom, int eventTo);
    bool firstBlock = true;

    // outputs during a block
    float* const* oL = nullptr; float* const* oR = nullptr;

    // transport / selection
    bool wasPlaying = false, havePrev = false;
    juce::int64 expectedPos = 0; double prevWallMs = -1; double prevPpqEnd = 0;
    std::array<int, kMaxPads> rrCounter {};
    std::array<int, kMaxPads> lastChoice {};
    std::uint64_t freeRng = 0x9E3779B97F4A7C15ull;
    std::array<juce::int64, kMaxPads> ordSample {}; std::array<int, kMaxPads> ordCount {};
    bool transportPlayingThisBlock = false; juce::int64 blockStartPos = 0; bool blockPosValid = false;
    // reset accounting: state before the last host reset, to classify the first block after it (GPT-M1-07/08)
    bool resetSeen = false, preResetPlaying = false; juce::int64 preResetExpected = 0; bool prevLooping = false;
    std::uint64_t blockCounter = 0;
    float lastOutPeak = 0;                 // |last output sample| over all outputs (audible cut at a host reset)

    // transport diagnostics
    std::atomic<bool> diagOn { false };
    juce::AbstractFifo diagFifo { 1024 };
    std::array<TransportEvent, 1024> diagBuf {};
    void diag (TransportEvent::Kind k, const Transport& t, int n, juce::int64 expected);

    // listen
    std::atomic<bool> listening { false };
    std::atomic<bool> stopAllRequested { false };
    std::atomic<bool> offline { false };
public:
    std::int64_t slotRuns = 0;   // processing-slot runs that did work (audio thread; tests read it on that thread)
    std::size_t fxPadCount() const { return current != nullptr ? current->fxPads.size() : 0; }
private:
    std::array<std::atomic<float>, kNumOutputs> outPeak {};
    std::array<std::atomic<float>, kMaxBuses> busPeak {};
    static void bumpPeak (std::atomic<float>& a, float v) noexcept { if (v > a.load (std::memory_order_relaxed)) a.store (v, std::memory_order_relaxed); }
    juce::AbstractFifo listenFifo { 256 };
    std::array<ListenEvent, 256> listenBuf {};

    // UI audition FIFO
    juce::AbstractFifo auditionFifo { 64 };
    std::array<std::pair<int, int>, 64> auditionBuf {};

    // test trigger
    struct TestHit { int pad, vel, offset; };
    std::array<TestHit, 256> testHits {}; int testHitCount = 0;   // single-threaded tests only

    EngineStats st;
    std::atomic<int> activeVoiceCount { 0 }, activeTrackerCount { 0 };
    std::array<std::atomic<std::uint64_t>, kMaxPads> padHits {};
};

// Selection key (DUDU-SEL-1): pure function, documented and golden-tested.
std::uint64_t selectionHash (juce::int64 msKey, int pad, int group, int ordinal) noexcept;
const char* srcKernelName() noexcept;   // "avx" | "sse2" | "scalar": High-quality SRC kernel chosen for this CPU
juce::int64 msKeyFromSamples (juce::int64 projectSample, double rate) noexcept;
} // namespace sd
