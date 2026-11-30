#include "sd/Engine.h"
#include "SrcDot.h"
#include <bitset>
#include <cstdlib>
#include "sd/RtCheck.h"
#include <algorithm>
#include <cmath>
#if defined (__SSE2__) || defined (_M_X64) || (defined (_M_IX86_FP) && _M_IX86_FP >= 2)
 #include <emmintrin.h>
 #define SD_HAS_SSE 1
#else
 #define SD_HAS_SSE 0
#endif

namespace sd
{
namespace
{
inline float dbToGain (double db) { return db <= -96.0 ? 0.0f : (float) std::pow (10.0, db / 20.0); }
inline std::uint64_t mix64 (std::uint64_t z)
{
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
constexpr int kStageAttack = 0, kStageHold = 1, kStageDecay = 2, kStageSustain = 3, kStageRelease = 4, kStageDone = 5;
} // namespace

// DUDU-SEL-1: splitmix64 chain over (msKey, pad, group, ordinal). Golden vectors: tests/test_selection.cpp.
std::uint64_t selectionHash (juce::int64 msKey, int pad, int group, int ordinal) noexcept
{
    std::uint64_t h = mix64 ((std::uint64_t) msKey);
    h = mix64 (h ^ (std::uint64_t) (std::uint32_t) pad);
    h = mix64 (h ^ ((std::uint64_t) (std::uint32_t) group << 16));
    h = mix64 (h ^ ((std::uint64_t) (std::uint32_t) ordinal << 32));
    return h;
}

juce::int64 msKeyFromSamples (juce::int64 projectSample, double rate) noexcept
{
    // integer arithmetic: round-half-up (sample * 1000 / rate), the rate rounded to an integer (all real rates are).
    // Rounding to nearest makes a note placed on a millisecond grid give the same key at every sample rate (X-15sr).
    const juce::int64 r = (juce::int64) std::llround (rate);
    if (r <= 0) return 0;
    const juce::int64 num = projectSample * 1000 * 2 + r;      // 2x + r, then floor-divide by 2r
    const juce::int64 den = 2 * r;
    return num >= 0 ? num / den : -((-num + den - 1) / den);
}

// enabled slots of known types, parameters resolved to block order with defaults and clamping. The limiter is allowed on
// buses and the master only (13 §4.7).
static std::vector<RtSlot> rtSlots (const std::vector<Slot>& fx, bool allowLimiter)
{
    std::vector<RtSlot> out;
    for (size_t k = 0; k < fx.size(); ++k)
    {
        const auto& sl = fx[k];
        if (! sl.enabled) continue;
        const auto t = dsp::blockTypeFromName (sl.type.toRawUTF8());
        if (t == dsp::BlockType::None || (t == dsp::BlockType::Limiter && ! allowLimiter)) continue;
        RtSlot r; r.type = t; r.kitSlot = (int) k;
        const auto* info = dsp::paramInfo (t);
        for (int i = 0; i < dsp::paramCount (t); ++i)
        {
            const auto* v = sl.params.getVarPointer (info[i].name);
            const float x = v != nullptr ? (float) (double) *v : info[i].def;
            r.params[(size_t) i] = juce::jlimit (info[i].min, info[i].max, x);
        }
        out.push_back (r);
    }
    return out;
}

std::unique_ptr<KitSnapshot> buildSnapshot (const Kit& kit, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples)
{
    auto s = std::make_unique<KitSnapshot>();
    s->quality = kit.quality; s->highQualityRender = kit.highQualityRender; s->rrResetNote = kit.rrResetNote; s->maxVoices = juce::jlimit (8, 128, kit.maxVoices);
    for (int i = 0; i < kMaxPads; ++i)
    {
        const auto& p = kit.pads[(size_t) i];
        auto& r = s->pads[(size_t) i];
        if (! p.used) continue;
        r.used = true; r.layerMode = p.layerMode; r.randomMode = p.randomMode; r.playMode = p.playMode;
        r.velSens = (float) p.velSens; r.env = p.env; r.chokeGroup = p.chokeGroup; r.polyLimit = juce::jlimit (1, 16, p.polyLimit);
        r.output = juce::jlimit (0, kNumAux, p.output);
        for (size_t li = 0; li < p.layers.size(); ++li)
        {
            const auto& l = p.layers[li];
            RtLayer rl;
            if ((size_t) i < samples.size() && li < samples[(size_t) i].size()) rl.data = samples[(size_t) i][li];
            if (rl.data)
            {
                const auto frames = rl.data->frames; const double rate = rl.data->rate;
                rl.start = juce::jlimit<juce::int64> (0, frames - 1, l.start);
                rl.end = l.end < 0 ? frames : juce::jlimit<juce::int64> (rl.start + 1, frames, l.end);
                rl.fadeInFrames = l.fadeInMs * rate / 1000.0;
                rl.fadeOutFrames = l.fadeOutMs * rate / 1000.0;
                if (rl.end < frames) rl.fadeOutFrames = std::max (rl.fadeOutFrames, 0.001 * rate);   // declick a trimmed end
            }
            rl.reverse = l.reverse; rl.gain = dbToGain (l.gainDb);
            rl.baseTuneSemis = l.tuneSemis + p.tuneCents / 100.0;
            rl.velLo = l.velLo; rl.velHi = l.velHi;
            rl.velFadeLo = l.velFadeLo; rl.velFadeHi = l.velFadeHi; rl.probability = l.probability;
            r.layers.push_back (std::move (rl));
        }
        for (auto& n : p.notes)
            if (n.note >= 0 && n.note < 128) s->byNote[(size_t) n.note].push_back ({ (std::int16_t) i, (std::int8_t) n.channel });
        // v2 routing / processing
        r.bus = (p.bus >= 0 && p.bus < kMaxBuses && kit.buses[(size_t) p.bus].used) ? p.bus : -1;
        r.filterType = p.filter.type; r.cutoffHz = (float) p.filter.cutoffHz; r.resonance = (float) p.filter.resonance;
        r.pitchEnv = p.pitchEnv;
        r.fx = rtSlots (p.fx, false);
        if (! r.fx.empty()) s->fxPads.push_back ((std::int16_t) i);
    }
    for (int b = 0; b < kMaxBuses; ++b)
    {
        const auto& kb = kit.buses[(size_t) b]; auto& rb = s->buses[(size_t) b];
        if (! kb.used) continue;
        rb.used = true; rb.output = juce::jlimit (0, kNumAux, kb.output); rb.levelDb = (float) kb.levelDb; rb.pan = (float) kb.pan;
        rb.mute = kb.mute; rb.solo = kb.solo; rb.fx = rtSlots (kb.fx, true);
        s->anySoloBus |= kb.solo;
    }
    s->masterFx = rtSlots (kit.masterFx, true);
    s->macroTargets.reserve ((size_t) kMaxMacroTargetsTotal);
    for (int m = 0; m < kNumMacros; ++m)
        for (auto& t : kit.macros[(size_t) m].targets)
        {
            // GPT-BETA-11: bounded count, finite values, clamped into the target's range – also for kits built in code
            if ((int) s->macroTargets.size() >= kMaxMacroTargetsTotal) break;
            double lo, hi;
            if (! std::isfinite (t.min) || ! std::isfinite (t.max) || ! macroTargetRange (kit, t.path, lo, hi)) continue;
            juce::StringArray tk; tk.addTokens (t.path, ".", "");
            RtMacroTarget mt; mt.macro = (std::uint8_t) m; mt.min = (float) juce::jlimit (lo, hi, t.min); mt.max = (float) juce::jlimit (lo, hi, t.max);
            auto slotParam = [&] (const std::vector<RtSlot>& fx, int kitSlot, const juce::String& name, std::int16_t& slotOut, std::int16_t& paramOut)
            {
                for (size_t k = 0; k < fx.size(); ++k)
                    if (fx[k].kitSlot == kitSlot) { const int pi = dsp::paramIndex (fx[k].type, name.toRawUTF8()); if (pi < 0) return false; slotOut = (std::int16_t) k; paramOut = (std::int16_t) pi; return true; }
                return false;
            };
            bool ok = false;
            if (tk.size() >= 3 && tk[0] == "pad")
            {
                const int pi = tk[1].getIntValue(); if (pi < 0 || pi >= kMaxPads || ! s->pads[(size_t) pi].used) continue;
                mt.a = (std::int16_t) pi;
                if (tk.size() == 3)
                {
                    const auto& w = tk[2]; ok = true;
                    if (w == "level") mt.kind = RtMacroTarget::PadLevel; else if (w == "pan") mt.kind = RtMacroTarget::PadPan;
                    else if (w == "tune") mt.kind = RtMacroTarget::PadTune; else if (w == "cutoff") mt.kind = RtMacroTarget::PadCutoff;
                    else if (w == "res") mt.kind = RtMacroTarget::PadRes; else ok = false;
                }
                else if (tk.size() == 5 && tk[2] == "fx") { mt.kind = RtMacroTarget::PadSlot; ok = slotParam (s->pads[(size_t) pi].fx, tk[3].getIntValue(), tk[4], mt.b, mt.c); }
            }
            else if (tk.size() >= 3 && tk[0] == "bus")
            {
                const int bi = tk[1].getIntValue(); if (bi < 0 || bi >= kMaxBuses || ! s->buses[(size_t) bi].used) continue;
                mt.a = (std::int16_t) bi;
                if (tk.size() == 3) { ok = true; if (tk[2] == "level") mt.kind = RtMacroTarget::BusLevel; else if (tk[2] == "pan") mt.kind = RtMacroTarget::BusPan; else ok = false; }
                else if (tk.size() == 5 && tk[2] == "fx") { mt.kind = RtMacroTarget::BusSlot; ok = slotParam (s->buses[(size_t) bi].fx, tk[3].getIntValue(), tk[4], mt.b, mt.c); }
            }
            else if (tk.size() == 4 && tk[0] == "master" && tk[1] == "fx") { mt.kind = RtMacroTarget::MasterSlot; ok = slotParam (s->masterFx, tk[2].getIntValue(), tk[3], mt.b, mt.c); }
            if (ok) s->macroTargets.push_back (mt);
        }
    return s;
}

// ================================================================================================ lifecycle
Engine::Engine (EngineConfig c) : cfg (c)
{
    sinc = &SincBank::get();
    voices.resize (128);
    const int tcap = cfg.ideal ? 16384 : cfg.trackerCapacity;
    trackers.v.resize ((size_t) tcap); trackers.order.reserve ((size_t) tcap); trackers.freeList.reserve ((size_t) tcap);
    for (int i = tcap - 1; i >= 0; --i) trackers.freeList.push_back (i);
    const int ocap = cfg.ideal ? 0 : cfg.overflowCapacity;
    overflow.v.resize ((size_t) ocap); overflow.order.reserve ((size_t) ocap); overflow.freeList.reserve ((size_t) ocap);
    for (int i = ocap - 1; i >= 0; --i) overflow.freeList.push_back (i);
}

Engine::~Engine()
{
    // host contract: no audio callback runs concurrently with destruction
    hardClear();
    collectGarbage();
    delete pending.exchange (nullptr);
    for (auto& r : retiring) { delete r; r = nullptr; }
    delete current; current = nullptr;
}

void Engine::prepare (double rate, int block)
{
    hardClear();
    hostRate = rate > 0 ? rate : 48000; maxBlock = block;
    // v2 mix buffers: per pad (pads with processing) and per bus, kMaxPads x 2 x cap floats (cap <= 2048: 2 MB)
    mixCap = juce::jlimit (256, 2048, block > 0 ? block : 512);
    padBuf.assign ((size_t) kMaxPads * 2 * (size_t) mixCap, 0.0f);
    busBuf.assign ((size_t) kMaxBuses * 2 * (size_t) mixCap, 0.0f);
    clearProcessingState();
    fadeSamples = std::max (1, (int) std::lround (cfg.fadeMs * 0.001 * hostRate));
    shortFadeSamples = std::max (1, (int) std::lround (cfg.shortFadeMs * 0.001 * hostRate));
    gainRampLen = std::max (1, (int) std::lround (kGainRampMs * 0.001 * hostRate));
    resetSelection(); havePrev = false; firstBlock = true; prevWallMs = -1;
    takePendingSnapshot();
    collectGarbage();
}

size_t Engine::memoryFootprintBytes() const
{
    auto pool = [] (const FadePool& f) { return f.v.capacity() * sizeof (Voice) + (f.order.capacity() + f.freeList.capacity()) * sizeof (int); };
    return sizeof (*this) + voices.capacity() * sizeof (Voice) + pool (trackers) + pool (overflow);
}

void Engine::releaseResources() { hardClear(); havePrev = false; collectGarbage(); }

void Engine::clearProcessingState()
{   // host reset / bypass / prepare: processing tails are discarded like voices (reset contract, GPT-M1-07)
    for (auto& a : mix->padSlot) for (auto& x : a) x.reset (dsp::BlockType::None);
    for (auto& a : mix->busSlot) for (auto& x : a) x.reset (dsp::BlockType::None);
    for (auto& x : mix->masterSlot) x.reset (dsp::BlockType::None);
    padTouched.fill (false); busTouched.fill (false); busGainInit.fill (false);
    sampleClock = 0;
}

void Engine::lifecycleReset()
{
    // remember where the transport was, so the first block after the reset can be classified (loop wrap / seek / start)
    if (havePrev) { resetSeen = true; preResetPlaying = wasPlaying; preResetExpected = expectedPos; }
    if (lastOutPeak > 0.001f) st.resetsCuttingAudio.fetch_add (1, std::memory_order_relaxed);
    if (diagOn.load (std::memory_order_relaxed)) { Transport t; t.playing = wasPlaying; t.looping = prevLooping; diag (TransportEvent::Reset, t, 0, expectedPos); }
    lastOutPeak = 0;
    hardClear(); resetSelection(); havePrev = false; firstBlock = true; clearProcessingState();
    st.lifecycleClears.fetch_add (1, std::memory_order_relaxed);
}

void Engine::diag (TransportEvent::Kind k, const Transport& t, int n, juce::int64 expected)
{
    if (diagFifo.getFreeSpace() < 1) { st.diagDropped.fetch_add (1, std::memory_order_relaxed); return; }   // bounded: drop and count
    TransportEvent e;
    e.kind = (std::uint8_t) k; e.n = n; e.block = blockCounter; e.pos = t.timeInSamples; e.expected = expected;
    e.flags = (std::uint8_t) ((t.playing ? 1 : 0) | (t.looping ? 2 : 0) | (t.hasPpq ? 4 : 0) | (t.hasLoop ? 8 : 0) | (t.hasPosition ? 16 : 0));
    e.ppq = t.ppq; e.loopStart = t.loopStartPpq; e.loopEnd = t.loopEndPpq; e.bpm = t.bpm; e.level = lastOutPeak;
    const auto scope = diagFifo.write (1);
    diagBuf[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)] = e;
}

int Engine::readTransportEvents (TransportEvent* dest, int max)
{
    const auto scope = diagFifo.read (std::min (max, diagFifo.getNumReady()));
    int k = 0;
    for (int i = 0; i < scope.blockSize1; ++i) dest[k++] = diagBuf[(size_t) (scope.startIndex1 + i)];
    for (int i = 0; i < scope.blockSize2; ++i) dest[k++] = diagBuf[(size_t) (scope.startIndex2 + i)];
    return k;
}

void Engine::resetSelection()
{
    rrCounter.fill (0); lastChoice.fill (-1); ordSample.fill (-1); ordCount.fill (0);
}

// ================================================================================================ snapshots
bool Engine::publish (std::unique_ptr<KitSnapshot> s)
{
    {
        std::lock_guard<std::mutex> g (publishMutex);
        if (s->revision != 0 && s->revision < lastRevision) { st.stalePublishDropped.fetch_add (1, std::memory_order_relaxed); return false; }
        if (s->revision != 0) lastRevision = s->revision;
        s->generation = ++generationCounter; s->rtRefs = 0;
        delete pending.exchange (s.release(), std::memory_order_acq_rel);   // an untaken pending snapshot was never seen by audio
    }
    collectGarbage();
    return true;
}

void Engine::collectGarbage()
{
    std::lock_guard<std::mutex> g (reclaimMutex);   // single FIFO consumer at a time (message thread, loader, host state thread)
    const auto scope = retireFifo.read (retireFifo.getNumReady());
    for (int i = 0; i < scope.blockSize1; ++i) { delete retireSlots[(size_t) (scope.startIndex1 + i)]; retireSlots[(size_t) (scope.startIndex1 + i)] = nullptr; }
    for (int i = 0; i < scope.blockSize2; ++i) { delete retireSlots[(size_t) (scope.startIndex2 + i)]; retireSlots[(size_t) (scope.startIndex2 + i)] = nullptr; }
}

bool Engine::pushRetired (KitSnapshot* s)
{
    if (retireFifo.getFreeSpace() < 1) return false;
    const auto scope = retireFifo.write (1);
    retireSlots[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)] = s;
    st.snapshotsRetired.fetch_add (1, std::memory_order_relaxed);
    return true;
}

