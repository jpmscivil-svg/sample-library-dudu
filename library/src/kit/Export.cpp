#include "Export.h"
#include "sd/Sha256.h"
#include "store/Db.h"
#include "worker/Dispatcher.h"
#include "util/Platform.h"
#include <cstdio>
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
    const auto* r = reg.find (rootId);
    if (! r) return {};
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

// ================================================================================================= identity
SampleIdentity identify (worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::string& path, bool withPcm)
{
    SampleIdentity id;
    std::string err;
    mj::Value src = mj::Value::object();
    if (! worker::sourceRef (reg, path, src, err)) { id.error = err; return id; }
    auto* w = pool.get ("scan", err);
    if (! w) { id.error = err; return id; }
    mj::Value req = mj::Value::object();
    req.set ("op", mj::Value::string (withPcm ? "fingerprint" : "hash"));
    for (auto& kv : src.o) req.set (kv.first, kv.second);
    const auto r = w->call (req, 0);
    if (r.fatal()) { pool.retire (w); id.error = std::string ("worker_") + worker::kindName (r.kind); return id; }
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
    const auto* r = reg_.find (root_);
    if (! r || r->kind != fs::RootKind::Assets) return fs::Status::fail ("not_an_assets_root", root_);
    const auto h = fs::sha256Hex (bytes);
    const auto rel = safeName (kind) + "/" + h.substr (0, 2) + "/" + h + ext;
    return finish (w_.createNew (root_, rel, bytes), rel, h, out);
}

fs::Status AssetStore::putFile (const std::string& src, const std::string& expectHash, const std::string& kind, const std::string& ext, AssetRef& out)
{
    const auto* r = reg_.find (root_);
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
    for (const auto* r : loc.chain)
        if (r->kind == fs::RootKind::Data) { rep.fail (at, "inside_data_root", loc.finalPath); return; }   // caches, scratch, stores
    if (! loc.root) { rep.fail (at, "outside_library_roots", loc.finalPath); return; }                        // temp and anywhere else
    if (loc.root->kind != fs::RootKind::Source && loc.root->kind != fs::RootKind::Assets) { rep.fail (at, "not_source_or_assets", loc.finalPath); return; }
    if (s.pcmDigest.length() != 64) { rep.fail (at, "no_recorded_pcm", path); return; }   // LD-18: full digests always
    const auto id = identify (pool_, reg_, path, true);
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
struct Staging
{
    const fs::SafeWriter& w; std::string rootId, rel; fs::SafeWriter::DirResult d;
    Staging (const fs::SafeWriter& wr, std::string root) : w (wr), rootId (std::move (root))
    {
        std::random_device rd; rel = ".sld-staging-" + std::to_string (plat::nowMs()) + "-" + std::to_string (((std::uint64_t) rd() << 32) | rd());
        d = w.makePrivateDir (rootId, rel);
    }
    ~Staging() { if (d.status.ok) w.removeOwnedTree (rootId, rel, d.identity, d.token); }
};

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
                   worker::WorkerPool& pool, const fs::RootRegistry& reg, std::vector<Issue>& issues)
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
            const auto id = identify (pool, reg, file, true);
            if (! id.ok || id.contentHash != u (a.layers[l].sample.fileHash) || id.pcmId != u (a.layers[l].sample.pcmDigest))
                issues.push_back ({ where (p, l), "staged_identity_mismatch", id.error });
        }
    }
}
} // namespace

