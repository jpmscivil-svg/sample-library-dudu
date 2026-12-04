// L0c C4 Kit Builder model (design D2 4.4; review B1-01, -07, -12, -13, -16, -17).
//  * A draft is the owner's kit under construction. It lives in USER DATA (v8): kit_drafts (kit-level JSON without
//    pads) + kit_draft_pads (one row per pad, <= 256 KiB each - well below the restore's 1 MiB per value) + kit_ops
//    (undo; NOT backed up, not owner authority).
//  * Edits happen in memory. They are persisted on gesture end, at most once per 500 ms (debounced), and on save /
//    close. The commit latency is measured and reported.
//  * Undo: each edit records the inverse patch of the pad it changed ("replace pad N with <before>"), <= 64 KiB per op
//    and <= 4 MiB per draft, pruned oldest first. An edit whose inverse is larger is an undo barrier (reported).
//  * References: the LOCATION ("<rootId>:<rel>") is authoritative; the absolute path is derived from the registry when
//    the kit is built for playback or export (a relabelled drive keeps working). fileHash + pcmDigest stay the identity.
//  * Kit.library (top level only) = {"v":1,"layers":{"<pad>.<layer>":{pcm,fileHash,location,role}}}. An entry applies
//    only while that layer's digests still match it; otherwise it is reported "stale" and ignored.
//  * Defaults: <= 64 pads and <= 16 layers per pad (Sampler Dudu v1's view). Larger only by explicit owner choice, which
//    the fidelity report names ("not visible in Sampler Dudu v1").
//  * Round trip: idempotent after one normalisation (draft -> Kit -> JSON -> Kit is equal to draft -> Kit).
#pragma once
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include "sd/Kit.h"
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sld::kit
{
constexpr std::size_t kMaxPadJson = 262144;       // per kit_draft_pads row (schema CHECK too)
constexpr std::size_t kMaxKitJson = 262144;
constexpr std::size_t kMaxOpBytes = 65536;
constexpr std::size_t kMaxOpsPerDraft = 4u << 20;
constexpr std::int64_t kPersistEveryMs = 500;

struct DraftIssue { std::string where, code, detail; };
struct LibEntry { std::string pcm, fileHash, location, role; };

// What the owner chose for a layer: a library item that a worker has just re-identified (C2 "pad assignment" rule).
struct SampleChoice
{
    std::string rootId, rel;                  // the location
    std::string absPath;                      // derived from the registry now (re-derived at build time)
    std::string contentHash, pcmId;           // re-identified now (worker), equal to the index row's
    std::int64_t frames = 0; double rate = 0; int channels = 0;
    std::string role;                          // the effective label role ("" = unknown)
};

class Draft
{
public:
    // ---- loading / creating (user data) -----------------------------------------------------------------------------
    static bool create (store::UserData& ud, const std::string& name, std::int64_t& id, std::string& error);
    // Loads the draft; LoadReport pad errors, stale library entries and unknown roots go to `issues`.
    bool load (store::UserData& ud, std::int64_t id, std::vector<DraftIssue>& issues, std::string& error);
    struct Info { std::int64_t id = 0; std::string name; std::int64_t updatedAt = 0; int pads = 0; };
    static std::vector<Info> list (store::UserData& ud);
    static bool remove (store::UserData& ud, std::int64_t id, std::string& error);

    // ---- edits (memory) --------------------------------------------------------------------------------------------
    // Every edit returns "" or a refusal reason; nothing changes on a refusal.
    std::string setBeyondV1 (bool allow);           // the explicit owner choice for > 64 pads / > 16 layers
    std::string assign (int pad, int layer, const SampleChoice& c);   // layer == -1 appends
    std::string removeLayer (int pad, int layer);
    std::string clearPad (int pad);
    // replaces a pad wholesale (one undo step): the layers' library entries are given per layer index; every entry
    // must match its layer's digests (a plan materialised from re-identified files)
    std::string setPad (int pad, const sd::Pad& p, const std::map<int, LibEntry>& layerLib);
    std::string setPadName (int pad, const std::string& name);
    std::string setPadNumber (int pad, const std::string& field, double value);   // levelDb, pan, tuneSemis, chokeGroup, output, polyLimit, note
    std::string setName (const std::string& name);
    bool undo (std::string* why = nullptr);
    int undoDepth() const { return (int) ops_.size(); }

    // ---- persistence -----------------------------------------------------------------------------------------------
    bool dirty() const { return kitDirty_ || ! dirtyPads_.empty() || opsDirty_; }
    void gestureEnd() { flushRequested_ = true; }
    // Persists if requested / due: at most once per kPersistEveryMs. force = save/close.
    bool flush (store::UserData& ud, std::int64_t nowMs, bool force, std::string& error);
    std::int64_t lastCommitMicros() const { return lastCommitUs_; }
    std::int64_t maxCommitMicros() const { return maxCommitUs_; }
    int commits() const { return commits_; }

    // ---- building a Kit (playback / export) ------------------------------------------------------------------------
    // absPath derived from each layer's location (registry); unknown / unregistered roots are reported "offline".
    sd::Kit build (const fs::RootRegistry& reg, std::vector<DraftIssue>& issues) const;
    // Fidelity notes for the owner: beyond v1, stale library entries, offline locations.
    std::vector<DraftIssue> fidelity (const fs::RootRegistry& reg) const;

    std::int64_t id() const { return id_; }
    const sd::Kit& kit() const { return kit_; }
    const std::map<std::string, LibEntry>& library() const { return lib_; }
    bool beyondV1() const { return beyondV1_; }

    // serialisation helpers (public for tests)
    static std::string padJson (const sd::Pad& pad, int index);
    std::string kitJson() const;
    std::string rowJson (int pad) const;                     // the persisted kit_draft_pads row (pad + its layers' entries)

private:
    struct Op { int pad = -1; std::string before; std::map<std::string, LibEntry> libBefore; bool barrier = false; std::size_t bytes = 0; std::int64_t seq = 0; bool persisted = false; };
    std::string begin (int pad, Op& op) const;            // captures the inverse of the pad about to change
    std::string commitEdit (int pad, Op&& op);            // size checks, then records the op
    std::map<std::string, LibEntry> libOfPad (int pad) const;
    static std::string key (int pad, int layer) { return std::to_string (pad) + "." + std::to_string (layer); }
    std::string limits (int pad, std::size_t layers) const;

    std::int64_t id_ = 0;
    sd::Kit kit_;
    std::map<std::string, LibEntry> lib_;
    bool beyondV1_ = false;
    std::deque<Op> ops_;
    std::size_t opBytes_ = 0;
    std::int64_t nextSeq_ = 1;
    std::set<std::int64_t> deletedSeqs_;
    bool kitDirty_ = false, opsDirty_ = false, flushRequested_ = false;
    std::set<int> dirtyPads_;
    std::int64_t lastFlushMs_ = 0, lastCommitUs_ = 0, maxCommitUs_ = 0;
    int commits_ = 0;
};
} // namespace sld::kit