void Engine::takePendingSnapshot()
{
    for (auto& r : retiring)
        if (r != nullptr && r->rtRefs == 0 && pushRetired (r)) r = nullptr;
    if (pending.load (std::memory_order_acquire) == nullptr) return;
    // need somewhere to park the current snapshot if voices still use it
    KitSnapshot** slot = nullptr;
    if (current != nullptr && (current->rtRefs > 0 || retireFifo.getFreeSpace() < 1))
    {
        for (auto& r : retiring) if (r == nullptr) { slot = &r; break; }
        if (slot == nullptr) { st.snapshotDeferred.fetch_add (1, std::memory_order_relaxed); return; }   // try next block
    }
    auto* s = pending.exchange (nullptr, std::memory_order_acq_rel);
    if (s == nullptr) return;
    auto* old = current;
    current = s;
    st.snapshotsTaken.fetch_add (1, std::memory_order_relaxed);
    if (old != nullptr) { if (slot != nullptr) *slot = old; else pushRetired (old); }
}

void Engine::releaseSnapshotRef (KitSnapshot* s)
{
    if (s == nullptr) return;
    --s->rtRefs;
    // parked snapshots are pushed to the reclaimer at the next block start (takePendingSnapshot)
}

// ================================================================================================ voices
void Engine::startEnvelope (Voice& v)
{
    const auto& e = v.snap->pads[(size_t) v.pad].env;
    v.envLevel = 0; v.stage = kStageAttack;
    const juce::int64 a = (juce::int64) std::llround (e.attackMs * 0.001 * hostRate);
    if (a > 0) { v.envStep = 1.0 / (double) a; v.stageLeft = a; return; }
    v.envLevel = 1; v.stage = kStageHold;
    const juce::int64 h = (juce::int64) std::llround (e.holdMs * 0.001 * hostRate);
    if (h > 0) { v.envStep = 0; v.stageLeft = h; return; }
    v.stage = kStageDecay;
    const juce::int64 d = (juce::int64) std::llround (e.decayMs * 0.001 * hostRate);
    if (d > 0) { v.envStep = (e.sustain - 1.0) / (double) d; v.stageLeft = d; return; }
    v.envLevel = e.sustain; v.stage = e.sustain > 0 ? kStageSustain : kStageDone; v.envStep = 0; v.stageLeft = 0;
}

