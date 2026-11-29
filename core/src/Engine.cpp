#include "sd/Engine.h"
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

std::unique_ptr<KitSnapshot> buildSnapshot (const Kit& kit, const std::vector<std::vector<std::shared_ptr<const SampleData>>>& samples)
{
    auto s = std::make_unique<KitSnapshot>();
    s->quality = kit.quality; s->rrResetNote = kit.rrResetNote; s->maxVoices = juce::jlimit (8, 128, kit.maxVoices);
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
            r.layers.push_back (std::move (rl));
        }
        for (auto& n : p.notes)
            if (n.note >= 0 && n.note < 128) s->byNote[(size_t) n.note].push_back ({ (std::int16_t) i, (std::int8_t) n.channel });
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
    fadeSamples = std::max (1, (int) std::lround (cfg.fadeMs * 0.001 * hostRate));
    shortFadeSamples = std::max (1, (int) std::lround (cfg.shortFadeMs * 0.001 * hostRate));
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

void Engine::lifecycleReset()
{
    hardClear(); resetSelection(); havePrev = false; firstBlock = true;
    st.lifecycleClears.fetch_add (1, std::memory_order_relaxed);
}

void Engine::resetSelection()
{
    rrCounter.fill (0); lastChoice.fill (-1); ordSample.fill (-1); ordCount.fill (0);
}

// ================================================================================================ snapshots
void Engine::publish (std::unique_ptr<KitSnapshot> s)
{
    s->generation = ++generationCounter; s->rtRefs = 0;
    delete pending.exchange (s.release(), std::memory_order_acq_rel);   // an untaken pending snapshot was never seen by audio
    collectGarbage();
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
    for (int i = 0; i < (int) p.layers.size() && n < kMaxLayers; ++i)
        if (vel >= p.layers[(size_t) i].velLo && vel <= p.layers[(size_t) i].velHi) cand[n++] = i;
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
        choice = (int) (h % (std::uint64_t) n);
        if (p.randomMode == RandomMode::ReproducibleNoRepeat && n > 1 && cand[choice] == lastChoice[(size_t) pad])
            choice = (choice + 1 + (int) ((h >> 32) % (std::uint64_t) (n - 1))) % n;
    }
    out[0] = cand[choice]; lastChoice[(size_t) pad] = cand[choice];
    return 1;
}

void Engine::startPadHit (int pad, int note, int channel, int vel, juce::int64 projectSample, bool posValid)
{
    const RtPad& p = current->pads[(size_t) pad];
    if (! p.used || p.layers.empty()) return;
    padHits[(size_t) pad].fetch_add (1, std::memory_order_relaxed);
    // choke group: other pads in the same group fade out (5 ms)
    if (p.chokeGroup > 0)
        for (auto& v : voices)
            if (v.on && v.pad != pad && v.snap->pads[(size_t) v.pad].chokeGroup == p.chokeGroup) { st.chokes.fetch_add (1, std::memory_order_relaxed); toTracker (v, false); }
    // per-pad polyphony (counted in hits; all voices of the oldest hit are stolen together)
    for (;;)
    {
        int hits = 0; std::uint64_t oldest = ~0ull;
        for (auto& v : voices) if (v.on && v.pad == pad && v.primary) { ++hits; oldest = std::min (oldest, v.age); }
        if (hits < p.polyLimit) break;
        for (auto& v : voices) if (v.on && v.pad == pad && v.age == oldest) { st.steals.fetch_add (1, std::memory_order_relaxed); toTracker (v, true); }
    }
    int chosen[kMaxLayers];
    const int n = chooseLayers (pad, p, vel, projectSample, posValid, chosen);
    const std::uint64_t age = ++ageCounter;
    bool first = true;
    const float vn = (float) vel / 127.0f;
    const float velGain = (1.0f - p.velSens) + p.velSens * vn * vn;
    for (int k = 0; k < n; ++k)
    {
        const RtLayer& l = p.layers[(size_t) chosen[k]];
        if (! l.data) { st.missingSampleHits.fetch_add (1, std::memory_order_relaxed); continue; }
        Voice* v = allocVoice (pad);
        *v = Voice();
        v->on = true; v->snap = current; ++current->rtRefs;
        v->data = l.data.get(); v->layer = &l; v->pad = pad; v->note = note; v->channel = channel; v->output = p.output;
        v->age = age; v->primary = first; first = false;
        v->velGain = velGain * l.gain;
        const double inc = (l.data->rate / hostRate) * std::pow (2.0, l.baseTuneSemis / 12.0);
        v->baseInc = l.reverse ? -inc : inc;
        v->pos = l.reverse ? (double) (l.end - 1) : (double) l.start;
        startEnvelope (*v);
        st.voicesStarted.fetch_add (1, std::memory_order_relaxed);
    }
}

