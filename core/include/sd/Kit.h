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
constexpr int kSchemaVersion = 2;   // v2 (beta programme): buses, processing slots, macros, filter, pitch envelope,
                                      // velocity crossfades, probability/stack layer modes. v1 documents migrate unchanged.
constexpr int kMaxBuses = 8;          // architectural [P]
constexpr int kV1Buses = 4;           // v1 limit (+ master)
constexpr int kNumMacros = 8;         // 13 §6
constexpr int kMaxSlots = 8;          // processing slots per chain

enum class PlayMode { OneShot = 0, Gate = 1 };
enum class LayerMode { Velocity = 0, RoundRobin = 1, Random = 2, Stack = 3, Probability = 4 };
// Velocity: every layer whose range contains the velocity plays, with an optional linear crossfade over velFadeLo/Hi
// velocity steps at the range edges. Stack: all layers play, velocity ranges ignored. Round robin / Random: one layer of
// those in range. Probability: one layer of those in range, chosen with weights `probability` (reproducible hash).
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
    // v0.2.2 (GPT-V021-03): provenance of a sample that came out of a portable kit (.dudukitz): the archive and its entry.
    // A cached copy is never the only record – if it is gone, the loader extracts the entry from the archive again.
    // Serialised as "origin": { "archive": <absolute path>, "entry": <name inside the archive> }.
    juce::String originArchive, originEntry;
};

struct Layer
{
    SampleRef sample;
    juce::int64 start = 0, end = -1;   // source frames, end exclusive, -1 = to the end (non-destructive)
    double fadeInMs = 0, fadeOutMs = 0;
    bool reverse = false;
    double gainDb = 0, tuneSemis = 0;
    int velLo = 1, velHi = 127;
    int velFadeLo = 0, velFadeHi = 0;   // v2: crossfade width (velocity steps) inside the range at the low / high edge
    double probability = 1.0;           // v2: weight in Probability mode (0 = never)
    juce::var extra;                    // unknown fields, preserved
};

// v2 processing slot (13 §4.7). type: "eq3", "comp", "transient", "sat", "clip", "limiter" (bus/master only) – unknown
// types are kept and skipped (forward compatibility). params: object of named numbers; missing = block default.
struct Slot
{
    juce::String type;
    bool enabled = true;
    juce::NamedValueSet params;
    juce::var extra;
};

enum class FilterType { Off = 0, LowPass = 1, HighPass = 2 };
struct VoiceFilter { FilterType type = FilterType::Off; double cutoffHz = 20000.0, resonance = 0.0; };   // per voice, 12 dB/oct SVF
struct PitchEnvelope { double amountSemis = 0.0, attackMs = 0.0, decayMs = 0.0; };                      // AD on pitch [V1-should]

struct Bus
{
    bool used = false;
    juce::String name;
    juce::uint32 colour = 0xff5d8fd6;
    int output = 0;            // 0 main, 1..16 aux
    double levelDb = 0, pan = 0;
    bool mute = false, solo = false;
    std::vector<Slot> fx;
    juce::var extra;
};

// Macro: one host parameter (0..1) driving any number of targets, each mapped linearly to [min, max].
// target paths: "pad.<i>.level|pan|tune|cutoff|res", "pad.<i>.fx.<slot>.<param>", "bus.<b>.level|pan",
// "bus.<b>.fx.<slot>.<param>", "master.fx.<slot>.<param>". Unknown paths are kept and ignored.
struct MacroTarget { juce::String path; double min = 0, max = 1; };
struct Macro { juce::String name; std::vector<MacroTarget> targets; double value = 0.0; };   // value 0..1 (mirrors macroN parameter)
// v0.2.1 (GPT-BETA-11): macro targets are bounded before they reach the engine
constexpr int kMaxMacroTargetsPerMacro = 64;
constexpr int kMaxMacroTargetsTotal = 256;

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
    int output = 0;            // 0 main, 1..16 aux (used when bus < 0)
    int bus = -1;              // v2: -1 = direct to `output`; 0..7 = into that bus
    VoiceFilter filter;        // v2
    PitchEnvelope pitchEnv;    // v2
    std::vector<Slot> fx;      // v2: chain on the pad's voice sum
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
    std::array<Bus, kMaxBuses> buses;      // v2
    std::vector<Slot> masterFx;            // v2: on the main output
    std::array<Macro, kNumMacros> macros;  // v2
    bool highQualityRender = false;        // v2 (13 §4.6): opt-in, off by default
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
// Supported value range of a macro target path ("pad.3.level", "bus.0.fx.1.threshDb", …) in this kit; false if the
// path does not name a target that exists (GPT-BETA-11).
bool macroTargetRange (const Kit& kit, const juce::String& path, double& lo, double& hi);
// Drops non-finite targets, clamps min/max into each target's range and caps the counts; problems go to `report`.
void sanitizeMacros (Kit& kit, LoadReport* report);

// Atomic file save with .bak (spec 13 §5.4)
bool saveKitFile (const Kit& kit, const juce::File& file, juce::String& error);
// v0.2.1 (CLAUDE-V021-02): writes `text` ("\n" line endings) to a temporary file, checks every write and reads the bytes
// back before the target is replaced – a full disk or quota never leaves a truncated file in place of a good one.
// `backupBeforeReplace`: copy an existing target to this file first (".bak").
bool writeTextFileVerified (const juce::File& target, const juce::String& text, juce::String& error, const juce::File& backupBeforeReplace = {});
// v0.2.2 (GPT-V021-07): copy through a temporary file, compared byte for byte (size + SHA-256) before the target is
// replaced; an existing target is never damaged by a failed copy. NoReplace: fails if `dst` exists (atomic).
bool copyFileVerified (const juce::File& src, const juce::File& dst, juce::String& error);
bool copyFileVerifiedNoReplace (const juce::File& src, const juce::File& dst, juce::String& error);
bool loadKitFile (const juce::File& file, Kit& kit, LoadReport& report);
} // namespace sd