void Engine::releaseEnvelope (Voice& v)
{
    if (v.stage >= kStageRelease) return;
    const auto& e = v.snap->pads[(size_t) v.pad].env;
    const juce::int64 r = std::max<juce::int64> (1, (juce::int64) std::llround (std::max (0.5, e.releaseMs) * 0.001 * hostRate));
    v.released = true; v.stage = kStageRelease; v.envStep = -v.envLevel / (double) r; v.stageLeft = r;
}

bool Engine::startFade (FadePool& fp, const Voice& v, int rampSamples)
{
    if (fp.freeList.empty()) return false;
    const int idx = fp.freeList.back(); fp.freeList.pop_back();
    auto& t = fp.v[(size_t) idx];
    t = v; t.fading = true; t.on = true;
    t.rampLeft = rampSamples; t.rampStep = -t.ramp / (float) rampSamples;
    fp.order.push_back (idx);
    return true;
}

void Engine::toTracker (Voice& v, bool isSteal)
{
    if (! v.on) return;
    juce::ignoreUnused (isSteal);
    v.ramp = 1.0f;
    if (startFade (trackers, v, fadeSamples)) st.trackersStarted.fetch_add (1, std::memory_order_relaxed);
    else if (startFade (overflow, v, shortFadeSamples)) st.overflowed.fetch_add (1, std::memory_order_relaxed);
    else { st.hardCuts.fetch_add (1, std::memory_order_relaxed); releaseSnapshotRef (v.snap); }
    v.on = false; v.snap = nullptr;   // reference moved to the tracker (or released)
}

void Engine::fadeAll (bool countAsStale)
{
    juce::ignoreUnused (countAsStale);
    for (auto& v : voices) if (v.on) toTracker (v, false);
}

void Engine::releaseGatePads()
{
    for (auto& v : voices)
        if (v.on && v.snap->pads[(size_t) v.pad].playMode == PlayMode::Gate) releaseEnvelope (v);
}

void Engine::hardClear()
{
    for (auto& v : voices) if (v.on) { releaseSnapshotRef (v.snap); v.on = false; v.snap = nullptr; }
    for (FadePool* fp : { &trackers, &overflow })
    {
        for (int idx : fp->order) { auto& t = fp->v[(size_t) idx]; if (t.on) { releaseSnapshotRef (t.snap); t.on = false; t.snap = nullptr; } fp->freeList.push_back (idx); }
        fp->order.clear();
    }
    for (auto& r : retiring)
        if (r != nullptr && r->rtRefs == 0 && pushRetired (r)) r = nullptr;
    publishCounts();
}

Engine::Voice* Engine::allocVoice (int pad)
{
    const int maxV = current != nullptr ? std::min ((int) voices.size(), current->maxVoices) : (int) voices.size();
    for (int i = 0; i < maxV; ++i) if (! voices[(size_t) i].on) return &voices[(size_t) i];
    st.poolFull.fetch_add (1, std::memory_order_relaxed);
    // steal order: oldest on the same pad -> oldest released -> quietest
    Voice* pick = nullptr;
    for (int i = 0; i < maxV; ++i) { auto& v = voices[(size_t) i]; if (v.pad == pad && (pick == nullptr || v.age < pick->age)) pick = &v; }
    if (pick == nullptr) for (int i = 0; i < maxV; ++i) { auto& v = voices[(size_t) i]; if (v.released && (pick == nullptr || v.age < pick->age)) pick = &v; }
    if (pick == nullptr) for (int i = 0; i < maxV; ++i) { auto& v = voices[(size_t) i]; if (pick == nullptr || v.lastAmp < pick->lastAmp) pick = &v; }
    st.steals.fetch_add (1, std::memory_order_relaxed);
    toTracker (*pick, true);
    return pick;
}

int Engine::chooseLayers (int pad, const RtPad& p, int vel, juce::int64 projectSample, bool posValid, int* out)
{
    int cand[kMaxLayers]; int n = 0;
    if (p.layerMode == LayerMode::Stack)
    {   // v2: every layer plays, velocity ranges ignored
        for (int i = 0; i < (int) p.layers.size() && i < kMaxLayers; ++i) out[n++] = i;
        return n;
    }
    for (int i = 0; i < (int) p.layers.size() && n < kMaxLayers; ++i)
        if (vel >= p.layers[(size_t) i].velLo && vel <= p.layers[(size_t) i].velHi
            && (p.layerMode != LayerMode::Probability || p.layers[(size_t) i].probability > 0.0)) cand[n++] = i;
    if (n == 0) return 0;
    if (p.layerMode == LayerMode::Velocity || n == 1) { for (int i = 0; i < n; ++i) out[i] = cand[i]; if (n == 1) lastChoice[(size_t) pad] = cand[0]; return n; }
    int choice = 0;
    if (p.layerMode == LayerMode::RoundRobin)
    {
        choice = rrCounter[(size_t) pad] % n; rrCounter[(size_t) pad] = (rrCounter[(size_t) pad] + 1) % 65536;
    }
    else
    {
        const bool reproducible = p.randomMode != RandomMode::Free && posValid && transportPlayingThisBlock;
        std::uint64_t h;
        if (reproducible)
        {
            if (ordSample[(size_t) pad] != projectSample) { ordSample[(size_t) pad] = projectSample; ordCount[(size_t) pad] = 0; }
            const int ordinal = ordCount[(size_t) pad]++;
            h = selectionHash (msKeyFromSamples (projectSample, hostRate), pad, cand[0], ordinal);
        }
        else { freeRng ^= freeRng << 13; freeRng ^= freeRng >> 7; freeRng ^= freeRng << 17; h = mix64 (freeRng); }
        if (p.layerMode == LayerMode::Probability)
        {   // v2: weighted choice; the same reproducible / free sources as Random (no-repeat does not apply)
            double sum = 0; for (int i = 0; i < n; ++i) sum += p.layers[(size_t) cand[i]].probability;
            const double u = (double) (h >> 11) * (1.0 / 9007199254740992.0) * sum;
            double acc = 0; choice = n - 1;
            for (int i = 0; i < n; ++i) { acc += p.layers[(size_t) cand[i]].probability; if (u < acc) { choice = i; break; } }
        }
        else
        {
            choice = (int) (h % (std::uint64_t) n);
            if (p.randomMode == RandomMode::ReproducibleNoRepeat && n > 1 && cand[choice] == lastChoice[(size_t) pad])
                choice = (choice + 1 + (int) ((h >> 32) % (std::uint64_t) (n - 1))) % n;
        }
    }
    out[0] = cand[choice]; lastChoice[(size_t) pad] = cand[choice];
    return 1;
}

