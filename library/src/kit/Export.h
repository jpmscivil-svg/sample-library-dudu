// Durable assets and kit export (N01 §6, SLD-G0b-011, C-10).
//  * AssetStore: the owner-chosen ASSETS root (outside the app folder and the data root). Rendered / imported /
//    materialised samples are stored content-addressed and written only through SafeWriter.
//  * Exporter: self-contained (collected folder, .dudukitz) and referenced (.dudukit, .dudupad) exports into an EXPORT
//    root, all through SafeWriter (no-replace publish). Every copied sample is re-verified against its recorded ContentHash.
//  * Validator: every referenced path is opened, located by handle (final path + identity), must lie in a SOURCE or
//    ASSETS root and never under the data root / caches / scratch / temp, and its ContentHash (and PcmId when recorded)
//    is re-computed by a scan worker and compared. Any failure blocks the export.
#pragma once
#include "fs/SafeWriter.h"
#include "worker/WorkerHost.h"
#include "sd/Presets.h"
#include <functional>
#include <string>
#include <vector>

namespace sld::kit
{
struct Issue { std::string where, code, detail; };

// ------------------------------------------------------------------------------------------------ identity via worker
struct SampleIdentity { bool ok = false; std::string contentHash, pcmId, status, error; bool stable = false; };
// Asks a scan worker of the pool for ContentHash (+ PcmId when withPcm). Never parses audio in this process.
SampleIdentity identify (worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::string& path, bool withPcm);

// ------------------------------------------------------------------------------------------------ assets
struct AssetRef { std::string rel, absPath, contentHash; bool reused = false; };
class AssetStore
{
public:
    AssetStore (const fs::RootRegistry& reg, const fs::SafeWriter& w, std::string assetsRootId);
    // Content-addressed: <kind>/<h0h1>/<sha256>.<ext>. An existing asset with the same hash is reused after its bytes
    // are re-verified; a different file at that name is an error (never replaced).
    fs::Status put (const std::vector<std::uint8_t>& bytes, const std::string& kind, const std::string& ext, AssetRef& out);
    fs::Status putFile (const std::string& srcPath, const std::string& expectHash, const std::string& kind, const std::string& ext, AssetRef& out);
private:
    fs::Status finish (const fs::WriteResult& wr, const std::string& rel, const std::string& hash, AssetRef& out);
    const fs::RootRegistry& reg_; const fs::SafeWriter& w_; std::string root_;
};

// ------------------------------------------------------------------------------------------------ validator
struct ValidationReport
{
    bool ok = true;
    int checked = 0;
    std::vector<Issue> issues;
    void fail (std::string where, std::string code, std::string detail = {}) { ok = false; issues.push_back ({ std::move (where), std::move (code), std::move (detail) }); }
};
class Validator
{
public:
    Validator (const fs::RootRegistry& reg, worker::WorkerPool& pool) : reg_ (reg), pool_ (pool) {}
    ValidationReport validateKit (const sd::Kit& kit);
    ValidationReport validatePad (const sd::Pad& pad, int padIndex);
private:
    void checkSample (const sd::SampleRef& s, const std::string& where, ValidationReport& rep);
    const fs::RootRegistry& reg_; worker::WorkerPool& pool_;
};

// ------------------------------------------------------------------------------------------------ export
struct ExportResult
{
    bool ok = false;
    std::vector<Issue> issues;
    std::string mainRel;           // the kit/pad/archive file, relative to the export root
    std::string mainAbs;
    int copied = 0, shared = 0;
    bool selfContained = false;
    int dependsOn = 0;             // referenced exports: number of library/assets files the export depends on
};
class Exporter
{
public:
    Exporter (const fs::RootRegistry& reg, const fs::SafeWriter& w, worker::WorkerPool& pool, std::string dataRootId)
        : reg_ (reg), w_ (w), pool_ (pool), data_ (std::move (dataRootId)) {}
    // Self-contained collected folder: <folderRel>/<kit>.dudukit + <folderRel>/Samples/...
    ExportResult collected (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel);
    // Self-contained portable kit archive (.dudukitz), built by the pinned core writer in the data root's scratch area,
    // then published into the export root through SafeWriter and re-validated with the core archive validator.
    ExportResult monolith (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel);
    // Referenced kit (.dudukit) / pad preset (.dudupad): only after the Validator passes.
    ExportResult referencedKit (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel);
    ExportResult referencedPad (const sd::Pad& pad, bool includeRouting, const std::string& exportRootId, const std::string& fileRel);
    // Asset-independent formats: processing presets (.dudufx) and MIDI maps (.dudumap). No samples, nothing to validate.
    ExportResult fxPreset (const sd::FxPreset& p, const std::string& exportRootId, const std::string& fileRel);
    ExportResult midiMap (const sd::MidiMap& m, const std::string& exportRootId, const std::string& fileRel);
    // Test hook: "validated" (all layers checked, nothing written yet) and "staged" (everything written to staging,
    // before verification). Not for production use.
    std::function<void (const std::string& stage, const std::string& stagingAbs)> testHook;
private:
    ExportResult writeText (const std::string& text, const std::string& exportRootId, const std::string& fileRel);
    const fs::RootRegistry& reg_; const fs::SafeWriter& w_; worker::WorkerPool& pool_; std::string data_;
};

// Streams a source file (opened without following links) into a SafeWriter producer.
fs::Producer fileProducer (const std::string& path, std::shared_ptr<std::string> errorOut = nullptr);
std::string absPathIn (const fs::RootRegistry& reg, const std::string& rootId, const std::string& rel);
} // namespace sld::kit