void Engine::noteOn (int note, int channel, int vel, juce::int64 projectSample, bool posValid, int)
{
    st.noteOns.fetch_add (1, std::memory_order_relaxed);
    if (current == nullptr) return;
    if (note == current->rrResetNote) { rrCounter.fill (0); st.rrResets.fetch_add (1, std::memory_order_relaxed); }
    for (auto& t : current->byNote[(size_t) note])
        if (t.channel == 0 || t.channel == channel) startPadHit (t.pad, note, channel, vel, projectSample, posValid);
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
    else if (m.isAllNotesOff()) { for (auto& v : voices) if (v.on && v.snap->pads[(size_t) v.pad].playMode == PlayMode::Gate) releaseEnvelope (v); }
    else if (m.isAllSoundOff()) fadeAll (false);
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
                if (wrap) { st.loopWraps.fetch_add (1, std::memory_order_relaxed); resetSelection(); }
                else { st.seeks.fetch_add (1, std::memory_order_relaxed); fadeAll (false); resetSelection(); }
            }
        }
        else if (playing && ! wasPlaying) { st.starts.fetch_add (1, std::memory_order_relaxed); resetSelection(); }
        else if (! playing && wasPlaying) { st.stops.fetch_add (1, std::memory_order_relaxed); releaseGatePads(); }
        else if (t.wallClockMs > 0 && prevWallMs > 0 && t.wallClockMs - prevWallMs > cfg.staleGapMs)
        {
            st.staleFades.fetch_add (1, std::memory_order_relaxed); fadeAll (true);
        }
    }
    else if (playing) resetSelection();
    havePrev = true; wasPlaying = playing; expectedPos = t.timeInSamples + n;
    if (t.wallClockMs > 0) prevWallMs = t.wallClockMs;
}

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
        if (i < kV1Pads && params.pad[(size_t) i].level != nullptr)
        {
            const auto& pp = params.pad[(size_t) i];
            level = dbToGain (pp.level->load (std::memory_order_relaxed));
            pan = juce::jlimit (-1.0f, 1.0f, pp.pan->load (std::memory_order_relaxed));
            tune = pp.tune->load (std::memory_order_relaxed);
            muted = pp.mute->load (std::memory_order_relaxed) > 0.5f; solo = pp.solo->load (std::memory_order_relaxed) > 0.5f;
        }
        const float g = (muted || (anySolo && ! solo)) ? 0.0f : level * master;
        // equal-power pan normalised to 0 dB at centre (+3 dB at the hard side)
        const double th = (pan + 1.0) * quarterPi;
        const float tl = g * (float) (std::cos (th) * 1.4142135623730951), tr = g * (float) (std::sin (th) * 1.4142135623730951);
        auto& pg = padGain[(size_t) i];
        pg.l0 = firstBlock ? tl : lastL[(size_t) i]; pg.r0 = firstBlock ? tr : lastR[(size_t) i];
        pg.l1 = tl; pg.r1 = tr; lastL[(size_t) i] = tl; lastR[(size_t) i] = tr;
        pg.tuneMul = tune == 0.0f ? 1.0f : (float) std::pow (2.0, (double) tune / 12.0);
    }
    firstBlock = false;
}