void Engine::startPadHit (int pad, int note, int channel, int vel, juce::int64 projectSample, bool posValid)
{
    const RtPad& p = current->pads[(size_t) pad];
    if (! p.used || p.layers.empty()) return;
    padHits[(size_t) pad].fetch_add (1, std::memory_order_relaxed);
    // choose first: a hit that will not sound (no layer for this velocity, or only missing/unloadable samples) must not
    // choke or steal anything (GPT-M1-04). Selection state still advances, so the layer sequence does not depend on
    // which files happen to be missing.
    int chosen[kMaxLayers];
    const int n = chooseLayers (pad, p, vel, projectSample, posValid, chosen);
    int playable = 0;
    for (int k = 0; k < n; ++k) if (p.layers[(size_t) chosen[k]].data) ++playable;
    if (playable < n) st.missingSampleHits.fetch_add (1, std::memory_order_relaxed);
    if (playable == 0) return;
    // choke group: other pads in the same group fade out (5 ms)
    if (p.chokeGroup > 0)
        for (auto& v : voices)
            if (v.on && v.pad != pad && v.snap->pads[(size_t) v.pad].chokeGroup == p.chokeGroup) { st.chokes.fetch_add (1, std::memory_order_relaxed); toTracker (v, false); }
    // per-pad polyphony, counted in hits: a hit is active while any of its voices is on (all voices of a hit share
    // `age`); the oldest hit is stolen as a whole (GPT-M1-03)
    for (;;)
    {
        std::uint64_t ids[17]; int hits = 0; std::uint64_t oldest = ~0ull;
        for (auto& v : voices)
        {
            if (! v.on || v.pad != pad) continue;
            bool seen = false;
            for (int i = 0; i < hits; ++i) if (ids[i] == v.age) { seen = true; break; }
            if (! seen && hits < 17) ids[hits++] = v.age;
            oldest = std::min (oldest, v.age);
        }
        if (hits < p.polyLimit) break;
        for (auto& v : voices) if (v.on && v.pad == pad && v.age == oldest) { st.steals.fetch_add (1, std::memory_order_relaxed); toTracker (v, true); }
    }
    const std::uint64_t age = ++ageCounter;
    const float vn = (float) vel / 127.0f;
    const float velGain = (1.0f - p.velSens) + p.velSens * vn * vn;
    for (int k = 0; k < n; ++k)
    {
        const RtLayer& l = p.layers[(size_t) chosen[k]];
        if (! l.data) continue;
        Voice* v = allocVoice (pad);
        *v = Voice();
        v->on = true; v->snap = current; ++current->rtRefs;
        v->data = l.data.get(); v->layer = &l; v->pad = pad; v->note = note; v->channel = channel; v->output = p.output;
        v->age = age;
        v->svf.reset(); v->penvT = 0;
        float xf = 1.0f;   // v2 velocity crossfade (Velocity mode): linear ramps inside the range edges
        if (p.layerMode == LayerMode::Velocity)
        {
            if (l.velFadeLo > 0) xf *= juce::jlimit (0.0f, 1.0f, (float) (vel - l.velLo + 1) / (float) (l.velFadeLo + 1));
            if (l.velFadeHi > 0) xf *= juce::jlimit (0.0f, 1.0f, (float) (l.velHi - vel + 1) / (float) (l.velFadeHi + 1));
        }
        v->velGain = velGain * l.gain * xf;
        const double inc = (l.data->rate / hostRate) * std::pow (2.0, l.baseTuneSemis / 12.0);
        v->baseInc = l.reverse ? -inc : inc;
        v->pos = l.reverse ? (double) (l.end - 1) : (double) l.start;
        if (inc * (double) padGain[(size_t) pad].tuneMul > kValidatedMaxRatio) st.highRatioVoices.fetch_add (1, std::memory_order_relaxed);
        if (p.output > 0 && (oL == nullptr || oL[p.output] == nullptr)) st.discardedOutputVoices.fetch_add (1, std::memory_order_relaxed);
        startEnvelope (*v);
        st.voicesStarted.fetch_add (1, std::memory_order_relaxed);
    }
}

void Engine::noteOn (int note, int channel, int vel, juce::int64 projectSample, bool posValid, int)
{
    st.noteOns.fetch_add (1, std::memory_order_relaxed);
    if (current == nullptr) return;
    if (note == current->rrResetNote) { rrCounter.fill (0); st.rrResets.fetch_add (1, std::memory_order_relaxed); }
    // a pad is hit at most once per MIDI event, even when a wildcard and a channel-specific mapping both match (GPT-M1-02)
    std::bitset<kMaxPads> hit;
    for (auto& t : current->byNote[(size_t) note])
        if ((t.channel == 0 || t.channel == channel) && ! hit.test ((size_t) t.pad)) { hit.set ((size_t) t.pad); startPadHit (t.pad, note, channel, vel, projectSample, posValid); }
}

void Engine::noteOff (int note, int channel)
{
    for (auto& v : voices)
        if (v.on && v.note == note && v.channel == channel && v.snap->pads[(size_t) v.pad].playMode == PlayMode::Gate) releaseEnvelope (v);
}

void Engine::handleMidi (const juce::MidiMessage& m, juce::int64 projectSample, bool posValid)
{
    const bool isOn = m.isNoteOn (false), isOff = m.isNoteOff (true);
    if ((isOn || isOff) && listening.load (std::memory_order_relaxed) && listenFifo.getFreeSpace() > 0)
    {
        const auto scope = listenFifo.write (1);
        listenBuf[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)] = { (std::uint8_t) m.getNoteNumber(), (std::uint8_t) m.getChannel(), m.getVelocity(), (std::uint8_t) (isOn ? 1 : 0) };
    }
    if (isOn) noteOn (m.getNoteNumber(), m.getChannel(), std::max<int> (1, m.getVelocity()), projectSample, posValid, 0);
    else if (isOff) noteOff (m.getNoteNumber(), m.getChannel());
    // channel mode messages act on their own channel only (MIDI 1.0: CC 123 All Notes Off, CC 120 All Sound Off).
    // Voices started from the editor (channel 0) are not MIDI-channel voices and are not affected (GPT-M1-01).
    else if (m.isAllNotesOff())
    {
        const int ch = m.getChannel();
        for (auto& v : voices) if (v.on && v.channel == ch && v.snap->pads[(size_t) v.pad].playMode == PlayMode::Gate) releaseEnvelope (v);
    }
    else if (m.isAllSoundOff())
    {
        const int ch = m.getChannel();
        for (auto& v : voices) if (v.on && v.channel == ch) toTracker (v, false);
    }
}

int Engine::readListen (ListenEvent* dest, int max)
{
    const auto scope = listenFifo.read (std::min (max, listenFifo.getNumReady()));
    int k = 0;
    for (int i = 0; i < scope.blockSize1; ++i) dest[k++] = listenBuf[(size_t) (scope.startIndex1 + i)];
    for (int i = 0; i < scope.blockSize2; ++i) dest[k++] = listenBuf[(size_t) (scope.startIndex2 + i)];
    return k;
}

void Engine::audition (int pad, int velocity)
{
    if (auditionFifo.getFreeSpace() < 1) return;
    const auto scope = auditionFifo.write (1);
    auditionBuf[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)] = { pad, velocity };
}

void Engine::triggerForTest (int pad, int velocity, int offset)
{
    if (testHitCount < (int) testHits.size()) testHits[(size_t) testHitCount++] = { pad, velocity, offset };
}

// ================================================================================================ transport
void Engine::handleTransport (const Transport& t, int n)
{
    const bool playing = t.playing && t.hasPosition;
    transportPlayingThisBlock = playing; blockPosValid = t.hasPosition; blockStartPos = t.timeInSamples;
    const bool dg = diagOn.load (std::memory_order_relaxed);
    if (dg && t.looping != prevLooping) diag (TransportEvent::LoopFlagChange, t, n, expectedPos);
    if (havePrev)
    {
        if (playing && wasPlaying)
        {
            if (std::llabs (t.timeInSamples - expectedPos) > 1)
            {
                bool wrap = t.looping && t.timeInSamples < expectedPos;
                if (wrap && t.hasLoop && t.hasPpq)
                {
                    const double blockPpq = (double) n / hostRate * t.bpm / 60.0;
                    wrap = std::abs (t.ppq - t.loopStartPpq) <= blockPpq + 1e-6;
                }
                if (dg) diag (wrap ? TransportEvent::Wrap : TransportEvent::Seek, t, n, expectedPos);
                if (wrap) { st.loopWraps.fetch_add (1, std::memory_order_relaxed); resetSelection(); }
                else { st.seeks.fetch_add (1, std::memory_order_relaxed); fadeAll (false); resetSelection(); }
            }
        }
        else if (playing && ! wasPlaying) { if (dg) diag (TransportEvent::Start, t, n, expectedPos); st.starts.fetch_add (1, std::memory_order_relaxed); resetSelection(); }
        else if (! playing && wasPlaying) { if (dg) diag (TransportEvent::Stop, t, n, expectedPos); st.stops.fetch_add (1, std::memory_order_relaxed); releaseGatePads(); }
        else if (t.wallClockMs > 0 && prevWallMs > 0 && t.wallClockMs - prevWallMs > cfg.staleGapMs)
        {
            if (dg) diag (TransportEvent::Stale, t, n, expectedPos);
            st.staleFades.fetch_add (1, std::memory_order_relaxed); fadeAll (true);
        }
    }
    else
    {
        if (playing) resetSelection();
        if (resetSeen)
        {   // first block after a host reset: account for the transition the host signalled with the reset (the voices
            // and the selection were already cleared by lifecycleReset)
            if (dg) diag (TransportEvent::FirstAfterReset, t, n, preResetExpected);
            if (playing && preResetPlaying)
            {
                if (t.timeInSamples == preResetExpected) {}
                else if (t.looping && t.timeInSamples < preResetExpected) { if (dg) diag (TransportEvent::WrapViaReset, t, n, preResetExpected); st.loopWrapsViaReset.fetch_add (1, std::memory_order_relaxed); }
                else { if (dg) diag (TransportEvent::SeekViaReset, t, n, preResetExpected); st.seeksViaReset.fetch_add (1, std::memory_order_relaxed); }
            }
            else if (playing) { if (dg) diag (TransportEvent::StartViaReset, t, n, preResetExpected); st.startsViaReset.fetch_add (1, std::memory_order_relaxed); }
            resetSeen = false;
        }
    }
    // the blocks that reach the loop end: what the host reports just before a wrap
    if (dg && playing && t.hasLoop && t.hasPpq && t.loopEndPpq > t.loopStartPpq)
    {
        const double blockPpq = (double) n / hostRate * t.bpm / 60.0;
        if (t.ppq + 2.0 * blockPpq >= t.loopEndPpq && t.ppq < t.loopEndPpq + blockPpq) diag (TransportEvent::NearLoopEnd, t, n, expectedPos);
    }
    havePrev = true; wasPlaying = playing; prevLooping = t.looping; expectedPos = t.timeInSamples + n;
    if (t.wallClockMs > 0) prevWallMs = t.wallClockMs;
}

