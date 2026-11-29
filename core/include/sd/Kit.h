// Sampler Dudu – kit model, schema v1, JSON (de)serialisation and migrations (spec 13 §5).
// The kit document is shared with Sample Library Dudu. Unknown fields are preserved on save at every level.
#pragma once
#include <juce_core/juce_core.h>
#include <array>
#include <vector>

namespace sd
{
constexpr int kMaxPads = 128;      // architectural capacity [P]
constexpr int kV1Pads = 64;        // pads with automation parameters in v1
constexpr int kMaxLayers = 32;     // architectural
constexpr int kV1Layers = 16;      // v1 UI limit
constexpr int kNumAux = 16;
constexpr int kNumOutputs = 1 + kNumAux;   // main + 16 aux (stereo each)
constexpr int kSchemaVersion = 1;

enum class PlayMode { OneShot = 0, Gate = 1 };
enum class LayerMode { Velocity = 0, RoundRobin = 1, Random = 2 };            // Stack / crossfade / probability: later milestones
enum class RandomMode { Reproducible = 0, ReproducibleNoRepeat = 1, Free = 2 };
enum class Quality { Draft = 0, High = 1 };

struct SampleRef
{
    juce::String absPath, relPath;     // relPath relative to the kit file's folder (empty if not saved yet)
    juce::String fileHash;             // SHA-256 of the file bytes
    juce::String pcmDigest;            // DUDU-PCM-2 full digest (identity)
    juce::int64 frames = 0;
    double rate = 0;
    int channels = 0;
    // v0.1.2 (GPT-V011-02): the reference was saved before its audio identity was established (load still running or
    // failed). A file found for it later is played but stays "identity not verified" until the user accepts it;
    // its digest is never recorded silently. The plugin sets it on every digest-less reference when it saves a kit or
    // the host state (Processor::markUnverified); serialised as "identity": "pending".
    bool identityPending = false;
};

struct Layer
{
    SampleRef sample;
    juce::int64 start = 0, end = -1;   // source frames, end exclusive, -1 = to the end (non-destructive)
    double fadeInMs = 0, fadeOutMs = 0;
    bool reverse = false;
    double gainDb = 0, tuneSemis = 0;
    int velLo = 1, velHi = 127;
    juce::var extra;                    // unknown fields, preserved
};

struct Envelope
{
    double attackMs = 0.0, holdMs = 0.0, decayMs = 0.0, sustain = 1.0, releaseMs = 30.0;   // decayMs 0 = no decay stage
};

struct NoteMap { int note = 36; int channel = 0; };   // channel 0 = any, 1..16

struct Pad
{
    bool used = false;
    juce::String name;
    juce::uint32 colour = 0xff6e7f8d;
    std::vector<Layer> layers;
    LayerMode layerMode = LayerMode::Velocity;
    RandomMode randomMode = RandomMode::Reproducible;
    PlayMode playMode = PlayMode::OneShot;
    double levelDb = 0, pan = 0, tuneSemis = 0, tuneCents = 0, velSens = 1.0;
    Envelope env;
    int chokeGroup = 0;        // 0 none, 1..16
    int polyLimit = 4;         // voices per pad
    int output = 0;            // 0 main, 1..16 aux
    std::vector<NoteMap> notes;
    bool mute = false, solo = false;
    juce::var extra;
};

struct Kit
{
    int schemaVersion = kSchemaVersion;
    juce::String name { "Untitled kit" };
    int layout = 32;           // 16, 32 or 64 (view only; the kit keeps all pads)
    std::array<Pad, kMaxPads> pads;
    double masterDb = 0;
    int maxVoices = 64;
    Quality quality = Quality::High;
    int rrResetNote = -1;      // -1 none
    juce::var library;         // namespace owned by Sample Library Dudu – preserved untouched
    juce::var unknown;         // unknown top-level fields – preserved
    static Kit makeDefault();  // 32 pads mapped GM-style from note 36
};

struct LoadReport
{
    bool ok = true;            // false only if the document itself is unusable
    bool readOnlyNewerSchema = false;
    juce::StringArray padErrors;   // "pad 7 layer 2: ..." – pads with errors keep their valid parts
    juce::String fatal;
};

// Serialisation. kitDir is used to write relative paths (may be empty).
juce::var kitToVar (const Kit& kit, const juce::File& kitDir);
Kit kitFromVar (const juce::var& v, LoadReport& report);
juce::String kitToJson (const Kit& kit, const juce::File& kitDir);
Kit kitFromJson (const juce::String& json, LoadReport& report);

// Migrations: pure functions, applied in order until schemaVersion == kSchemaVersion.
juce::var migrateToCurrent (const juce::var& v, LoadReport& report);

// Host-state container: deflate-compressed kit JSON + uncompressed routing manifest for the REAPER script.
juce::MemoryBlock encodeState (const Kit& kit, const juce::String& instanceId, const juce::var& extraState);
bool decodeState (const void* data, size_t size, Kit& kit, juce::String& instanceId, juce::var& extraState, LoadReport& report);
juce::String routingManifest (const Kit& kit, const juce::String& instanceId);

// Atomic file save with .bak (spec 13 §5.4)
bool saveKitFile (const Kit& kit, const juce::File& file, juce::String& error);
bool loadKitFile (const juce::File& file, Kit& kit, LoadReport& report);
} // namespace sd