template <int Q>
void Engine::renderVoice (Voice& v, int from, int to, int n)
{
    const RtLayer& l = *v.layer;
    const SampleData& d = *v.data;
    const auto& pg = padGain[(size_t) v.pad];
    const int o = juce::jlimit (0, kNumAux, v.output);
    float* L = oL[o]; float* R = oR[o];
    const float* sL = d.data (0); const float* sR = d.data (1);
    const bool stereo = d.channels > 1;
    const double inc = v.baseInc * (double) pg.tuneMul;
    const bool forward = inc > 0;
    const double start = (double) l.start, end = (double) l.end;
    const auto& env = v.snap->pads[(size_t) v.pad].env;
    const float invN = 1.0f / (float) n;
    const bool unity = std::abs (inc) == 1.0;
    const auto& band = sinc->band (sinc->bandFor (std::abs (inc)));
    const int taps = band.taps, half = taps / 2;
    double pos = v.pos;
    float amp = 0;
    for (int i = from; i < to; ++i)
    {
        if (forward ? pos >= end : pos < start) { v.on = false; break; }
        const double ipd = std::floor (pos);
        const juce::int64 ip = (juce::int64) ipd;
        const double frac = pos - ipd;
        float a, b;
        if (frac == 0.0 && (unity || Q == 0)) { a = sL[ip]; b = stereo ? sR[ip] : a; }
        else if (Q == 0)
        {   // 4-point cubic Hermite
            const float f = (float) frac;
            auto herm = [f] (const float* s, juce::int64 k)
            {
                const float xm1 = s[k - 1], x0 = s[k], x1 = s[k + 1], x2 = s[k + 2];
                const float c1 = 0.5f * (x1 - xm1), c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2, c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
                return ((c3 * f + c2) * f + c1) * f + x0;
            };
            a = herm (sL, ip); b = stereo ? herm (sR, ip) : a;
        }
        else
        {
            const double fp = frac * SincBank::kPhases;
            const int p = (int) fp; const float w = (float) (fp - p);
            const float* r0 = band.table.data() + (size_t) p * (size_t) taps;
            const float* r1 = r0 + taps;
            const float* s0 = sL + (ip - (half - 1));
            // 4 independent partial sums in a fixed order. The SSE path and the scalar fallback perform the same IEEE
            // single-precision operations in the same order (no FMA), so renders are bit-identical across platforms.
            const float* s1 = stereo ? sR + (ip - (half - 1)) : s0;
#if SD_HAS_SSE
            const __m128 wv = _mm_set1_ps (w);
            __m128 al = _mm_setzero_ps(), ar = _mm_setzero_ps();
            for (int t = 0; t < taps; t += 4)
            {
                const __m128 k0 = _mm_loadu_ps (r0 + t), k1 = _mm_loadu_ps (r1 + t);
                const __m128 kk = _mm_add_ps (k0, _mm_mul_ps (wv, _mm_sub_ps (k1, k0)));
                al = _mm_add_ps (al, _mm_mul_ps (_mm_loadu_ps (s0 + t), kk));
                if (stereo) ar = _mm_add_ps (ar, _mm_mul_ps (_mm_loadu_ps (s1 + t), kk));
            }
            alignas (16) float l4[4], r4[4];
            _mm_store_ps (l4, al); _mm_store_ps (r4, ar);
#else
            float l4[4] = {}, r4[4] = {};
            for (int t = 0; t < taps; t += 4)
                for (int j = 0; j < 4; ++j)
                {
                    const float kk = r0[t + j] + w * (r1[t + j] - r0[t + j]);
                    l4[j] += s0[t + j] * kk;
                    if (stereo) r4[j] += s1[t + j] * kk;
                }
#endif
            a = (l4[0] + l4[1]) + (l4[2] + l4[3]);
            b = stereo ? (r4[0] + r4[1]) + (r4[2] + r4[3]) : a;
        }
        // region fades (source domain, relative to playback direction)
        float g = (float) v.envLevel * v.velGain * v.ramp;
        if (l.fadeInFrames > 0) { const double dIn = forward ? pos - start : (end - 1) - pos; if (dIn < l.fadeInFrames) g *= (float) (dIn / l.fadeInFrames); }
        if (l.fadeOutFrames > 0) { const double dOut = forward ? end - pos : pos - start + 1; if (dOut < l.fadeOutFrames) g *= (float) (dOut / l.fadeOutFrames); }
        const float k = (float) (i + 1) * invN;
        const float gl = pg.l0 + (pg.l1 - pg.l0) * k, gr = pg.r0 + (pg.r1 - pg.r0) * k;
        L[i] += a * g * gl; R[i] += b * g * gr;
        amp = std::max (amp, std::abs (g));
        pos += inc;
        // envelope
        if (v.stage != kStageSustain && v.stage != kStageDone)
        {
            v.envLevel += v.envStep;
            if (--v.stageLeft <= 0)
            {
                if (v.stage == kStageAttack)
                {
                    v.envLevel = 1; v.stage = kStageHold; v.stageLeft = (juce::int64) std::llround (env.holdMs * 0.001 * hostRate); v.envStep = 0;
                    if (v.stageLeft <= 0) v.stageLeft = 1;   // one sample at the peak, then decay
                }
                else if (v.stage == kStageHold)
                {
                    const juce::int64 dd = (juce::int64) std::llround (env.decayMs * 0.001 * hostRate);
                    v.stage = kStageDecay;
                    if (dd > 0) { v.envStep = (env.sustain - 1.0) / (double) dd; v.stageLeft = dd; }
                    else { v.envLevel = env.sustain; v.stage = env.sustain > 0 ? kStageSustain : kStageDone; }
                }
                else if (v.stage == kStageDecay) { v.envLevel = env.sustain; v.stage = env.sustain > 0 ? kStageSustain : kStageDone; }
                else if (v.stage == kStageRelease) { v.envLevel = 0; v.stage = kStageDone; }
            }
            if (v.stage == kStageDone) { v.on = false; break; }
        }
        if (v.fading) { v.ramp += v.rampStep; if (--v.rampLeft <= 0) { v.ramp = 0; v.on = false; break; } }
    }
    v.pos = pos; v.lastAmp = amp;
    if (! v.on) { releaseSnapshotRef (v.snap); v.snap = nullptr; }
}