// ================================================================================================ SRC dot products
// v0.1.1 (GPT-M1-10): the sinc dot products of up to kChunk output samples are computed in one call, by the widest
// kernel this CPU supports (AVX if the CPU and OS support it, otherwise SSE2, otherwise scalar). All three use the same
// canonical order – 8 partial sums over taps t+j (t = 0, 8, 16 …), folded as (p[j] + p[j+4]), then
// (q0 + q1) + (q2 + q3) – with separate IEEE single multiplies and adds (no FMA), so they give identical bits and
// renders stay bit-identical across CPUs and platforms. (v0.1.0 used 4 partial sums; the golden references were
// regenerated for v0.1.1 and differ from v0.1.0 by rounding only, see tests/test_golden.cpp.)
namespace
{
constexpr int kChunk = 64;

template <bool Stereo>
void dotScalar (const DotIn& d, float* a, float* b)
{
    for (int k = 0; k < d.count; ++k)
    {
        const float* r0 = d.table + (size_t) d.ph[k] * (size_t) d.taps; const float* r1 = r0 + d.taps;
        const float* s0 = d.sL + (d.ip[k] - (d.half - 1)); const float* s1 = d.sR + (d.ip[k] - (d.half - 1));
        const float w = d.w[k];
        float pl[8] = {}, pr[8] = {};
        for (int t = 0; t < d.taps; t += 8)
            for (int j = 0; j < 8; ++j)
            {
                const float kk = r0[t + j] + w * (r1[t + j] - r0[t + j]);
                pl[j] = pl[j] + s0[t + j] * kk;
                if (Stereo) pr[j] = pr[j] + s1[t + j] * kk;
            }
        const float q0 = pl[0] + pl[4], q1 = pl[1] + pl[5], q2 = pl[2] + pl[6], q3 = pl[3] + pl[7];
        a[k] = (q0 + q1) + (q2 + q3);
        if (Stereo) { const float u0 = pr[0] + pr[4], u1 = pr[1] + pr[5], u2 = pr[2] + pr[6], u3 = pr[3] + pr[7]; b[k] = (u0 + u1) + (u2 + u3); }
    }
}

#if SD_HAS_SSE
inline float hsum4 (__m128 v) { alignas (16) float q[4]; _mm_store_ps (q, v); return (q[0] + q[1]) + (q[2] + q[3]); }
template <bool Stereo>
void dotSse (const DotIn& d, float* a, float* b)
{
    for (int k = 0; k < d.count; ++k)
    {
        const float* r0 = d.table + (size_t) d.ph[k] * (size_t) d.taps; const float* r1 = r0 + d.taps;
        const float* s0 = d.sL + (d.ip[k] - (d.half - 1)); const float* s1 = d.sR + (d.ip[k] - (d.half - 1));
        const __m128 wv = _mm_set1_ps (d.w[k]);
        __m128 al = _mm_setzero_ps(), ah = _mm_setzero_ps(), bl = _mm_setzero_ps(), bh = _mm_setzero_ps();
        for (int t = 0; t < d.taps; t += 8)
        {
            const __m128 k0 = _mm_loadu_ps (r0 + t), k1 = _mm_loadu_ps (r1 + t);
            const __m128 k4 = _mm_loadu_ps (r0 + t + 4), k5 = _mm_loadu_ps (r1 + t + 4);
            const __m128 kl = _mm_add_ps (k0, _mm_mul_ps (wv, _mm_sub_ps (k1, k0)));
            const __m128 kh = _mm_add_ps (k4, _mm_mul_ps (wv, _mm_sub_ps (k5, k4)));
            al = _mm_add_ps (al, _mm_mul_ps (_mm_loadu_ps (s0 + t), kl));
            ah = _mm_add_ps (ah, _mm_mul_ps (_mm_loadu_ps (s0 + t + 4), kh));
            if (Stereo)
            {
                bl = _mm_add_ps (bl, _mm_mul_ps (_mm_loadu_ps (s1 + t), kl));
                bh = _mm_add_ps (bh, _mm_mul_ps (_mm_loadu_ps (s1 + t + 4), kh));
            }
        }
        a[k] = hsum4 (_mm_add_ps (al, ah));
        if (Stereo) b[k] = hsum4 (_mm_add_ps (bl, bh));
    }
}
#endif

#if SD_HAS_SSE
 #define SD_HAS_AVX_KERNEL 1   // core/src/SrcAvx.cpp
 #if defined (_MSC_VER) && ! defined (__clang__)
  #include <intrin.h>
  #include <immintrin.h>
 #endif
bool cpuHasAvx() noexcept
{
  #if defined (_MSC_VER) && ! defined (__clang__)
    int r[4]; __cpuid (r, 1);
    const bool osxsave = (r[2] & (1 << 27)) != 0, avx = (r[2] & (1 << 28)) != 0;
    if (! (osxsave && avx)) return false;
    return (_xgetbv (0) & 6) == 6;   // the OS saves XMM and YMM state
  #else
    __builtin_cpu_init();
    return __builtin_cpu_supports ("avx");
  #endif
}
#else
 #define SD_HAS_AVX_KERNEL 0
bool cpuHasAvx() noexcept { return false; }
#endif

enum class DotKind { Scalar, Sse, Avx };
DotKind detectDot() noexcept
{
    if (const char* f = std::getenv ("SAMPLERDUDU_SIMD"))   // test / diagnosis override: scalar | sse | avx
    {
        const juce::String v (f);
        if (v == "scalar") return DotKind::Scalar;
        if (v == "sse") return SD_HAS_SSE ? DotKind::Sse : DotKind::Scalar;
    }
    if (SD_HAS_AVX_KERNEL && cpuHasAvx()) return DotKind::Avx;
    return SD_HAS_SSE ? DotKind::Sse : DotKind::Scalar;
}
const DotKind kDot = detectDot();

template <bool Stereo>
inline void dotChunk (const DotIn& d, float* a, float* b)
{
  #if SD_HAS_AVX_KERNEL
    if (kDot == DotKind::Avx) { if (Stereo) dotAvxStereo (d, a, b); else dotAvxMono (d, a); return; }
  #endif
  #if SD_HAS_SSE
    if (kDot == DotKind::Sse) { dotSse<Stereo> (d, a, b); return; }
  #endif
    dotScalar<Stereo> (d, a, b);
}
} // namespace

const char* srcKernelName() noexcept { return kDot == DotKind::Avx ? "avx" : kDot == DotKind::Sse ? "sse2" : "scalar"; }

// ================================================================================================ render
void Engine::computePadGains (int)
{
    const float master = params.masterDb != nullptr ? dbToGain (params.masterDb->load (std::memory_order_relaxed)) : 1.0f;
    bool anySolo = false;
    for (int i = 0; i < kV1Pads; ++i) if (params.pad[(size_t) i].solo != nullptr && params.pad[(size_t) i].solo->load (std::memory_order_relaxed) > 0.5f) { anySolo = true; break; }
    constexpr double quarterPi = 0.78539816339744830962;
    for (int i = 0; i < kMaxPads; ++i)
    {
        float level = 1, pan = 0, tune = 0; bool muted = false, solo = false;
        float cutoff = current != nullptr ? current->pads[(size_t) i].cutoffHz : 20000.0f;
        if (i < kV1Pads && params.pad[(size_t) i].level != nullptr)
        {
            const auto& pp = params.pad[(size_t) i];
            level = dbToGain (pp.level->load (std::memory_order_relaxed));
            pan = juce::jlimit (-1.0f, 1.0f, pp.pan->load (std::memory_order_relaxed));
            tune = pp.tune->load (std::memory_order_relaxed);
            muted = pp.mute->load (std::memory_order_relaxed) > 0.5f; solo = pp.solo->load (std::memory_order_relaxed) > 0.5f;
            if (pp.cutoff != nullptr) cutoff = pp.cutoff->load (std::memory_order_relaxed);
        }
        const auto& ov = padOv[(size_t) i];   // v2 macro overrides (absolute values in the target's units)
        if (ov.has & 1) level = dbToGain (ov.level);
        if (ov.has & 2) pan = juce::jlimit (-1.0f, 1.0f, ov.pan);
        if (ov.has & 4) tune = ov.tune;
        if (ov.has & 8) cutoff = ov.cutoff;
        if (current != nullptr && current->pads[(size_t) i].filterType != FilterType::Off)
            padGain[(size_t) i].svf = dsp::svfCoeffs (hostRate, cutoff, (ov.has & 16) ? ov.res : current->pads[(size_t) i].resonance,
                                                      current->pads[(size_t) i].filterType == FilterType::HighPass);
        else padGain[(size_t) i].svf.active = false;
        const float g = (muted || (anySolo && ! solo)) ? 0.0f : level * master;
        // equal-power pan normalised to 0 dB at centre (+3 dB at the hard side)
        const double th = (pan + 1.0) * quarterPi;
        const float tl = g * (float) (std::cos (th) * 1.4142135623730951), tr = g * (float) (std::sin (th) * 1.4142135623730951);
        auto& pg = padGain[(size_t) i];
        pg.gl.set (tl, gainRampLen, firstBlock); pg.gr.set (tr, gainRampLen, firstBlock);
        pg.tuneMul = tune == 0.0f ? 1.0f : (float) std::pow (2.0, (double) tune / 12.0);
    }
    firstBlock = false;
}

