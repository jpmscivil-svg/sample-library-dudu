#include "Export.h"
#include "sd/Sha256.h"
#include "sd/Kit.h"
#include "store/Db.h"
#include "worker/Dispatcher.h"
#include "util/Platform.h"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <set>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <cerrno>
 #include <fcntl.h>
 #include <unistd.h>
#endif

namespace sld::kit
{
namespace fsys = std::filesystem;

std::string absPathIn (const fs::RootRegistry& reg, const std::string& rootId, const std::string& rel)
{
    const auto r = reg.find (rootId);
    if (! r) return {};
    // B2-21: a relative location only - no absolute path, no drive, no ".." component (a restored backup is untrusted)
    if (rel.empty() || rel[0] == '/' || rel[0] == '\\') return {};
#ifdef _WIN32
    if (rel.find (':') != std::string::npos) return {};          // drive / alternate-stream syntax (B3-14: Windows only)
#endif
    for (std::size_t a = 0; a <= rel.size(); )
    {
        auto b = rel.find_first_of ("/\\", a); if (b == std::string::npos) b = rel.size();
        if (rel.compare (a, b - a, "..") == 0) return {};
        a = b + 1;
    }
    fsys::path p (std::u8string (r->path.begin(), r->path.end()));
    p /= fsys::path (std::u8string (rel.begin(), rel.end()));
    const auto u = p.lexically_normal().make_preferred().u8string();
    return std::string (u.begin(), u.end());
}

fs::Producer fileProducer (const std::string& path, std::shared_ptr<std::string> err)
{
#ifdef _WIN32
    auto h = std::shared_ptr<void> (CreateFileW (plat::widen (path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                                 FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr),
                                     [] (void* x) { if (x != INVALID_HANDLE_VALUE) CloseHandle (x); });
    return [h, err] (std::uint8_t* buf, size_t cap) -> long long
    {
        if (h.get() == INVALID_HANDLE_VALUE) { if (err) *err = "open_failed"; return -1; }
        DWORD got = 0;
        if (! ReadFile (h.get(), buf, (DWORD) cap, &got, nullptr)) { if (err) *err = "read_failed"; return -1; }
        return (long long) got;
    };
#else
    auto fd = std::shared_ptr<int> (new int (::open (path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)), [] (int* x) { if (*x >= 0) ::close (*x); delete x; });
    return [fd, err] (std::uint8_t* buf, size_t cap) -> long long
    {
        if (*fd < 0) { if (err) *err = "open_failed"; return -1; }
        for (;;)
        {
            const ssize_t n = ::read (*fd, buf, cap);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && err) *err = "read_failed";
            return (long long) n;
        }
    };
#endif
}

namespace
{
std::string hashOwnFile (const std::string& path)   // our own scratch output (not untrusted input)
{
    auto p = fileProducer (path);
    sd::Sha256 h; std::vector<std::uint8_t> buf (1 << 20);
    for (;;) { const auto n = p (buf.data(), buf.size()); if (n < 0) return {}; if (n == 0) break; h.update (buf.data(), (size_t) n); }
    return h.finishHex();
}
std::string where (int pad, size_t layer) { return "pad " + std::to_string (pad + 1) + " layer " + std::to_string (layer + 1); }
std::string safeName (std::string s)
{
    for (auto& c : s) if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || (unsigned char) c < 0x20) c = '_';
    while (! s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
    if (s.empty()) s = "sample";
    return s;
}
juce::String j (const std::string& s) { return juce::String::fromUTF8 (s.c_str()); }
std::string u (const juce::String& s) { return s.toStdString(); }
} // namespace

// ================================================================================================= library namespace
void stripLibraryLocations (sd::Kit& kit)
{
    // {"v":1,"layers":{key:{pcm,fileHash,location,role}},...}: a copy without every "location"
    if (! kit.library.isObject()) return;
    auto lib = kit.library.clone();
    if (auto* layers = lib.getProperty ("layers", {}).getDynamicObject())
        for (auto& kv : layers->getProperties())
            if (auto* e = kv.value.getDynamicObject()) e->removeProperty ("location");
    kit.library = lib;
}

// ================================================================================================= identity
SampleIdentity identify (worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::string& path, bool withPcm, const std::atomic<bool>* cancel, int leaseWaitMs)
{
    SampleIdentity id;
    std::string err;
    mj::Value src = mj::Value::object();
    if (! worker::sourceRef (reg, path, src, err)) { id.error = err; return id; }
    // L0c (found by the N19 B session): an exclusive LEASE, waiting for a worker - get() refused when the two-worker cap
    // was held by the audition worker and an idle scan worker of the last indexing ("identity_worker_cap_reached")
    worker::WorkerPool::Lease lease;
    const int wait = std::clamp (leaseWaitMs, 0, 30000);
    for (int waited = 0; ! lease; waited += 200)                     // B3-06: cancellable while waiting for a worker
    {
        if (cancel && cancel->load()) { id.error = "cancelled"; return id; }
        lease = pool.lease ("scan", err, std::min (200, std::max (1, wait - waited)));
        if (! lease && waited + 200 >= wait) break;
    }
    if (! lease) { id.error = err.empty() ? std::string ("busy") : "busy: " + err; return id; }   // B4-06: bounded wait (the workers are in use)
    mj::Value req = mj::Value::object();
    req.set ("op", mj::Value::string (withPcm ? "fingerprint" : "hash"));
    for (auto& kv : src.o) req.set (kv.first, kv.second);
    const auto r = lease.get()->call (req, 0, cancel);
    if (cancel && cancel->load()) { if (r.fatal()) lease.retire(); id.error = "cancelled"; return id; }
    if (r.fatal()) { lease.retire(); id.error = std::string ("worker_") + worker::kindName (r.kind); return id; }
    if (r.kind != worker::CallResult::Ok) { id.error = r.detail; return id; }
    id.stable = r.result.get ("stable").b;
    if (withPcm)
    {
        id.status = r.result.get ("status").s;
        id.contentHash = r.result.get ("content_hash").s; id.pcmId = r.result.get ("pcm_id").s;
        id.ok = id.status == "ok" && id.stable;
        if (! id.ok) id.error = id.stable ? "decode_" + id.status : "unstable";
    }
    else
    {
        id.contentHash = r.result.get ("sha256").s; id.ok = id.stable;
        if (! id.ok) id.error = "unstable";
    }
    return id;
}

// ================================================================================================= assets
AssetStore::AssetStore (const fs::RootRegistry& reg, const fs::SafeWriter& w, std::string rootId) : reg_ (reg), w_ (w), root_ (std::move (rootId)) {}

fs::Status AssetStore::finish (const fs::WriteResult& wr, const std::string& rel, const std::string& hash, AssetRef& out)
{
    out.rel = rel; out.absPath = absPathIn (reg_, root_, rel); out.contentHash = hash; out.reused = false;
    if (wr.status.ok) return fs::Status::good();
    if (wr.status.error != "exists") return wr.status;
    // same content address already present: reuse only if its bytes really are that content
    const auto loc = reg_.locate (out.absPath);
    if (! loc.status.ok || ! loc.root || loc.root->id != root_) return fs::Status::fail ("asset_location_invalid", out.absPath);
    if (hashOwnFile (out.absPath) != hash) return fs::Status::fail ("asset_collision", out.absPath);
    out.reused = true;
    return fs::Status::good();
}

fs::Status AssetStore::put (const std::vector<std::uint8_t>& bytes, const std::string& kind, const std::string& ext, AssetRef& out)
{
    const auto r = reg_.find (root_);
    if (! r || r->kind != fs::RootKind::Assets) return fs::Status::fail ("not_an_assets_root", root_);
    const auto h = fs::sha256Hex (bytes);
    const auto rel = safeName (kind) + "/" + h.substr (0, 2) + "/" + h + ext;
    return finish (w_.createNew (root_, rel, bytes), rel, h, out);
}

fs::Status AssetStore::putFile (const std::string& src, const std::string& expectHash, const std::string& kind, const std::string& ext, AssetRef& out)
{
    const auto r = reg_.find (root_);
    if (! r || r->kind != fs::RootKind::Assets) return fs::Status::fail ("not_an_assets_root", root_);
    if (expectHash.size() != 64) return fs::Status::fail ("no_recorded_hash", src);
    const auto rel = safeName (kind) + "/" + expectHash.substr (0, 2) + "/" + expectHash + ext;
    return finish (w_.createNewStream (root_, rel, fileProducer (src), expectHash), rel, expectHash, out);
}

// ================================================================================================= validator
void Validator::checkSample (const sd::SampleRef& s, const std::string& at, ValidationReport& rep)
{
    ++rep.checked;
    const auto path = u (s.absPath);
    if (path.empty()) { rep.fail (at, "no_path"); return; }
    if (s.fileHash.length() != 64) { rep.fail (at, "no_recorded_hash", path); return; }
    const auto loc = reg_.locate (path);
    if (! loc.status.ok) { rep.fail (at, loc.status.error, path); return; }
    for (const auto& r : loc.chain)
        if (r->kind == fs::RootKind::Data) { rep.fail (at, "inside_data_root", loc.finalPath); return; }   // caches, scratch, stores
    if (! loc.root) { rep.fail (at, "outside_library_roots", loc.finalPath); return; }                        // temp and anywhere else
    if (loc.root->kind != fs::RootKind::Source && loc.root->kind != fs::RootKind::Assets) { rep.fail (at, "not_source_or_assets", loc.finalPath); return; }
    if (s.pcmDigest.length() != 64) { rep.fail (at, "no_recorded_pcm", path); return; }   // LD-18: full digests always
    const auto id = identify (pool_, reg_, path, true, wait_.cancel, wait_.leaseWaitMs);
    if (! id.ok) { rep.fail (at, "identity_" + id.error, path); return; }
    if (id.contentHash != u (s.fileHash)) { rep.fail (at, "content_hash_mismatch", path); return; }
    if (id.pcmId != u (s.pcmDigest)) { rep.fail (at, "pcm_id_mismatch", path); return; }
}

ValidationReport Validator::validateKit (const sd::Kit& kit)
{
    ValidationReport rep;
    if (auto s = reg_.revalidate(); ! s.ok) { rep.fail ("roots", s.error, s.detail); return rep; }
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        const auto& pad = kit.pads[(size_t) p];
        if (! pad.used) continue;
        for (size_t l = 0; l < pad.layers.size(); ++l) checkSample (pad.layers[l].sample, where (p, l), rep);
    }
    return rep;
}

