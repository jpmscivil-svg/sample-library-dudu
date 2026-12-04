// L0c C6 RA1 RM-2 / RM-3 (design D1 3.7, D2 4.7): deterministic grouping of ordinary folders into a kit PLAN.
//  * Inputs are index rows only (path tokens, the path label, facts v2: RMS / peak / sampler metadata) - the UI process
//    parses no audio. The same input always gives the same plan (sorted, no hashing of pointers, no randomness).
//  * Tokens: dynamics words (ppp..fff, soft/medium/hard) and numbered velocity tokens (v1, vel2, vl3) DECLARE velocity
//    order; inst/INST velocity ranges DECLARE ranges; rr/alt/var + number declare round-robin slots; note names (C4,
//    F#2, Db3) or sampler root notes declare pitched zones. Articulations (from the label) keep groups apart (one pad
//    each). Without declared dynamics, a folder that says it holds velocity layers ("velocity", "dynamics", "vel
//    layers") is ordered by measured RMS and every such decision is marked INFERRED.
//  * Plain numbered variants ("Kick 01", "Kick 02") are AMBIGUOUS (round robin? velocity? alternatives?): flagged, not
//    guessed - one pad each.
//  * Velocity ranges cover 1..127 with no gaps or overlaps unless declared.
//  * Pitched multisamples: one pad per key in the owner's key range, each playing the nearest sampled root with a fixed
//    tune; a stretch report gives each pad's worst-case read ratio (source rate / device rate x 2^(|tune|/12) for up
//    shifts) and flags anything above the engine's validated 4.0. At most 128 pads.
//  * Limits: the default target is <= 64 pads x <= 16 layers (Sampler Dudu v1's view); above 32 layers per pad, or above
//    the target, a reduction plan is reported for the owner to choose - nothing is dropped silently.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sld::organise
{
struct GroupItem
{
    std::int64_t id = 0;                 // index row
    std::string rel, pcmId, contentHash;
    std::string family, role, articulation;   // the effective label
    double rms = 0, peak = 0;            // linear, max over channels (facts v2); 0 = unknown
    double rate = 0; int channels = 0; std::int64_t frames = 0;
    int rootNote = -1;                   // sampler metadata (smpl / INST), -1 = none
    int velLo = 0, velHi = 0;            // declared (inst / INST), 0 = none
    int keyLo = -1, keyHi = -1;          // declared key range (inst / INST), -1 = none
    int loops = 0;                       // sampler loops declared (not representable in a Sampler Dudu kit: reported)
};

struct PlanLayer { int item = -1; int velLo = 1, velHi = 127; double tuneSemis = 0; int rr = 0; bool velDeclared = false, velInferred = false; };
struct PlanPad
{
    std::string name, family, role, articulation;
    enum Mode { Velocity, RoundRobin } mode = Velocity;
    std::vector<PlanLayer> layers;
    int note = -1;                       // pitched: the key; else -1 (the profile / default layout decides)
    bool pitched = false;
    double worstReadRatio = 0;           // pitched: worst case at the device rate used for the plan
    std::vector<std::string> evidence, flags;
};
struct PlanReport { std::string code, where, detail; };
struct KitPlan
{
    std::vector<PlanPad> pads;
    std::vector<PlanReport> report;      // fidelity / ambiguity / stretch / reduction plan
};
struct PlanOptions
{
    double deviceRate = 48000;
    int keyLo = -1, keyHi = -1;          // pitched key range (owner); -1 = from declared key ranges, else sampled roots
    int maxStretchSemis = 12;            // a key further than this from every root gets no pad (reported)
    int targetPads = 64, targetLayers = 16;
};

// Parsed name tokens (exposed for tests)
struct NameTokens { int dynamicsRank = -1, velIndex = -1, rr = -1, note = -1; bool plainNumber = false; std::string stem; std::vector<std::string> evidence; };
NameTokens parseName (const std::string& rel);
int noteFromName (const std::string& token);             // "C4" -> 60, "F#2" -> 42, "Db3" -> 49; -1 if not a note

KitPlan planKit (const std::vector<GroupItem>& items, const PlanOptions& opt = {});
} // namespace sld::organise