// v0.1.1 (GPT-M1-10): the voice state lives in locals for the whole range (stores to the output buffers can no longer
// force reloads of the voice), the stereo branch is resolved per call, the integer read position is a truncation
// (pos >= start >= 0 whenever it is used, so it equals floor), the region-fade tests run only when the range can reach
// a fade, and the High-quality sinc dot products are computed kChunk samples at a time by the widest SIMD kernel.
template <int Q, bool Stereo>
void Engine::renderVoice (Voice& v, int from, int to, int n)
{
    const RtLayer& l = *v.layer;
    const SampleData& d = *v.data;
    const auto& pg = padGain[(size_t) v.pad];
    // destination follows the CURRENT routing (v2): pad with processing -> its pad buffer (unity gain, the pad's level
    // and pan are applied after the chain); pad on a bus -> the bus buffer; otherwise the output (null = disabled)
    const RtPad* rp = (current != nullptr && current->pads[(size_t) v.pad].used) ? &current->pads[(size_t) v.pad] : nullptr;
    const int o = juce::jlimit (0, kNumAux, rp != nullptr ? rp->output : v.output);
    float* L = oL[o]; float* R = oR[o];
    bool unityGain = false;
    if (rp != nullptr && mixCap > 0 && n <= mixCap)
    {
        if (! rp->fx.empty())
        {
            L = padBufPtr (v.pad, 0); R = padBufPtr (v.pad, 1); unityGain = true;
            if (! padTouched[(size_t) v.pad]) { std::fill (L, L + n, 0.0f); std::fill (R, R + n, 0.0f); padTouched[(size_t) v.pad] = true; }
        }
        else if (rp->bus >= 0)
        {
            L = busBufPtr (rp->bus, 0); R = busBufPtr (rp->bus, 1);
            if (! busTouched[(size_t) rp->bus]) { std::fill (L, L + n, 0.0f); std::fill (R, R + n, 0.0f); busTouched[(size_t) rp->bus] = true; }
        }
    }
    const bool mix = L != nullptr;   // disabled output: the voice advances silently (GPT-M1-09)
    const float* const sL = d.data (0); const float* const sR = Stereo ? d.data (1) : sL;
    const double inc = v.baseInc * (double) pg.tuneMul;
    const bool forward = inc > 0;
    // v2 pitch envelope (AD, semitones): per-sample rate multiplier while it runs; afterwards the plain path
    const PitchEnvelope penv = rp != nullptr ? rp->pitchEnv : PitchEnvelope();
    const double penvA = penv.attackMs * 0.001 * hostRate, penvD = penv.decayMs * 0.001 * hostRate;
    const bool penvOn = penv.amountSemis != 0.0 && (double) v.penvT < penvA + penvD;
    // kernel band and the unity copy path are chosen for the whole life of a pitch-enveloped voice (not per block), so the
    // output does not depend on where block boundaries fall
    const bool penvPad = penv.amountSemis != 0.0;
    const double penvMax = penvPad ? std::exp2 (std::max (0.0, penv.amountSemis) / 12.0) : 1.0;
    auto penvMul = [&] (juce::int64 t)
    {
        const double e = (double) t < penvA ? (double) t / std::max (1.0, penvA) : (double) t < penvA + penvD ? 1.0 - ((double) t - penvA) / std::max (1.0, penvD) : 0.0;
        return std::exp2 (penv.amountSemis * e / 12.0);
    };
    const dsp::SvfCoeffs svfc = pg.svf;
    float ic1L = v.svf.ic1L, ic2L = v.svf.ic2L, ic1R = v.svf.ic1R, ic2R = v.svf.ic2R;
    juce::int64 rendered = 0;
    const double start = (double) l.start, end = (double) l.end;
    const auto& env = v.snap->pads[(size_t) v.pad].env;
    const bool unity = std::abs (inc) == 1.0 && ! penvPad;
    const auto& band = sinc->band (sinc->bandFor (std::abs (inc) * penvMax));
    const int taps = band.taps, half = taps / 2;
    const double fadeIn = l.fadeInFrames, fadeOut = l.fadeOutFrames;
    const double span = std::abs (inc) * penvMax * (double) (to - from + 1);
    const double distStart = forward ? v.pos - start : (end - 1) - v.pos;
    const double distEnd = forward ? end - v.pos : v.pos - start + 1;
    const bool checkIn = fadeIn > 0 && distStart < fadeIn;
    const bool checkOut = fadeOut > 0 && distEnd - span < fadeOut;
    const bool rampG = ! unityGain && (pg.gl.ramping() || pg.gr.ramping());   // GPT-BETA-12: fixed-length ramps
    const float cgl = unityGain ? 1.0f : pg.gl.target, cgr = unityGain ? 1.0f : pg.gr.target;
    const float velGain = v.velGain;
    const bool fading = v.fading;
    double pos = v.pos;
    double envLevel = v.envLevel, envStep = v.envStep; int stage = v.stage; juce::int64 stageLeft = v.stageLeft;
    float ramp = v.ramp, rampStep = v.rampStep; int rampLeft = v.rampLeft;
    bool on = true;
    float amp = 0;
    // per-chunk work arrays (stack)
    std::int64_t cip[kChunk]; int cph[kChunk]; float cw[kChunk]; float ca[kChunk], cb[kChunk]; double cpos[kChunk + 1];
    int i = from;
    while (on && i < to)
    {
        // 1. positions for up to kChunk samples (stops at the region end exactly as the per-sample test did), and for
        //    High quality the sinc job of each sample (integer position, phase, phase weight)
        int m = 0;
        const int lim = std::min (kChunk, to - i);
        if (Q == 1 && ! unity)
        {
            double p = pos;
            while (m < lim && ! (forward ? p >= end : p < start))
            {
                cpos[m] = p;
                const juce::int64 ip = (juce::int64) p; const double fp = (p - (double) ip) * SincBank::kPhases;
                const int ph = (int) fp;
                cip[m] = (std::int64_t) ip; cph[m] = ph; cw[m] = (float) (fp - ph);
                p += penvOn ? inc * penvMul (v.penvT + rendered + m) : inc;
                ++m;
            }
            cpos[m] = p;
            if (m > 0) { const DotIn in { sL, sR, band.table.data(), taps, half, m, cip, cph, cw }; dotChunk<Stereo> (in, ca, Stereo ? cb : ca); }
        }
        else
        {
            double p = pos;
            while (m < lim && ! (forward ? p >= end : p < start)) { cpos[m] = p; p += penvOn ? inc * penvMul (v.penvT + rendered + m) : inc; ++m; }
            cpos[m] = p;
        }
        if (m == 0) { on = false; break; }
        // 2. interpolated samples (Draft, and High at unity ratio where integer positions are plain copies)
        if (Q == 0)
        {
            for (int k = 0; k < m; ++k)
            {
                const double pk = cpos[k];
                const juce::int64 ip = (juce::int64) pk; const double frac = pk - (double) ip;
                if (frac == 0.0) { ca[k] = sL[ip]; cb[k] = Stereo ? sR[ip] : ca[k]; continue; }
                const float f = (float) frac;
                auto herm = [f] (const float* s, juce::int64 q)
                {
                    const float xm1 = s[q - 1], x0 = s[q], x1 = s[q + 1], x2 = s[q + 2];
                    const float c1 = 0.5f * (x1 - xm1), c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2, c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
                    return ((c3 * f + c2) * f + c1) * f + x0;
                };
                ca[k] = herm (sL, ip); cb[k] = Stereo ? herm (sR, ip) : ca[k];
            }
        }
        else if (unity)
        {
            int nd = 0; int map[kChunk];
            for (int k = 0; k < m; ++k)
            {
                const double pk = cpos[k];
                const juce::int64 ip = (juce::int64) pk; const double frac = pk - (double) ip;
                if (frac == 0.0) { ca[k] = sL[ip]; cb[k] = Stereo ? sR[ip] : ca[k]; map[k] = -1; continue; }
                const double fp = frac * SincBank::kPhases;
                const int ph = (int) fp;
                cip[nd] = (std::int64_t) ip; cph[nd] = ph; cw[nd] = (float) (fp - ph); map[k] = nd++;
            }
            if (nd > 0)
            {
                float da[kChunk], db[kChunk];
                const DotIn in { sL, sR, band.table.data(), taps, half, nd, cip, cph, cw };
                dotChunk<Stereo> (in, da, db);
                for (int k = 0; k < m; ++k) if (map[k] >= 0) { ca[k] = da[map[k]]; cb[k] = Stereo ? db[map[k]] : da[map[k]]; }
            }
        }
        // 3. gains, envelope, mix
        int k = 0;
        for (; k < m; ++k, ++i)
        {
            const double pk = cpos[k];
            float a = ca[k], b = Stereo ? cb[k] : ca[k];
            if (svfc.active) { a = dsp::svfTick (svfc, a, ic1L, ic2L); b = Stereo ? dsp::svfTick (svfc, b, ic1R, ic2R) : a; }   // v2 voice filter
            float g = (float) envLevel * velGain * ramp;
            if (checkIn) { const double dIn = forward ? pk - start : (end - 1) - pk; if (dIn < fadeIn) g *= (float) (dIn / fadeIn); }
            if (checkOut) { const double dOut = forward ? end - pk : pk - start + 1; if (dOut < fadeOut) g *= (float) (dOut / fadeOut); }
            const float gl = rampG ? pg.gl.at (i) : cgl, gr = rampG ? pg.gr.at (i) : cgr;
            if (mix) { L[i] += a * g * gl; R[i] += b * g * gr; }
            amp = std::max (amp, std::abs (g));
            pos = cpos[k + 1];   // = pk + inc without a pitch envelope (identical arithmetic)
            ++rendered;
            if (stage != kStageSustain && stage != kStageDone)
            {
                envLevel += envStep;
                if (--stageLeft <= 0)
                {
                    if (stage == kStageAttack)
                    {
                        envLevel = 1; stage = kStageHold; stageLeft = (juce::int64) std::llround (env.holdMs * 0.001 * hostRate); envStep = 0;
                        if (stageLeft <= 0) stageLeft = 1;   // one sample at the peak, then decay
                    }
                    else if (stage == kStageHold)
                    {
                        const juce::int64 dd = (juce::int64) std::llround (env.decayMs * 0.001 * hostRate);
                        stage = kStageDecay;
                        if (dd > 0) { envStep = (env.sustain - 1.0) / (double) dd; stageLeft = dd; }
                        else { envLevel = env.sustain; stage = env.sustain > 0 ? kStageSustain : kStageDone; }
                    }
                    else if (stage == kStageDecay) { envLevel = env.sustain; stage = env.sustain > 0 ? kStageSustain : kStageDone; }
                    else if (stage == kStageRelease) { envLevel = 0; stage = kStageDone; }
                }
                if (stage == kStageDone) { on = false; ++i; break; }
            }
            if (fading) { ramp += rampStep; if (--rampLeft <= 0) { ramp = 0; on = false; ++i; break; } }
        }
        if (on && m < lim) { on = false; break; }   // the region end came inside this chunk
    }
    v.pos = pos; v.lastAmp = amp;
    v.svf.ic1L = ic1L; v.svf.ic2L = ic2L; v.svf.ic1R = ic1R; v.svf.ic2R = ic2R; v.penvT += rendered;
    v.envLevel = envLevel; v.envStep = envStep; v.stage = stage; v.stageLeft = stageLeft;
    v.ramp = ramp; v.rampStep = rampStep; v.rampLeft = rampLeft;
    if (! on) { v.on = false; releaseSnapshotRef (v.snap); v.snap = nullptr; }
}

