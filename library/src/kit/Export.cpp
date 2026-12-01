#include "Export.h"
#include "sd/Sha256.h"
#include "store/Db.h"
#include "util/Platform.h"
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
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
SampleIdentity identify (worker::WorkerPool& pool, const std::string& path, bool withPcm)
{
    SampleIdentity id;
    std::string err;
    auto* w = pool.get ("scan", err);
    if (! w) { id.error = err; return id; }
    mj::Value req = mj::Value::object();
    req.set ("op", mj::Value::string (withPcm ? "fingerprint" : "hash")); req.set ("path", mj::Value::string (path));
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
    const bool withPcm = s.pcmDigest.isNotEmpty();
    const auto id = identify (pool_, path, withPcm);
    if (! id.ok) { rep.fail (at, "identity_" + id.error, path); return; }
    if (id.contentHash != u (s.fileHash)) { rep.fail (at, "content_hash_mismatch", path); return; }
    if (withPcm && id.pcmId != u (s.pcmDigest)) { rep.fail (at, "pcm_id_mismatch", path); return; }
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
ExportResult Exporter::collected (const sd::Kit& kit, const std::string& exportRootId, const std::string& folderRel)
{
    ExportResult res; res.selfContained = true;
    const auto* er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    const std::string folderAbs = absPathIn (reg_, exportRootId, folderRel);
    sd::Kit out = kit;
    std::map<std::string, std::string> byHash;   // content hash -> rel inside the folder
    std::set<std::string> lowerNames;
    for (int p = 0; p < sd::kMaxPads; ++p)
    {
        auto& pad = out.pads[(size_t) p];
        if (! pad.used) continue;
        for (size_t l = 0; l < pad.layers.size(); ++l)
        {
            auto& s = pad.layers[l].sample;
            const auto at = where (p, l);
            const auto hash = u (s.fileHash);
            if (hash.size() != 64) { res.issues.push_back ({ at, "no_recorded_hash", u (s.absPath) }); continue; }
            const auto loc = reg_.locate (u (s.absPath));
            if (! loc.status.ok) { res.issues.push_back ({ at, loc.status.error, u (s.absPath) }); continue; }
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
                const auto wr = w_.createNewStream (exportRootId, folderRel + "/" + rel, fileProducer (u (s.absPath), err), hash);
                if (! wr.status.ok) { res.issues.push_back ({ at, wr.status.error, *err + wr.status.detail }); continue; }
                byHash[hash] = rel; ++res.copied;
            }
            s.absPath = j (absPathIn (reg_, exportRootId, folderRel + "/" + rel)); s.relPath = j (rel);
            s.originArchive = {}; s.originEntry = {};
        }
    }
    if (! res.issues.empty()) return res;
    const auto name = safeName (u (kit.name.isEmpty() ? juce::String ("Kit") : kit.name)) + ".dudukit";
    const auto json = u (sd::kitToJson (out, juce::File (j (folderAbs))));
    res.mainRel = folderRel + "/" + name; res.mainAbs = absPathIn (reg_, exportRootId, res.mainRel);
    const auto wr = w_.createNew (exportRootId, res.mainRel, std::vector<std::uint8_t> (json.begin(), json.end()));
    if (! wr.status.ok) { res.issues.push_back ({ "kit", wr.status.error, wr.status.detail }); return res; }
    res.ok = true;
    return res;
}

ExportResult Exporter::monolith (const sd::Kit& kit, const std::string& exportRootId, const std::string& fileRel)
{
    ExportResult res; res.selfContained = true;
    const auto* er = reg_.find (exportRootId);
    if (! er || er->kind != fs::RootKind::Export) { res.issues.push_back ({ "export", "not_an_export_root", exportRootId }); return res; }
    for (int p = 0; p < sd::kMaxPads; ++p)
        for (size_t l = 0; l < kit.pads[(size_t) p].layers.size(); ++l)
            if (kit.pads[(size_t) p].used && kit.pads[(size_t) p].layers[l].sample.fileHash.length() != 64)
                res.issues.push_back ({ where (p, l), "no_recorded_hash", u (kit.pads[(size_t) p].layers[l].sample.absPath) });
    if (! res.issues.empty()) return res;
    // 1. the pinned core writer builds the archive in the data root's scratch area (validated: data root, no links)
    std::string scratchPath;
    const std::string scratchRel = "scratch/export/" + std::to_string (plat::nowMs()) + "-" + std::to_string (std::rand()) + ".dudukitz";
    if (auto r = store::validatedDbPath (reg_, data_, scratchRel, scratchPath); ! r.ok) { res.issues.push_back ({ "scratch", "scratch_invalid", r.message }); return res; }
    juce::String err; sd::CollectReport rep;
    const juce::File scratch (j (scratchPath));
    const bool built = sd::writeMonolith (kit, scratch, err, &rep);
    struct Cleanup { juce::File f; ~Cleanup() { f.deleteFile(); } } cleanup { scratch };
    if (! built || ! rep.changed.isEmpty() || ! rep.missing.isEmpty())
    {
        res.issues.push_back ({ "monolith", "core_writer_failed", u (err) + " " + u (rep.changed.joinIntoString ("; ")) + u (rep.missing.joinIntoString ("; ")) });
        return res;
    }
    // 2. publish through SafeWriter (no replace), verifying the published bytes equal the scratch archive
    const auto h = hashOwnFile (scratchPath);
    res.mainRel = fileRel; res.mainAbs = absPathIn (reg_, exportRootId, fileRel);
    const auto wr = w_.createNewStream (exportRootId, fileRel, fileProducer (scratchPath), h);
    if (! wr.status.ok) { res.issues.push_back ({ "monolith", wr.status.error, wr.status.detail }); return res; }
    // 3. re-validate the published archive with the core validator and check every entry against its recorded hash
    std::vector<sd::MonolithEntry> entries; juce::StringArray problems;
    if (! sd::validateMonolith (juce::File (j (res.mainAbs)), entries, problems))
    { res.issues.push_back ({ "monolith", "published_archive_invalid", u (problems.joinIntoString ("; ")) }); return res; }
    std::string cacheDir;
    if (auto r = store::validatedDbPath (reg_, data_, "scratch/verify/" + std::to_string (plat::nowMs()) + "/x", cacheDir); ! r.ok)
    { res.issues.push_back ({ "scratch", "scratch_invalid", r.message }); return res; }
    const juce::File cacheRoot = juce::File (j (cacheDir)).getParentDirectory();
    sd::Kit reopened; sd::LoadReport lr;
    if (! sd::openMonolith (juce::File (j (res.mainAbs)), cacheRoot, reopened, lr)) { res.issues.push_back ({ "monolith", "reopen_failed", u (lr.fatal) }); cacheRoot.deleteRecursively(); return res; }
    for (int p = 0; p < sd::kMaxPads; ++p)
        for (size_t l = 0; l < reopened.pads[(size_t) p].layers.size(); ++l)
        {
            const auto& s = reopened.pads[(size_t) p].layers[l].sample;
            if (! reopened.pads[(size_t) p].used) continue;
            if (u (sd::fileSha256 (juce::File (s.absPath))) != u (s.fileHash) || s.fileHash != kit.pads[(size_t) p].layers[l].sample.fileHash)
                res.issues.push_back ({ where (p, l), "archived_sample_hash_mismatch", u (s.absPath) });
        }
    cacheRoot.deleteRecursively();
    res.copied = rep.copied; res.shared = rep.shared;
    res.ok = res.issues.empty();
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