ValidationReport Validator::validatePad (const sd::Pad& pad, int padIndex)
{
    ValidationReport rep;
    if (auto s = reg_.revalidate(); ! s.ok) { rep.fail ("roots", s.error, s.detail); return rep; }
    for (size_t l = 0; l < pad.layers.size(); ++l) checkSample (pad.layers[l].sample, where (padIndex, l), rep);
    return rep;
}

// ================================================================================================= export
// ---- N09 SLD-G1a-010/011: every layer passes the common validator (located in a source/assets root by identity, not
// in the data root, ContentHash AND PcmId re-computed by a worker and equal to the record) BEFORE any copy or dedup;
// everything is built in a private staging folder inside the export root, verified completely (re-opened with the core
// loader, every layer resolved to a staged file with the right hash and PcmId), and only then published with one
// no-replace rename. A failure at any point leaves no partial export; staging is removed by identity + marker.
namespace
{
// a private staging / scratch folder; on destruction everything the app created in it (ownership ledger) is removed,
// and anything retained (unknown content) is REPORTED into `sink` - never silently discarded (N17, 023)
struct Staging
{
    const fs::SafeWriter& w; std::string rootId, rel; fs::SafeWriter::DirResult d; std::vector<Issue>* sink;
    Staging (const fs::SafeWriter& wr, std::string root, std::vector<Issue>* out) : w (wr), rootId (std::move (root)), sink (out)
    {
        std::random_device rd; rel = ".sld-staging-" + std::to_string (plat::nowMs()) + "-" + std::to_string (((std::uint64_t) rd() << 32) | rd());
        d = w.makePrivateDir (rootId, rel);
    }
    ~Staging()
    {
        if (! d.status.ok) return;
        const auto s = w.removeOwnedTree (rootId, rel, d.identity, d.token);
        if (! s.ok && sink) sink->push_back ({ "cleanup " + rootId + ":" + rel, s.error, s.detail });
    }
};

// SLD-G2a-001: a long copy observes the cancel per chunk (the writer discards the partial file on -1)
fs::Producer cancellable (fs::Producer p, const std::atomic<bool>* cancel, std::shared_ptr<std::string> err)
{
    if (! cancel) return p;
    return [p = std::move (p), cancel, err] (std::uint8_t* buf, size_t cap) -> long long
    {
        if (cancel->load()) { if (err) *err = "cancelled"; return -1; }
        return p (buf, cap);
    };
}

fs::Producer beneathProducer (const fs::RootRegistry& reg, const std::string& path, std::shared_ptr<std::string> err)
{
    mj::Value ref = mj::Value::object(); std::string e;
    if (! worker::sourceRef (reg, path, ref, e)) return [err, e] (std::uint8_t*, size_t) -> long long { if (err) *err = e; return -1; };
    const auto& rid = ref.get ("root_id");
    // the deny-write handle is closed when the last copy of the producer goes away (RAII; never leaked)
    auto h = std::shared_ptr<fs::ReadHandle> (new fs::ReadHandle (fs::openReadBeneath (ref.get ("root").s, { (std::uint64_t) rid.get ("volume").i, (std::uint64_t) rid.get ("id_hi").i, (std::uint64_t) rid.get ("id_lo").i }, ref.get ("rel").s)),
                                              [] (fs::ReadHandle* p) { if (p->status.ok) fs::closeReadHandle (*p); delete p; });
    auto off = std::make_shared<std::uint64_t> (0);
    return [h, off, err] (std::uint8_t* buf, size_t cap) -> long long
    {
        if (! h->status.ok) { if (err) *err = h->status.error; return -1; }
#ifdef _WIN32
        OVERLAPPED ov {}; ov.Offset = (DWORD) *off; ov.OffsetHigh = (DWORD) (*off >> 32);
        DWORD got = 0;
        if (! ReadFile ((HANDLE) h->native, buf, (DWORD) cap, &got, &ov)) { if (GetLastError() == ERROR_HANDLE_EOF) return 0; if (err) *err = "read_failed"; return -1; }
#else
        const ssize_t got = ::pread ((int) h->native, buf, cap, (off_t) *off);
        if (got < 0) { if (err) *err = "read_failed"; return -1; }
#endif
        *off += (std::uint64_t) got;
        return (long long) got;
    };
}

// verifies a kit re-opened from a staged export: every used layer resolves to a file inside `stagingAbs` whose
// ContentHash and PcmId (worker) equal the source kit's records, layer for layer
void verifyStaged (const sd::Kit& original, sd::Kit& reopened, const juce::File& kitDir, const std::string& stagingAbs,
                   worker::WorkerPool& pool, const fs::RootRegistry& reg, std::vector<Issue>& issues, const WorkerWait& wait)
{
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        const auto& a = original.pads[(size_t) p]; auto& b = reopened.pads[(size_t) p];
        if (a.used != b.used || a.layers.size() != b.layers.size()) { issues.push_back ({ where (p, 0), "staged_layout_mismatch", "" }); continue; }
        for (size_t l = 0; l < b.layers.size(); ++l)
        {
            auto& s = b.layers[l].sample;
            // path resolution only (no decoding in this process): absolute path, else relative to the kit folder
            const juce::File f = s.absPath.isNotEmpty() ? juce::File (s.absPath) : (kitDir != juce::File() ? kitDir.getChildFile (s.relPath) : juce::File());
            if (f == juce::File() || ! f.existsAsFile()) { issues.push_back ({ where (p, l), "staged_unresolved", u (s.relPath) }); continue; }
            const auto file = u (f.getFullPathName());
            if (file.rfind (stagingAbs, 0) != 0) { issues.push_back ({ where (p, l), "staged_outside_export", file }); continue; }
            const auto id = identify (pool, reg, file, true, wait.cancel, wait.leaseWaitMs);
            if (! id.ok || id.contentHash != u (a.layers[l].sample.fileHash) || id.pcmId != u (a.layers[l].sample.pcmDigest))
                issues.push_back ({ where (p, l), "staged_identity_mismatch", id.error });
        }
    }
}
} // namespace