ExportResult Exporter::collected (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel)
{
    ExportResult res; res.selfContained = true;
    const auto* er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    { std::vector<std::string> c; if (auto st = fs::splitRelativePath (folderRel, c); ! st.ok) { res.issues.push_back ({ "export", st.error, folderRel }); return res; } }
    { fs::FileIdentity x; if (w_.identityOf (exportRootId, folderRel, x).ok) { res.issues.push_back ({ "export", "exists", folderRel }); return res; } }
    Validator v (reg_, pool_);
    const auto rep = v.validateKit (kit);                                   // every layer, before anything is written
    if (! rep.ok) { res.issues = rep.issues; return res; }
    Staging st (w_, exportRootId);
    if (! st.d.status.ok) { res.issues.push_back ({ "staging", st.d.status.error, st.d.status.detail }); return res; }
    if (testHook) testHook ("validated", st.d.absPath);
    const std::string stageRel = st.rel + "/kit";
    const std::string stageAbs = absPathIn (reg_, exportRootId, stageRel);
    sd::Kit out = kit;
    std::map<std::string, std::string> byHash;                              // VERIFIED content hash -> rel inside the folder
    std::set<std::string> lowerNames;
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        auto& pad = out.pads[(size_t) p];
        if (! pad.used) continue;
        for (size_t l = 0; l < pad.layers.size(); ++l)
        {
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
                const auto wr = w_.createNewStream (exportRootId, stageRel + "/" + rel, beneathProducer (reg_, u (s.absPath), err), hash);
                if (! wr.status.ok) { res.issues.push_back ({ where (p, l), wr.status.error, *err + wr.status.detail }); return res; }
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
    { res.issues.push_back ({ "kit", wr.status.error, wr.status.detail }); return res; }
    if (testHook) testHook ("staged", stageAbs);
    // complete verification of the staged folder before anything becomes visible
    {
        sd::LoadReport lr; auto back = sd::kitFromJson (juce::File (j (stageAbs + "/" + name)).loadFileAsString(), lr);
        if (! lr.ok || ! lr.padErrors.isEmpty()) { res.issues.push_back ({ "kit", "staged_kit_unreadable", u (lr.fatal) }); return res; }
        verifyStaged (kit, back, juce::File (j (stageAbs)), stageAbs, pool_, reg_, res.issues);
        if (! res.issues.empty()) return res;
    }
    fs::FileIdentity stagedId;
    if (auto s2 = w_.identityOf (exportRootId, stageRel, stagedId); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); return res; }
    if (auto s2 = w_.publishOwned (exportRootId, stageRel, folderRel, stagedId); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); return res; }
    res.mainRel = folderRel + "/" + name; res.mainAbs = absPathIn (reg_, exportRootId, res.mainRel);
    res.ok = true;
    return res;
}

