// Durable assets and kit export (N01 §6, SLD-G0b-011, C-10).
//  * AssetStore: the owner-chosen ASSETS root (outside the app folder and the data root). Rendered / imported /
//    materialised samples are stored content-addressed and written only through SafeWriter.
//  * Exporter: self-contained (collected folder, .dudukitz) and referenced (.dudukit, .dudupad) exports into an EXPORT
//    root, all through SafeWriter (no-replace publish). Every copied sample is re-verified against its recorded ContentHash.
//  * Validator: every referenced path is opened, located by handle (final path + identity), must lie in a SOURCE or
//    ASSETS root and never under the data root / caches / scratch / temp, and its ContentHash (and PcmId when recorded)
//    is re-computed by a scan worker and compared. Any failure blocks the export.
#pragma once
#include <atomic>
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
// B3-06: `cancel` (optional) is observed while waiting for a worker (200 ms slices) and stops a running call (error "cancelled").
// leaseWaitMs bounds the wait for a free worker (error "busy" after it).
SampleIdentity identify (worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::string& path, bool withPcm,
                         const std::atomic<bool>* cancel = nullptr, int leaseWaitMs = 30000);
// B4-06: how export / validation wait for workers. The default is short ("busy" after 500 ms) because a caller may be the
// message thread; the shell runs exports on a job thread with a 30 s wait and the panel's cancel.
struct WorkerWait { const std::atomic<bool>* cancel = nullptr; int leaseWaitMs = 500; };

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
    Validator (const fs::RootRegistry& reg, worker::WorkerPool& pool, WorkerWait wait = {}) : reg_ (reg), pool_ (pool), wait_ (wait) {}
    ValidationReport validateKit (const sd::Kit& kit);
    ValidationReport validatePad (const sd::Pad& pad, int padIndex);
private:
    void checkSample (const sd::SampleRef& s, const std::string& where, ValidationReport& rep);
    const fs::RootRegistry& reg_; worker::WorkerPool& pool_; WorkerWait wait_;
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
    // N17 (023): cleanup outcome of the private staging / scratch folders. Unknown content is never deleted; anything
    // retained is reported here (it does not by itself invalidate an export that was already published).
    std::vector<Issue> retained;
};
#define SLD_EXPORT_RETAINED 1
class Exporter
{
public:
    Exporter (const fs::RootRegistry& reg, const fs::SafeWriter& w, worker::WorkerPool& pool, std::string dataRootId)
        : reg_ (reg), w_ (w), pool_ (pool), data_ (std::move (dataRootId)) {}
    // Self-contained collected folder: <folderRel>/<kit>.dudukit + <folderRel>/Samples/...
    ExportResult collected (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel);
    // Self-contained portable kit archive (.dudukitz). N17 (023): the archive is written BY THE LIBRARY, exclusively
    // through SafeWriter (stored ZIP in the exact format of the pinned core writer), into a private staging folder of
    // the export root; it is validated with the pinned core archive validator (read-only), every entry is extracted
    // exclusively through SafeWriter into a private scratch folder of the data root and re-verified (ContentHash +
    // PcmId per layer), and only then published with one no-replace rename. The pinned core's file-writing functions
    // (writeMonolith / openMonolith) are not used: they would write, overwrite or delete in a shared namespace.
    ExportResult monolith (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel);
    // Referenced kit (.dudukit) / pad preset (.dudupad): only after the Validator passes.
    // keepLibraryLocations: the owner chose to keep the library's source locations ("library.layers.*.location") in
    // this referenced kit; self-contained exports always strip them (design D2 4.4)
    ExportResult referencedKit (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel, bool keepLibraryLocations = false);
    ExportResult referencedPad (const sd::Pad& pad, bool includeRouting, const std::string& exportRootId, const std::string& fileRel);
    // Asset-independent formats: processing presets (.dudufx) and MIDI maps (.dudumap). No samples, nothing to validate.
    ExportResult fxPreset (const sd::FxPreset& p, const std::string& exportRootId, const std::string& fileRel);
    ExportResult midiMap (const sd::MidiMap& m, const std::string& exportRootId, const std::string& fileRel);
    // Test hook: "validated" (all layers checked, nothing written yet), "staged" (everything written to staging,
    // before verification) and "scratch" (monolith: the private verification folder exists, nothing extracted yet).
    // Not for production use.
    std::function<void (const std::string& stage, const std::string& stagingAbs)> testHook;
    WorkerWait wait;                                       // B4-06: lease wait / cancel for every worker call of an export
private:
    void collectedImpl (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel, ExportResult& res);
    void monolithImpl (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel, ExportResult& res);
    ExportResult writeText (const std::string& text, const std::string& exportRootId, const std::string& fileRel);
    const fs::RootRegistry& reg_; const fs::SafeWriter& w_; worker::WorkerPool& pool_; std::string data_;
};

// Streams a source file (opened without following links) into a SafeWriter producer.
fs::Producer fileProducer (const std::string& path, std::shared_ptr<std::string> errorOut = nullptr);
std::string absPathIn (const fs::RootRegistry& reg, const std::string& rootId, const std::string& rel);
void stripLibraryLocations (sd::Kit& kit);   // removes library.layers.*.location (owner paths) from a kit copy
} // namespace sld::kit