ExportResult Exporter::collected (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel)
{
    ExportResult res; res.selfContained = true;
    collectedImpl (kit, exportRootId, folderRel, res);   // the staging folder is cleaned (and residue reported) on return
    return res;
}

void Exporter::collectedImpl (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel, ExportResult& res)
{
    const auto er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return; }
    { std::vector<std::string> c; if (auto st = fs::splitRelativePath (folderRel, c); ! st.ok) { res.issues.push_back ({ "export", st.error, folderRel }); return; } }
    { fs::FileIdentity x; if (w_.identityOf (exportRootId, folderRel, x).ok) { res.issues.push_back ({ "export", "exists", folderRel }); return; } }
    Validator v (reg_, pool_, wait);
    const auto rep = v.validateKit (kit);                                   // every layer, before anything is written
    if (! rep.ok) { res.issues = rep.issues; return; }
    Staging st (w_, exportRootId, &res.retained);
    if (! st.d.status.ok) { res.issues.push_back ({ "staging", st.d.status.error, st.d.status.detail }); return; }
    if (testHook) testHook ("validated", st.d.absPath);
    const std::string stageRel = st.rel + "/kit";
    const std::string stageAbs = absPathIn (reg_, exportRootId, stageRel);
    sd::Kit out = kit;
    stripLibraryLocations (out);                                             // L0c (D2 4.4): no owner paths leave in a self-contained kit
    std::map<std::string, std::string> byHash;                              // VERIFIED content hash -> rel inside the folder
    std::set<std::string> lowerNames;
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        auto& pad = out.pads[(size_t) p];
        if (! pad.used) continue;
        for (size_t l = 0; l < pad.layers.size(); ++l)
        {
            if (wait.cancel && wait.cancel->load()) { res.issues.push_back ({ "export", "cancelled", "" }); return; }   // B5-06: per sample
            auto& s = pad.layers[l].sample;
            const auto hash = u (s.fileHash);                               // verified equal to the file by the validator
            std::string rel;
            if (auto it = byHash.find (hash); it != byHash.end()) { rel = it->second; ++res.shared; }
            else
            {
                const juce::File src (s.absPath);
                const auto stem = safeName (u (src.getFileNameWithoutExtension())); const auto ext = u (src.getFileExtension());
                for (int k = 1; k < 10000; ++k)
                {
                    rel = "Samples/" + (k == 1 ? stem : stem + " (" + std::to_string (k) + ")") + ext;
                    std::string low = rel; for (auto& c : low) c = (char) std::tolower ((unsigned char) c);
                    if (lowerNames.insert (low).second) break;
                }
                auto err = std::make_shared<std::string>();
                const auto wr = w_.createNewStream (exportRootId, stageRel + "/" + rel, cancellable (beneathProducer (reg_, u (s.absPath), err), wait.cancel, err), hash);
                if (! wr.status.ok) { res.issues.push_back ({ where (p, l), wr.status.error, *err + wr.status.detail }); return; }
                byHash[hash] = rel; ++res.copied;
            }
            s.absPath = j (stageAbs + "/" + rel); s.relPath = j (rel);
            s.originArchive = {}; s.originEntry = {};
        }
    }
    const auto name = safeName (u (kit.name.isEmpty() ? juce::String ("Kit") : kit.name)) + ".dudukit";
    // relative paths only inside the folder, so the published (moved) folder stays self-contained
    for (auto& pad : out.pads) for (auto& l : pad.layers) l.sample.absPath = {};
    const auto json = u (sd::kitToJson (out, juce::File (j (stageAbs))));
    if (auto wr = w_.createNew (exportRootId, stageRel + "/" + name, std::vector<std::uint8_t> (json.begin(), json.end())); ! wr.status.ok)
    { res.issues.push_back ({ "kit", wr.status.error, wr.status.detail }); return; }
    if (testHook) testHook ("staged", stageAbs);
    // complete verification of the staged folder before anything becomes visible
    {
        sd::LoadReport lr; auto back = sd::kitFromJson (juce::File (j (stageAbs + "/" + name)).loadFileAsString(), lr);
        if (! lr.ok || ! lr.padErrors.isEmpty()) { res.issues.push_back ({ "kit", "staged_kit_unreadable", u (lr.fatal) }); return; }
        verifyStaged (kit, back, juce::File (j (stageAbs)), stageAbs, pool_, reg_, res.issues, wait);
        if (! res.issues.empty()) return;
    }
    if (wait.cancel && wait.cancel->load()) { res.issues.push_back ({ "export", "cancelled", "" }); return; }   // B5-06: nothing is published after a cancel
    fs::FileIdentity stagedId;
    if (auto s2 = w_.identityOf (exportRootId, stageRel, stagedId); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); if (s2.error == "publish_rollback_failed") res.retained.push_back ({ "publish", s2.error, s2.detail }); return; }
    if (auto s2 = w_.publishOwned (exportRootId, stageRel, folderRel, stagedId); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); if (s2.error == "publish_rollback_failed") res.retained.push_back ({ "publish", s2.error, s2.detail }); return; }
    res.mainRel = folderRel + "/" + name; res.mainAbs = absPathIn (reg_, exportRootId, res.mainRel);
    res.ok = true;
}