ExportResult Exporter::monolith (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel)
{
    ExportResult res; res.selfContained = true;
    const auto* er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    { std::vector<std::string> c; if (auto st = fs::splitRelativePath (fileRel, c); ! st.ok) { res.issues.push_back ({ "export", st.error, fileRel }); return res; } }
    { fs::FileIdentity x; if (w_.identityOf (exportRootId, fileRel, x).ok) { res.issues.push_back ({ "export", "exists", fileRel }); return res; } }
    Validator v (reg_, pool_);
    const auto rep = v.validateKit (kit);
    if (! rep.ok) { res.issues = rep.issues; return res; }
    // 1. the pinned core writer builds the archive inside a private, locked staging folder of the export root
    Staging st (w_, exportRootId);
    if (! st.d.status.ok) { res.issues.push_back ({ "staging", st.d.status.error, st.d.status.detail }); return res; }
    auto lock = w_.lockDirectory (exportRootId, st.rel);
    if (! lock->status.ok) { res.issues.push_back ({ "staging", lock->status.error, lock->status.detail }); return res; }
    if (testHook) testHook ("validated", st.d.absPath);
    const std::string stagedRel = st.rel + "/kit.dudukitz";
    const juce::File staged (j (absPathIn (reg_, exportRootId, stagedRel)));
    juce::String err; sd::CollectReport crep;
    const bool built = sd::writeMonolith (kit, staged, err, &crep);
    if (! lock->stillValid()) { res.issues.push_back ({ "staging", "containment_changed", st.rel }); return res; }
    // N15 SLD-G1a-021: the core writer's one named output becomes ledger-owned right after it returned (adapter);
    // anything else it may have left (e.g. a temporary file after a failure) stays unknown and is retained
    if (staged.existsAsFile()) w_.claimCreated (exportRootId, st.rel, st.d.identity, "kit.dudukitz", false);
    if (! built || ! crep.changed.isEmpty() || ! crep.missing.isEmpty() || ! crep.errors.isEmpty())
    {
        res.issues.push_back ({ "monolith", "core_writer_failed", u (err) + " " + u (crep.changed.joinIntoString ("; ")) + u (crep.missing.joinIntoString ("; ")) });
        return res;
    }
    if (testHook) testHook ("staged", st.d.absPath);
    // 2. validate the archive and re-open it into a private scratch folder of the data root; every layer must come
    //    back with the recorded ContentHash and PcmId and no pad errors
    std::vector<sd::MonolithEntry> entries; juce::StringArray problems;
    if (! sd::validateMonolith (staged, entries, problems)) { res.issues.push_back ({ "monolith", "archive_invalid", u (problems.joinIntoString ("; ")) }); return res; }
    Staging verify (w_, data_);
    if (! verify.d.status.ok) { res.issues.push_back ({ "scratch", verify.d.status.error, verify.d.status.detail }); return res; }
    if (testHook) testHook ("scratch", verify.d.absPath);   // N18 before-fix: test-enabling hook only
    {
        sd::Kit reopened; sd::LoadReport lr; juce::File cacheDir;
        const bool opened = sd::openMonolith (staged, juce::File (j (verify.d.absPath)), reopened, lr, {}, &cacheDir);
        // N15 SLD-G1a-021: claim exactly what the core extractor reports - its cache folder, the stamp it writes and
        // every layer file it resolved inside that folder; anything else stays unknown and is retained
        const juce::File verifyRoot (j (verify.d.absPath));
        if (cacheDir.isDirectory() && cacheDir.getParentDirectory() == verifyRoot)
        {
            const auto dirName = u (cacheDir.getFileName());
            w_.claimCreated (data_, verify.rel, verify.d.identity, dirName, true);
            if (cacheDir.getChildFile ("complete").existsAsFile()) w_.claimCreated (data_, verify.rel, verify.d.identity, dirName + "/complete", false);
            for (auto& pad : reopened.pads)
                for (auto& layer : pad.layers)
                {
                    const juce::File f (layer.sample.absPath);
                    if (f.existsAsFile() && f.getParentDirectory() == cacheDir)
                        w_.claimCreated (data_, verify.rel, verify.d.identity, dirName + "/" + u (f.getFileName()), false);
                }
        }
        if (! opened || ! lr.ok || ! lr.padErrors.isEmpty())
        { res.issues.push_back ({ "monolith", "reopen_failed", u (lr.fatal) + u (lr.padErrors.joinIntoString ("; ")) }); return res; }
        verifyStaged (kit, reopened, juce::File(), verify.d.absPath, pool_, reg_, res.issues);
        if (! res.issues.empty()) return res;
    }
    // 3. publish with one no-replace rename
    fs::FileIdentity stagedId;
    if (auto s2 = w_.identityOf (exportRootId, stagedRel, stagedId); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); return res; }
    lock.reset();
    if (auto s2 = w_.publishOwned (exportRootId, stagedRel, fileRel, stagedId); ! s2.ok) { res.issues.push_back ({ "publish", s2.error, s2.detail }); return res; }
    res.mainRel = fileRel; res.mainAbs = absPathIn (reg_, exportRootId, fileRel);
    res.copied = crep.copied; res.shared = crep.shared;
    res.ok = true;
    return res;
}

ExportResult Exporter::referencedKit (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel)
{
    ExportResult res;
    const auto* er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    Validator v (reg_, pool_);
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
    const auto* er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    Validator v (reg_, pool_);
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
    const auto* er = reg_.find (exportRootId);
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