void Engine::renderRange (int from, int to, int n)
{
    if (from >= to) return;
    const bool high = current == nullptr || current->quality == Quality::High
                      || (current->highQualityRender && offline.load (std::memory_order_relaxed));   // opt-in, off by default
    auto run = [&] (Voice& v)
    {
        if (! v.on) return;
        if (v.data->channels > 1) { if (high) renderVoice<1, true> (v, from, to, n); else renderVoice<0, true> (v, from, to, n); }
        else { if (high) renderVoice<1, false> (v, from, to, n); else renderVoice<0, false> (v, from, to, n); }
    };
    for (auto& v : voices) run (v);
    for (int idx : trackers.order) run (trackers.v[(size_t) idx]);
    for (int idx : overflow.order) run (overflow.v[(size_t) idx]);
}

void Engine::applyBudget (int n)
{
    if (cfg.ideal || trackers.order.empty()) return;
    const juce::int64 budget = (juce::int64) cfg.trackerBudgetVoices * n;
    juce::int64 total = 0;
    for (int idx : trackers.order) { const auto& t = trackers.v[(size_t) idx]; if (t.on) total += std::min (t.rampLeft, n); }
    for (int idx : trackers.order)
    {
        if (total <= budget) break;
        auto& t = trackers.v[(size_t) idx];
        if (! t.on || t.rampLeft <= shortFadeSamples) continue;
        total -= std::min (t.rampLeft, n) - std::min (shortFadeSamples, n);
        t.rampLeft = shortFadeSamples; t.rampStep = -t.ramp / (float) shortFadeSamples;
        st.shortened.fetch_add (1, std::memory_order_relaxed);
    }
}

void Engine::removeFinished (FadePool& fp)
{
    size_t w = 0;
    for (size_t r = 0; r < fp.order.size(); ++r)
    {
        const int idx = fp.order[r];
        if (fp.v[(size_t) idx].on) fp.order[w++] = idx;
        else fp.freeList.push_back (idx);
    }
    fp.order.resize (w);   // shrink only: never reallocates
}

void Engine::publishCounts()
{
    int nv = 0; for (auto& v : voices) nv += v.on ? 1 : 0;
    const int nt = (int) (trackers.order.size() + overflow.order.size());
    activeVoiceCount.store (nv, std::memory_order_relaxed);
    activeTrackerCount.store (nt, std::memory_order_relaxed);
    if (nt > st.maxActiveTrackers.load (std::memory_order_relaxed)) st.maxActiveTrackers.store (nt, std::memory_order_relaxed);
}

void Engine::process (float* const* outsL, float* const* outsR, int n, const juce::MidiBuffer& midi, const Transport& t, int eventFrom, int eventTo)
{
    if (mixCap <= 0 || n <= mixCap) { processPiece (outsL, outsR, n, midi, t, eventFrom, eventTo); return; }
    // v2: blocks longer than the mix buffers are processed in pieces (events and transport shifted accordingly)
    std::array<float*, kNumOutputs> pl {}, pr {};
    for (int k = 0; k < n; k += mixCap)
    {
        const int m = std::min (mixCap, n - k);
        for (int o = 0; o < kNumOutputs; ++o) { pl[(size_t) o] = outsL[o] != nullptr ? outsL[o] + k : nullptr; pr[(size_t) o] = outsR[o] != nullptr ? outsR[o] + k : nullptr; }
        Transport tp = t; tp.timeInSamples += k; if (tp.hasPpq) tp.ppq += (double) k / hostRate * t.bpm / 60.0;
        const int from = eventFrom + k, to = (k + m >= n) ? eventTo : std::min (eventTo, eventFrom + k + m);
        processPiece (pl.data(), pr.data(), m, midi, tp, from, to);
    }
}

void Engine::applyMacros()
{
    for (auto& x : padOv) x.has = 0;
    busOvHas.fill (0);
    if (current == nullptr) return;
    for (int m = 0; m < kNumMacros; ++m) macroVal[(size_t) m] = params.macro[(size_t) m] != nullptr ? juce::jlimit (0.0f, 1.0f, params.macro[(size_t) m]->load (std::memory_order_relaxed)) : 0.0f;
    // base parameters of every active chain, then macro overrides
    for (auto pi : current->fxPads) { const auto& fx = current->pads[(size_t) pi].fx; for (size_t k = 0; k < fx.size(); ++k) mix->padEff[(size_t) pi][k] = fx[k].params; }
    for (int b = 0; b < kMaxBuses; ++b) { const auto& fx = current->buses[(size_t) b].fx; for (size_t k = 0; k < fx.size(); ++k) mix->busEff[(size_t) b][k] = fx[k].params; }
    for (size_t k = 0; k < current->masterFx.size(); ++k) mix->masterEff[k] = current->masterFx[k].params;
    for (const auto& t : current->macroTargets)
    {
        const float v = t.min + (t.max - t.min) * macroVal[t.macro];
        auto& ov = padOv[(size_t) t.a];
        switch (t.kind)
        {
            case RtMacroTarget::PadLevel: ov.level = v; ov.has |= 1; break;
            case RtMacroTarget::PadPan: ov.pan = v; ov.has |= 2; break;
            case RtMacroTarget::PadTune: ov.tune = v; ov.has |= 4; break;
            case RtMacroTarget::PadCutoff: ov.cutoff = v; ov.has |= 8; break;
            case RtMacroTarget::PadRes: ov.res = v; ov.has |= 16; break;
            case RtMacroTarget::PadSlot: { const auto& sl = current->pads[(size_t) t.a].fx[(size_t) t.b]; const auto& pi = dsp::paramInfo (sl.type)[t.c];
                                            mix->padEff[(size_t) t.a][(size_t) t.b][(size_t) t.c] = juce::jlimit (pi.min, pi.max, v); break; }
            case RtMacroTarget::BusLevel: busOvLevel[(size_t) t.a] = v; busOvHas[(size_t) t.a] |= 1; break;
            case RtMacroTarget::BusPan: busOvPan[(size_t) t.a] = v; busOvHas[(size_t) t.a] |= 2; break;
            case RtMacroTarget::BusSlot: { const auto& sl = current->buses[(size_t) t.a].fx[(size_t) t.b]; const auto& pi = dsp::paramInfo (sl.type)[t.c];
                                            mix->busEff[(size_t) t.a][(size_t) t.b][(size_t) t.c] = juce::jlimit (pi.min, pi.max, v); break; }
            case RtMacroTarget::MasterSlot: { const auto& sl = current->masterFx[(size_t) t.b]; const auto& pi = dsp::paramInfo (sl.type)[t.c];
                                               mix->masterEff[(size_t) t.b][(size_t) t.c] = juce::jlimit (pi.min, pi.max, v); break; }
            default: break;
        }
    }
}

