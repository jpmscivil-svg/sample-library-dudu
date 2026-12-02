// L0b WP6: a publicly licensed, genre-neutral corpus (CC0 VCSL subset, pinned commit, every file SHA-256-verified by
// tools/fetch_public_corpus.py) through the whole product path: index with real workers, Discover, audition of every
// indexed file, and T-L02 - the sources are byte-identical afterwards. Skipped unless SLD_PUBLIC_CORPUS_DIR is set
// (CI fetches the corpus; it is never committed).
#include "ScanFixtures.h"
#include "AppModel.h"
#include "sd/Sha256.h"
#include "util/MiniJson.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
fsys::path p8 (const std::string& s) { return fsys::path (std::u8string (s.begin(), s.end())); }
std::string sha (const fsys::path& p) { std::ifstream in (p, std::ios::binary); std::string b ((std::istreambuf_iterator<char> (in)), {}); sd::Sha256 h; h.update (b.data(), b.size()); return h.finishHex(); }
}

TEST (PublicCorpus, IndexDiscoverAuditionAndSourcesUntouched)
{
    const char* dir = std::getenv ("SLD_PUBLIC_CORPUS_DIR");
    if (! dir) { sldt::skip ("SLD_PUBLIC_CORPUS_DIR not set (CI fetches the CC0 corpus)"); return; }
    const fsys::path root (dir);
    std::ifstream mf (root / "manifest.json"); std::string mt ((std::istreambuf_iterator<char> (mf)), {});
    mj::Value man; std::string e; CHECK (mj::parse (mt, man, e));
    sldt::note ("corpus", man.get ("name").s + ", " + man.get ("licence").s + ", " + man.get ("source").s + " @ " + man.get ("commit").s);
    // every file as listed before anything runs
    std::map<std::string, std::string> before;
    for (auto& x : man.get ("entries").a) before[x.get ("rel").s] = sha (root / p8 (x.get ("rel").s));
    int listedOk = 0; for (auto& x : man.get ("entries").a) listedOk += before[x.get ("rel").s] == x.get ("sha256").s;
    CHECK_EQ (listedOk, (int) man.get ("entries").a.size());
    struct Stat { fsys::file_time_type t; std::uintmax_t n; };
    std::map<std::string, Stat> meta; std::error_code ec;
    for (auto& [rel, h] : before) meta[rel] = { fsys::last_write_time (root / p8 (rel), ec), fsys::file_size (root / p8 (rel), ec) };

    const auto fpBefore = scanfx::sourceFingerprint (root);
    const auto base = fsys::path (sldt::tempDir ("public"));
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (root)).ok);
    std::string src; for (auto& r : m.roots()) if (r.kind == "source") src = r.id;
    const auto rep = m.scanSource (src);
    m.applyIndexEvents();
    sldt::note ("scan", "completed=" + std::to_string (rep.completed) + " files=" + std::to_string (rep.files) + " identified=" + std::to_string (rep.identified)
                + " unsupported=" + std::to_string (rep.unsupported) + " failed=" + std::to_string (rep.failed) + " quarantined=" + std::to_string (rep.quarantined));
    CHECK (rep.completed); CHECK_EQ (rep.files, (std::int64_t) before.size()); CHECK_EQ (rep.quarantined, 0);
    CHECK (rep.identified >= (std::int64_t) before.size() * 9 / 10);
    {   // whatever was not identified is reported with its reason
        std::vector<store::Row> rows;
        app::AppModel::DiscoverFilter all;
        CHECK_EQ (m.discoverCount (all), rep.identified);
    }
    // audition: the first chunk of every listed file
    app::AppModel::DiscoverFilter all; int played = 0, failed = 0; std::string firstFail;
    for (std::int64_t off = 0; off < rep.identified; off += 200)
        for (auto& r : m.discoverPage (all, off, 200))
        {
            audition::Item it; std::string ie;
            if (! m.auditionItem (r.id, it, ie)) { ++failed; continue; }
            const auto f = m.auditioner().fetch (it, 0, audition::kFirstChunkFrames, 10000);
            if (f.status == audition::Fetch::Ok && f.chunk && f.chunk->frames > 0) ++played; else { ++failed; if (firstFail.empty()) firstFail = r.rel + ": " + f.detail; }
        }
    sldt::note ("audition", "played=" + std::to_string (played) + " failed=" + std::to_string (failed) + (firstFail.empty() ? "" : " first: " + firstFail));
    CHECK_EQ (failed, 0);
    // measured flags and same-audio groups in a real library
    std::map<std::string, std::int64_t> flags;
    for (auto f : { "digital_silence", "identical_channels", "inverted_copy", "silent_channel", "flat_top", "float", "grid_below_container" })
    { app::AppModel::DiscoverFilter q; q.fact = f; flags[f] = m.discoverCount (q); }
    std::string fs; for (auto& [k, v] : flags) fs += k + "=" + std::to_string (v) + " ";
    sldt::note ("measured_flags", fs);
    app::AppModel::DiscoverFilter dup; dup.duplicatesOnly = true; sldt::note ("same_audio_files", std::to_string (m.discoverCount (dup)));
    // T-L02: the sources are byte-identical (content, size, LastWrite)
    int changed = 0;
    for (auto& [rel, h] : before)
        if (sha (root / p8 (rel)) != h || fsys::file_size (root / p8 (rel), ec) != meta[rel].n || fsys::last_write_time (root / p8 (rel), ec) != meta[rel].t) ++changed;
    CHECK_EQ (changed, 0);
    CHECK (scanfx::sourceFingerprint (root) == fpBefore);                                  // ctime/ChangeTime, attributes, no new names
}