void Engine::renderRange (int from, int to, int n)
{
    if (from >= to) return;
    const bool high = current == nullptr || current->quality == Quality::High;
    auto run = [&] (Voice& v) { if (! v.on) return; if (high) renderVoice<1> (v, from, to, n); else renderVoice<0> (v, from, to, n); };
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
    rt::ScopedRealtime rtScope;
    oL = outsL; oR = outsR;
    for (int o = 0; o < kNumOutputs; ++o)
    {
        std::fill (outsL[o], outsL[o] + n, 0.0f);
        if (outsR[o] != outsL[o]) std::fill (outsR[o], outsR[o] + n, 0.0f);
    }
    if (n <= 0) return;
    takePendingSnapshot();
    handleTransport (t, n);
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
    removeFinished (trackers); removeFinished (overflow);
    publishCounts();
}

void Engine::processBypassed (float* const* outsL, float* const* outsR, int n)
{
    rt::ScopedRealtime rtScope;
    for (int o = 0; o < kNumOutputs; ++o) { std::fill (outsL[o], outsL[o] + n, 0.0f); if (outsR[o] != outsL[o]) std::fill (outsR[o], outsR[o] + n, 0.0f); }
    bool any = false; for (auto& v : voices) any |= v.on;
    if (any || ! trackers.order.empty()) st.bypassFades.fetch_add (1, std::memory_order_relaxed);
    hardClear();   // output is silent, so no audible cut; nothing old resumes after bypass
    havePrev = false;
}
} // namespace sd