// ================================================================================================= portable archive
// N17 SLD-G1a-023: the portable archive is written and re-opened BY THE LIBRARY, every object exclusively through
// SafeWriter, so every object that cleanup or publication may touch entered the ownership ledger at its creation.
// The format is exactly that of the pinned core writer (stored ZIP: kit.json + samples/...; same names, same headers -
// a regression test compares the bytes with the core writer's output), and the archive is accepted only if the pinned
// core validator (read-only) accepts it.
namespace
{
juce::uint32 crcTable32[256];
const bool crcReady = [] { for (juce::uint32 i = 0; i < 256; ++i) { juce::uint32 c = i; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; crcTable32[i] = c; } return true; }();
juce::uint32 crc32Update (juce::uint32 c, const void* data, size_t n)
{
    auto* p = static_cast<const std::uint8_t*> (data); c = ~c;
    for (size_t i = 0; i < n; ++i) c = crcTable32[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return ~c;
}
void put16 (std::vector<std::uint8_t>& o, std::uint32_t v) { o.push_back ((std::uint8_t) (v & 0xff)); o.push_back ((std::uint8_t) ((v >> 8) & 0xff)); }
void put32 (std::vector<std::uint8_t>& o, std::uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back ((std::uint8_t) ((v >> (8 * i)) & 0xff)); }
std::uint32_t get32 (const std::uint8_t* p) { return (std::uint32_t) p[0] | ((std::uint32_t) p[1] << 8) | ((std::uint32_t) p[2] << 16) | ((std::uint32_t) p[3] << 24); }
std::uint32_t get16 (const std::uint8_t* p) { return (std::uint32_t) p[0] | ((std::uint32_t) p[1] << 8); }

// the pinned core's archive naming rules (Presets.cpp safeFileName / nameProblem), reproduced exactly
bool reservedWinName (const juce::String& component)
{
    auto base = component.upToFirstOccurrenceOf (".", false, false).trimEnd().toUpperCase();
    static const char* fixed[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    for (auto* f : fixed) if (base == f) return true;
    return base.length() == 4 && (base.startsWith ("COM") || base.startsWith ("LPT")) && (juce::CharacterFunctions::isDigit (base[3]) || base[3] == 0xb9 || base[3] == 0xb2 || base[3] == 0xb3);
}
bool entryNameProblem (const juce::String& n)
{
    if (n.isEmpty() || n.containsChar ('\\') || n.startsWithChar ('/') || (n.length() >= 2 && n[1] == ':')) return true;
    for (auto c : n) if (c < 32 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return true;
    juce::StringArray parts; parts.addTokens (n.trimCharactersAtEnd ("/"), "/", "");
    for (auto& c : parts)
        if (c.isEmpty() || c == "." || c == ".." || c.endsWithChar ('.') || c.endsWithChar (' ') || reservedWinName (c)) return true;
    return false;
}
juce::String coreSafeFileName (juce::String s)
{
    s = juce::File::createLegalFileName (s.trim());
    if (s.isEmpty() || s == "." || s == "..") s = "sample";
    return s;
}

long long readAt (const fs::ReadHandle& h, std::uint64_t off, std::uint8_t* buf, size_t cap)
{
#ifdef _WIN32
    OVERLAPPED ov {}; ov.Offset = (DWORD) off; ov.OffsetHigh = (DWORD) (off >> 32);
    DWORD got = 0;
    if (! ReadFile ((HANDLE) h.native, buf, (DWORD) std::min<size_t> (cap, 1u << 30), &got, &ov)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return (long long) got;
#else
    for (;;) { const ssize_t n = ::pread ((int) h.native, buf, cap, (off_t) off); if (n < 0 && errno == EINTR) continue; return (long long) n; }
#endif
}

// a source layer, opened beneath its root by handles (deny-write on Windows)
struct OpenSource { std::shared_ptr<fs::ReadHandle> h; std::string error; };
OpenSource openSource (const fs::RootRegistry& reg, const std::string& path)
{
    OpenSource o; mj::Value ref = mj::Value::object();
    if (! worker::sourceRef (reg, path, ref, o.error)) return o;
    const auto& rid = ref.get ("root_id");
    o.h = std::shared_ptr<fs::ReadHandle> (new fs::ReadHandle (fs::openReadBeneath (ref.get ("root").s, { (std::uint64_t) rid.get ("volume").i, (std::uint64_t) rid.get ("id_hi").i, (std::uint64_t) rid.get ("id_lo").i }, ref.get ("rel").s)),
                                           [] (fs::ReadHandle* p) { if (p->status.ok) fs::closeReadHandle (*p); delete p; });
    if (! o.h->status.ok) o.error = o.h->status.error;
    return o;
}

struct ArchiveItem { std::string name, srcPath, hash; std::vector<std::uint8_t> inline_; fs::FileIdentity id; std::uint32_t crc = 0; std::uint64_t size = 0; };
struct ArchivePlan { sd::Kit out; std::vector<ArchiveItem> items; int copied = 0, shared = 0; };

// mirrors the pinned core writer: names, order, kit.json; then a first pass over every source (through its handle)
// records size, CRC-32 and identity and re-checks the ContentHash
bool planArchive (const sd::Kit& kit, const fs::RootRegistry& reg, ArchivePlan& plan, std::vector<Issue>& issues)
{
    const sd::MonolithLimits lim;
    plan.out = kit;
    stripLibraryLocations (plan.out);
    std::map<std::string, std::string> byHash; std::set<std::string> lowerNames;
    for (int pi = 0; pi < sd::kMaxPads; ++pi)
    {
        auto& pad = plan.out.pads[(size_t) pi];
        if (! pad.used) continue;
        for (size_t li = 0; li < pad.layers.size(); ++li)
        {
            auto& s = pad.layers[li].sample;
            const juce::File src (s.absPath);
            const auto h = u (s.fileHash);                                  // verified equal to the file by the validator
            const auto ext = src.getFileExtension().toLowerCase();
            if (ext != ".wav" && ext != ".wave" && ext != ".aif" && ext != ".aiff" && ext != ".flac") { issues.push_back ({ where (pi, li), "type_not_allowed_in_archive", u (ext) }); return false; }
            juce::String name;
            if (auto f = byHash.find (h); f != byHash.end()) { name = j (f->second); ++plan.shared; }
            else
            {
                const auto stem = coreSafeFileName (src.getFileNameWithoutExtension());
                name = "samples/" + stem + ext;
                for (int k = 2; (lowerNames.count (u (name.toLowerCase())) || entryNameProblem (name)) && k < 100000; ++k) name = "samples/" + stem + "-" + juce::String (k) + ext;
                if (entryNameProblem (name)) name = "samples/sample-" + juce::String ((int) plan.items.size() + 1) + ext;   // as the core: sources so far + 1
                lowerNames.insert (u (name.toLowerCase())); byHash[h] = u (name);
                ArchiveItem it; it.name = u (name); it.srcPath = u (s.absPath); it.hash = h;
                plan.items.push_back (std::move (it)); ++plan.copied;
            }
            s.absPath = {}; s.relPath = name;
        }
    }
    if ((int) plan.items.size() + 1 > lim.maxEntries) { issues.push_back ({ "monolith", "too_many_samples", "" }); return false; }
    const auto json = juce::JSON::toString (sd::kitToVar (plan.out, juce::File()), false).toStdString();
    ArchiveItem kj; kj.name = "kit.json"; kj.inline_.assign (json.begin(), json.end()); kj.size = json.size(); kj.crc = crc32Update (0, json.data(), json.size());
    plan.items.insert (plan.items.begin(), std::move (kj));
    std::uint64_t total = 0; std::vector<std::uint8_t> buf (1 << 20);
    for (auto& it : plan.items)
    {
        if (it.srcPath.empty()) { total += it.size; continue; }
        auto o = openSource (reg, it.srcPath);
        if (! o.error.empty()) { issues.push_back ({ "monolith", "source_" + o.error, it.srcPath }); return false; }
        it.id = o.h->identity;
        sd::Sha256 sha; std::uint64_t off = 0; std::uint32_t crc = 0;
        for (;;)
        {
            const auto n = readAt (*o.h, off, buf.data(), buf.size());
            if (n < 0) { issues.push_back ({ "monolith", "source_read_failed", it.srcPath }); return false; }
            if (n == 0) break;
            sha.update (buf.data(), (size_t) n); crc = crc32Update (crc, buf.data(), (size_t) n); off += (std::uint64_t) n;
        }
        if (sha.finishHex() != it.hash) { issues.push_back ({ "monolith", "source_changed", it.srcPath }); return false; }
        if ((long long) off > lim.maxEntryBytes) { issues.push_back ({ "monolith", "entry_too_large", it.srcPath }); return false; }
        it.size = off; it.crc = crc; total += off;
    }
    if ((long long) total > lim.maxTotalBytes) { issues.push_back ({ "monolith", "archive_too_large", "" }); return false; }
    return true;
}

// the archive as a byte stream for SafeWriter::createNewStream; the second read of every source must give exactly the
// first pass's identity, size and CRC or the stream fails (and nothing is published)
fs::Producer archiveProducer (std::shared_ptr<ArchivePlan> plan, const fs::RootRegistry& reg, std::shared_ptr<std::string> err)
{
    struct Cd { std::string name; std::uint32_t crc, size, offset; };
    struct St { size_t idx = 0; int phase = 0; std::vector<std::uint8_t> pend; size_t pos = 0; std::shared_ptr<fs::ReadHandle> h;
                std::uint64_t dataOff = 0; std::uint32_t crc = 0; std::uint64_t emitted = 0; std::vector<Cd> cd; };
    auto st = std::make_shared<St>();
    const fs::RootRegistry* r = &reg;
    return [plan, st, r, err] (std::uint8_t* buf, size_t cap) -> long long
    {
        auto fail = [&] (const std::string& e) -> long long { if (err) *err = e; return -1; };
        for (;;)
        {
            if (st->pos < st->pend.size())
            {
                const size_t n = std::min (cap, st->pend.size() - st->pos);
                std::memcpy (buf, st->pend.data() + st->pos, n); st->pos += n; st->emitted += n;
                return (long long) n;
            }
            st->pend.clear(); st->pos = 0;
            if (st->phase == 0 && st->idx < plan->items.size())        // local header (+ inline data)
            {
                auto& it = plan->items[st->idx];
                if (st->emitted > 0xFFFFFFF0ull) return fail ("archive_too_large");
                st->cd.push_back ({ it.name, it.crc, (std::uint32_t) it.size, (std::uint32_t) st->emitted });
                auto& o = st->pend;
                put32 (o, 0x04034b50); put16 (o, 20); put16 (o, 0x0800); put16 (o, 0); put16 (o, 0); put16 (o, 0x21);
                put32 (o, it.crc); put32 (o, (std::uint32_t) it.size); put32 (o, (std::uint32_t) it.size); put16 (o, (std::uint32_t) it.name.size()); put16 (o, 0);
                o.insert (o.end(), it.name.begin(), it.name.end());
                if (it.srcPath.empty()) { o.insert (o.end(), it.inline_.begin(), it.inline_.end()); ++st->idx; }
                else
                {
                    auto src = openSource (*r, it.srcPath);
                    if (! src.error.empty()) return fail ("source_" + src.error);
                    if (src.h->identity != it.id) return fail ("source_replaced");
                    st->h = src.h; st->dataOff = 0; st->crc = 0; st->phase = 1;
                }
                continue;
            }
            if (st->phase == 1)                                         // streamed source data
            {
                auto& it = plan->items[st->idx];
                const size_t want = (size_t) std::min<std::uint64_t> (cap, it.size - st->dataOff + 1);   // +1: see growth
                const auto n = want == 0 ? 0 : readAt (*st->h, st->dataOff, buf, want);
                if (n < 0) return fail ("source_read_failed");
                if (st->dataOff + (std::uint64_t) n > it.size) return fail ("source_changed");
                if (n > 0) { st->crc = crc32Update (st->crc, buf, (size_t) n); st->dataOff += (std::uint64_t) n; st->emitted += (std::uint64_t) n; return n; }
                if (st->dataOff != it.size || st->crc != it.crc) return fail ("source_changed");
                st->h.reset(); st->phase = 0; ++st->idx;
                continue;
            }
            if (st->phase == 0)                                         // central directory + end record
            {
                const auto cdStart = st->emitted; auto& o = st->pend;
                for (auto& e : st->cd)
                {
                    put32 (o, 0x02014b50); put16 (o, 20); put16 (o, 20); put16 (o, 0x0800); put16 (o, 0); put16 (o, 0); put16 (o, 0x21);
                    put32 (o, e.crc); put32 (o, e.size); put32 (o, e.size); put16 (o, (std::uint32_t) e.name.size()); put16 (o, 0); put16 (o, 0); put16 (o, 0); put16 (o, 0); put32 (o, 0); put32 (o, e.offset);
                    o.insert (o.end(), e.name.begin(), e.name.end());
                }
                const auto cdLen = (std::uint32_t) o.size();
                if (cdStart + cdLen > 0xFFFFFFF0ull) return fail ("archive_too_large");
                put32 (o, 0x06054b50); put16 (o, 0); put16 (o, 0); put16 (o, (std::uint32_t) st->cd.size()); put16 (o, (std::uint32_t) st->cd.size());
                put32 (o, cdLen); put32 (o, (std::uint32_t) cdStart); put16 (o, 0);
                st->phase = 2;
                continue;
            }
            return 0;                                                    // done
        }
    };
}
} // namespace

ExportResult Exporter::monolith (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel)
{
    ExportResult res; res.selfContained = true;
    monolithImpl (kit, exportRootId, fileRel, res);   // staging and scratch are cleaned (and residue reported) on return
    return res;
}

void Exporter::monolithImpl (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel, ExportResult& res)
{
    const auto er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return; }
    { std::vector<std::string> c; if (auto st = fs::splitRelativePath (fileRel, c); ! st.ok) { res.issues.push_back ({ "export", st.error, fileRel }); return; } }
    { fs::FileIdentity x; if (w_.identityOf (exportRootId, fileRel, x).ok) { res.issues.push_back ({ "export", "exists", fileRel }); return; } }
    Validator v (reg_, pool_, wait);
    const auto rep = v.validateKit (kit);
    if (! rep.ok) { res.issues = rep.issues; return; }
    // 1. the archive is written by the library, exclusively (no-replace), into a private locked staging folder
    Staging st (w_, exportRootId, &res.retained);
    if (! st.d.status.ok) { res.issues.push_back ({ "staging", st.d.status.error, st.d.status.detail }); return; }
    auto lock = w_.lockDirectory (exportRootId, st.rel);
    if (! lock->status.ok) { res.issues.push_back ({ "staging", lock->status.error, lock->status.detail }); return; }
    if (testHook) testHook ("validated", st.d.absPath);
    auto plan = std::make_shared<ArchivePlan>();
    if (! planArchive (kit, reg_, *plan, res.issues)) return;
    const std::string stagedRel = st.rel + "/kit.dudukitz";
    auto perr = std::make_shared<std::string>();
    const auto wr = w_.createNewStream (exportRootId, stagedRel, cancellable (archiveProducer (plan, reg_, perr), wait.cancel, perr));
    if (! wr.status.ok) { res.issues.push_back ({ "monolith", wr.status.error, *perr + " " + wr.status.detail }); return; }
    if (! lock->stillValid()) { res.issues.push_back ({ "staging", "containment_changed", st.rel }); return; }
    if (testHook) testHook ("staged", st.d.absPath);
    // 2. the very object we created (held open by handle, deny-write on Windows) is validated by the pinned core
    //    validator (read-only) and re-read: its bytes must be those written, every entry is extracted exclusively into
    //    a private scratch folder of the data root and re-verified (ContentHash + PcmId) layer by layer
    fs::ReadHandle ah = fs::openReadBeneath (er->path, er->identity, stagedRel);   // deny-write AND deny-rename while verified (N18, ADV18R3-3)
    struct Closer { fs::ReadHandle& h; ~Closer() { if (h.status.ok) fs::closeReadHandle (h); } } closer { ah };
    if (! ah.status.ok || ah.identity != wr.identity) { res.issues.push_back ({ "monolith", "staged_archive_replaced", ah.status.error }); return; }
    const juce::File staged (j (absPathIn (reg_, exportRootId, stagedRel)));
    std::vector<sd::MonolithEntry> entries; juce::StringArray problems;
    if (! sd::validateMonolith (staged, entries, problems)) { res.issues.push_back ({ "monolith", "archive_invalid", u (problems.joinIntoString ("; ")) }); return; }
    { fs::FileIdentity now; if (! w_.identityOf (exportRootId, stagedRel, now).ok || now != wr.identity) { res.issues.push_back ({ "monolith", "staged_archive_replaced", stagedRel }); return; } }
    auto unchanged = [&]() -> bool   // the held object still has exactly the bytes the app wrote
    {
        sd::Sha256 sha; std::vector<std::uint8_t> buf (1 << 20); std::uint64_t off = 0;
        for (;;) { const auto n = readAt (ah, off, buf.data(), buf.size()); if (n < 0) return false; if (n == 0) break; sha.update (buf.data(), (size_t) n); off += (std::uint64_t) n; }
        return sha.finishHex() == wr.sha256Hex;
    };
    if (! unchanged()) { res.issues.push_back ({ "monolith", "staged_archive_changed", "" }); return; }
    Staging verify (w_, data_, &res.retained);
    if (! verify.d.status.ok) { res.issues.push_back ({ "scratch", verify.d.status.error, verify.d.status.detail }); return; }
    if (testHook) testHook ("scratch", verify.d.absPath);
    sd::Kit reopened;
    {
        auto dataStart = [&] (const sd::MonolithEntry& e, std::uint64_t& out) -> bool
        {
            std::uint8_t lh[30];
            if (readAt (ah, e.localOffset, lh, 30) != 30 || get32 (lh) != 0x04034b50) return false;
            out = e.localOffset + 30 + get16 (lh + 26) + get16 (lh + 28); return true;
        };
        const sd::MonolithEntry* kj = nullptr;
        for (auto& e : entries) { if (e.method != 0 || e.directory) { res.issues.push_back ({ "monolith", "unexpected_entry", u (e.name) }); return; } if (e.name == "kit.json") kj = &e; }
        if (! kj) { res.issues.push_back ({ "monolith", "archive_invalid", "no kit.json" }); return; }
        std::uint64_t ds = 0; std::vector<std::uint8_t> kjson ((size_t) kj->size);
        if (! dataStart (*kj, ds) || (kj->size > 0 && readAt (ah, ds, kjson.data(), kjson.size()) != (long long) kjson.size()) || crc32Update (0, kjson.data(), kjson.size()) != kj->crc)
        { res.issues.push_back ({ "monolith", "reopen_failed", "kit.json" }); return; }
        sd::LoadReport lr;
        reopened = sd::kitFromJson (juce::String::fromUTF8 ((const char*) kjson.data(), (int) kjson.size()), lr);
        if (! lr.ok || ! lr.padErrors.isEmpty()) { res.issues.push_back ({ "monolith", "reopen_failed", u (lr.fatal) + u (lr.padErrors.joinIntoString ("; ")) }); return; }
        std::map<juce::String, std::string> extracted;
        int n = 0;
        for (auto& e : entries)
        {
            if (e.name == "kit.json" || e.name.endsWithIgnoreCase (".json")) continue;
            const auto nm = std::to_string (++n) + u (e.name.fromLastOccurrenceOf (".", true, false).toLowerCase());
            std::uint64_t from = 0;
            if (! dataStart (e, from)) { res.issues.push_back ({ "monolith", "reopen_failed", u (e.name) }); return; }
            auto off = std::make_shared<std::uint64_t> (0); auto crc = std::make_shared<std::uint32_t> (0);
            const auto size = e.size; const auto want = e.crc;
            auto xerr = std::make_shared<std::string>();
            fs::ReadHandle* hp = &ah;
            const auto xr = w_.createNewStream (data_, verify.rel + "/" + nm, [hp, from, size, want, off, crc, xerr] (std::uint8_t* b, size_t cap) -> long long
            {
                if (*off >= size) { if (*crc != want) { *xerr = "crc_mismatch"; return -1; } return 0; }
                const auto got = readAt (*hp, from + *off, b, (size_t) std::min<std::uint64_t> (cap, size - *off));
                if (got <= 0) { *xerr = "read_failed"; return -1; }
                *crc = crc32Update (*crc, b, (size_t) got); *off += (std::uint64_t) got; return got;
            });
            if (! xr.status.ok) { res.issues.push_back ({ "monolith", "reopen_failed", u (e.name) + " " + *xerr + " " + xr.status.error }); return; }
            extracted[e.name] = absPathIn (reg_, data_, verify.rel + "/" + nm);
        }
        for (int pi = 0; pi < sd::kMaxPads; ++pi)
            for (size_t li = 0; li < reopened.pads[(size_t) pi].layers.size(); ++li)
            {
                auto& s = reopened.pads[(size_t) pi].layers[li].sample;
                if (! reopened.pads[(size_t) pi].used) continue;
                auto it = extracted.find (s.relPath);
                if (it == extracted.end()) { res.issues.push_back ({ where (pi, li), "staged_unresolved", u (s.relPath) }); return; }
                s.absPath = j (it->second); s.relPath = {};
            }
        verifyStaged (kit, reopened, juce::File(), verify.d.absPath, pool_, reg_, res.issues, wait);
        if (! res.issues.empty()) return;
        // N18 (ADV18-7): what was extracted and verified was still the app's bytes
        if (! unchanged()) { res.issues.push_back ({ "monolith", "staged_archive_changed", "during verification" }); return; }
    }
    // 3. publish exactly the object we created. Hand-over (N18, ADV18R3-3): a second deny-write handle that allows
    //    the rename is opened on the same object BEFORE the verification handle is closed, so writes stay denied
    //    (Windows) throughout; publishOwned re-hashes the file at its destination against the bytes recorded when the
    //    app wrote it and moves it back otherwise (N18, ADV18-6).
    fs::ReadHandle ph = fs::openReadBeneath (er->path, er->identity, stagedRel, true);
    struct Closer2 { fs::ReadHandle& h; ~Closer2() { if (h.status.ok) fs::closeReadHandle (h); } } closer2 { ph };
    if (! ph.status.ok || ph.identity != wr.identity) { res.issues.push_back ({ "monolith", "staged_archive_replaced", ph.status.error }); return; }
    fs::closeReadHandle (ah); ah.status.ok = false;
    lock.reset();
    if (wait.cancel && wait.cancel->load()) { res.issues.push_back ({ "export", "cancelled", "" }); return; }   // B5-06
    if (auto s2 = w_.publishOwned (exportRootId, stagedRel, fileRel, wr.identity); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); if (s2.error == "publish_rollback_failed") res.retained.push_back ({ "publish", s2.error, s2.detail }); return; }
    res.mainRel = fileRel; res.mainAbs = absPathIn (reg_, exportRootId, fileRel);
    res.copied = plan->copied; res.shared = plan->shared;
    res.ok = true;
}

ExportResult Exporter::referencedKit (const sd::Kit& kitIn, const std::string& exportRootId, const std::string& fileRel, bool keepLibraryLocations)
{
    ExportResult res;
    sd::Kit kit = kitIn;
    if (! keepLibraryLocations) stripLibraryLocations (kit);                 // kept only by the owner's choice
    const auto er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    Validator v (reg_, pool_, wait);
    const auto rep = v.validateKit (kit);
    if (! rep.ok) { res.issues = rep.issues; return res; }
    res.dependsOn = rep.checked;
    res.mainRel = fileRel; res.mainAbs = absPathIn (reg_, exportRootId, fileRel);
    const auto json = u (sd::kitToJson (kit, juce::File (j (res.mainAbs)).getParentDirectory()));
    const auto wr = w_.createNew (exportRootId, fileRel, std::vector<std::uint8_t> (json.begin(), json.end()));
    if (! wr.status.ok) { res.issues.push_back ({ "kit", wr.status.error, wr.status.detail }); return res; }
    res.ok = true;
    return res;
}

ExportResult Exporter::referencedPad (const sd::Pad& pad, bool includeRouting, const std::string& exportRootId, const std::string& fileRel)
{
    ExportResult res;
    const auto er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    Validator v (reg_, pool_, wait);
    const auto rep = v.validatePad (pad, 0);
    if (! rep.ok) { res.issues = rep.issues; return res; }
    res.dependsOn = rep.checked;
    res.mainRel = fileRel; res.mainAbs = absPathIn (reg_, exportRootId, fileRel);
    const auto json = u (sd::padPresetToJson (pad, juce::File (j (res.mainAbs)).getParentDirectory(), includeRouting));
    const auto wr = w_.createNew (exportRootId, fileRel, std::vector<std::uint8_t> (json.begin(), json.end()));
    if (! wr.status.ok) { res.issues.push_back ({ "pad", wr.status.error, wr.status.detail }); return res; }
    res.ok = true;
    return res;
}
ExportResult Exporter::writeText (const std::string& text, const std::string& exportRootId, const std::string& fileRel)
{
    ExportResult res; res.selfContained = true;
    const auto er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    res.mainRel = fileRel; res.mainAbs = absPathIn (reg_, exportRootId, fileRel);
    const auto wr = w_.createNew (exportRootId, fileRel, std::vector<std::uint8_t> (text.begin(), text.end()));
    if (! wr.status.ok) { res.issues.push_back ({ "file", wr.status.error, wr.status.detail }); return res; }
    res.ok = true;
    return res;
}

ExportResult Exporter::fxPreset (const sd::FxPreset& p, const std::string& exportRootId, const std::string& fileRel)
{ return writeText (u (sd::fxPresetToJson (p)), exportRootId, fileRel); }

ExportResult Exporter::midiMap (const sd::MidiMap& m, const std::string& exportRootId, const std::string& fileRel)
{ return writeText (u (sd::midiMapToJson (m)), exportRootId, fileRel); }
} // namespace sld::kit