void Engine::finishMix (int n)
{
    if (current == nullptr || mixCap <= 0) return;
    constexpr double quarterPi = 0.78539816339744830962;
    auto addInto = [n] (float* dL, float* dR, const float* sL, const float* sR, const GainRamp& gl, const GainRamp& gr)
    {
        if (dL == nullptr) return;
        if (! gl.ramping() && ! gr.ramping()) { const float a = gl.target, b = gr.target; for (int i = 0; i < n; ++i) { dL[i] += sL[i] * a; dR[i] += sR[i] * b; } return; }
        for (int i = 0; i < n; ++i) { dL[i] += sL[i] * gl.at (i); dR[i] += sR[i] * gr.at (i); }
    };
    // 1. pads with processing: chain on the pad sum, then the pad's level/pan into its bus or output
    for (auto pi : current->fxPads)
    {
        const auto& rp = current->pads[(size_t) pi];
        auto& slots = mix->padSlot[(size_t) pi];
        bool tail = false; for (size_t k = 0; k < rp.fx.size(); ++k) tail |= ! slots[k].asleep && slots[k].type != dsp::BlockType::None;
        if (! padTouched[(size_t) pi] && ! tail) continue;   // silent and asleep: no work (the slot clocks are absolute)
        float* L = padBufPtr (pi, 0); float* R = padBufPtr (pi, 1);
        if (! padTouched[(size_t) pi]) { std::fill (L, L + n, 0.0f); std::fill (R, R + n, 0.0f); }
        for (size_t k = 0; k < rp.fx.size(); ++k) slotRuns += dsp::process (slots[k], rp.fx[k].type, mix->padEff[(size_t) pi][k].data(), hostRate, L, R, n, sampleClock) ? 1 : 0;
        const auto& pg = padGain[(size_t) pi];
        float* dL; float* dR;
        if (rp.bus >= 0)
        {
            dL = busBufPtr (rp.bus, 0); dR = busBufPtr (rp.bus, 1);
            if (! busTouched[(size_t) rp.bus]) { std::fill (dL, dL + n, 0.0f); std::fill (dR, dR + n, 0.0f); busTouched[(size_t) rp.bus] = true; }
        }
        else { dL = oL[rp.output]; dR = oR[rp.output]; }
        addInto (dL, dR, L, R, pg.gl, pg.gr);
        padTouched[(size_t) pi] = false;
    }
    // 2. buses: chain, then bus level/pan (mute/solo) into the bus output
    for (int b = 0; b < kMaxBuses; ++b)
    {
        const auto& rb = current->buses[(size_t) b];
        if (! rb.used) { busTouched[(size_t) b] = false; continue; }
        auto& slots = mix->busSlot[(size_t) b];
        bool tail = false; for (size_t k = 0; k < rb.fx.size(); ++k) tail |= ! slots[k].asleep && slots[k].type != dsp::BlockType::None;
        const float lvl = (busOvHas[(size_t) b] & 1) ? busOvLevel[(size_t) b] : rb.levelDb, pan = juce::jlimit (-1.0f, 1.0f, (busOvHas[(size_t) b] & 2) ? busOvPan[(size_t) b] : rb.pan);
        const float g = (rb.mute || (current->anySoloBus && ! rb.solo)) ? 0.0f : dbToGain (lvl);
        const double th = (pan + 1.0) * quarterPi;
        const float tl = g * (float) (std::cos (th) * 1.4142135623730951), tr = g * (float) (std::sin (th) * 1.4142135623730951);
        auto& bg = busGain[(size_t) b];
        const float l0 = busGainInit[(size_t) b] ? bg.gl.current() : tl, r0 = busGainInit[(size_t) b] ? bg.gr.current() : tr;
        bg.gl.set (tl, gainRampLen, ! busGainInit[(size_t) b]); bg.gr.set (tr, gainRampLen, ! busGainInit[(size_t) b]);
        busGainInit[(size_t) b] = true;
        if (! busTouched[(size_t) b] && ! tail) continue;
        float* L = busBufPtr (b, 0); float* R = busBufPtr (b, 1);
        if (! busTouched[(size_t) b]) { std::fill (L, L + n, 0.0f); std::fill (R, R + n, 0.0f); }
        for (size_t k = 0; k < rb.fx.size(); ++k) slotRuns += dsp::process (slots[k], rb.fx[k].type, mix->busEff[(size_t) b][k].data(), hostRate, L, R, n, sampleClock) ? 1 : 0;
        if (listening.load (std::memory_order_relaxed))
        {
            float pl = 0, pr = 0; for (int i = 0; i < n; ++i) { pl = std::max (pl, std::abs (L[i])); pr = std::max (pr, std::abs (R[i])); }
            bumpPeak (busPeak[(size_t) b], std::max (pl * std::max (l0, tl), pr * std::max (r0, tr)));
        }
        addInto (oL[rb.output], oR[rb.output], L, R, bg.gl, bg.gr);
        busTouched[(size_t) b] = false;
    }
    // 3. master chain on the main output
    if (! current->masterFx.empty() && oL[0] != nullptr)
        for (size_t k = 0; k < current->masterFx.size(); ++k) slotRuns += dsp::process (mix->masterSlot[k], current->masterFx[k].type, mix->masterEff[k].data(), hostRate, oL[0], oR[0], n, sampleClock) ? 1 : 0;
}

void Engine::processPiece (float* const* outsL, float* const* outsR, int n, const juce::MidiBuffer& midi, const Transport& t, int eventFrom, int eventTo)
{
    rt::ScopedRealtime rtScope;
    oL = outsL; oR = outsR;
    for (int o = 0; o < kNumOutputs; ++o)
    {
        if (outsL[o] == nullptr) continue;
        std::fill (outsL[o], outsL[o] + n, 0.0f);
        if (outsR[o] != outsL[o]) std::fill (outsR[o], outsR[o] + n, 0.0f);
    }
    if (n <= 0) return;
    ++blockCounter;
    takePendingSnapshot();
    handleTransport (t, n);
    if (stopAllRequested.exchange (false, std::memory_order_acq_rel)) { fadeAll (false); st.stopAll.fetch_add (1, std::memory_order_relaxed); }
    applyMacros();
    computePadGains (n);
    applyBudget (n);
    int cursor = 0;
    // test hits (single-threaded tests only)
    for (int h = 0; h < testHitCount; ++h)
    {
        const auto& th = testHits[(size_t) h];
        const int at = juce::jlimit (0, n - 1, th.offset);
        renderRange (cursor, at, n); cursor = std::max (cursor, at);
        if (current != nullptr && th.pad >= 0 && th.pad < kMaxPads) startPadHit (th.pad, -1, 0, th.vel, blockStartPos + at, blockPosValid);
    }
    testHitCount = 0;
    {
        const auto scope = auditionFifo.read (auditionFifo.getNumReady());
        auto play = [this] (const std::pair<int, int>& a)
        {
            if (current == nullptr || a.first < 0 || a.first >= kMaxPads) return;
            if (a.second <= 0) { for (auto& v : voices) if (v.on && v.pad == a.first && v.note == -1 && v.snap->pads[(size_t) v.pad].playMode == PlayMode::Gate) releaseEnvelope (v); }
            else startPadHit (a.first, -1, 0, juce::jlimit (1, 127, a.second), blockStartPos, false);
        };
        for (int i = 0; i < scope.blockSize1; ++i) play (auditionBuf[(size_t) (scope.startIndex1 + i)]);
        for (int i = 0; i < scope.blockSize2; ++i) play (auditionBuf[(size_t) (scope.startIndex2 + i)]);
    }
    for (const auto meta : midi)
    {
        if (meta.samplePosition < eventFrom || meta.samplePosition >= eventTo) continue;
        const int at = juce::jlimit (0, n - 1, meta.samplePosition - eventFrom);
        renderRange (cursor, at, n); cursor = std::max (cursor, at);
        handleMidi (meta.getMessage(), blockStartPos + at, blockPosValid);
    }
    renderRange (cursor, n, n);
    finishMix (n);
    if (listening.load (std::memory_order_relaxed))
        for (int o = 0; o < kNumOutputs; ++o)
        {
            if (oL[o] == nullptr) continue;
            float p = 0; for (int i = 0; i < n; ++i) p = std::max (p, std::max (std::abs (oL[o][i]), std::abs (oR[o][i])));
            bumpPeak (outPeak[(size_t) o], p);
        }
    sampleClock += (std::uint64_t) n;
    for (auto& pg : padGain) { pg.gl.advance (n); pg.gr.advance (n); }
    for (auto& bg : busGain) { bg.gl.advance (n); bg.gr.advance (n); }
    removeFinished (trackers); removeFinished (overflow);
    float pk = 0;
    for (int o = 0; o < kNumOutputs; ++o) if (outsL[o] != nullptr) pk = std::max (pk, std::max (std::abs (outsL[o][n - 1]), std::abs (outsR[o][n - 1])));
    lastOutPeak = pk;
    publishCounts();
}

void Engine::processBypassed (float* const* outsL, float* const* outsR, int n)
{
    rt::ScopedRealtime rtScope;
    for (int o = 0; o < kNumOutputs; ++o) { if (outsL[o] == nullptr) continue; std::fill (outsL[o], outsL[o] + n, 0.0f); if (outsR[o] != outsL[o]) std::fill (outsR[o], outsR[o] + n, 0.0f); }
    bool any = false; for (auto& v : voices) any |= v.on;
    if (any || ! trackers.order.empty()) st.bypassFades.fetch_add (1, std::memory_order_relaxed);
    hardClear();   // output is silent, so no audible cut; nothing old resumes after bypass
    clearProcessingState();
    havePrev = false; lastOutPeak = 0;
}
} // namespace sd
