// L0b WP6: the synthetic corpus generator is deterministic (same bytes on every platform - the golden digest is pinned,
// so the Windows CI job proves it), and the scanner's view of a generated library agrees file by file with the
// generator's manifest (the oracle): every audio file indexed, ContentHash = SHA-256 of the written bytes, byte-copy
// groups exactly the manifest's, non-audio files ignored.
#include "ScanFixtures.h"
#include "Corpus.h"
#include <map>
#include <set>

using namespace scanfx;

namespace
{
// pinned on first generation (Linux); any platform producing other bytes fails here
constexpr const char* kGolden2000 = "763757824cbc08f0c8c256c08769e6c65d45364bfe8958a9e66ed9939a0ecfde";
}

TEST (Corpus, SyntheticIsDeterministicAndPlatformIndependent)
{
    const auto a = fsys::path (sldt::tempDir ("corpus-a")), b = fsys::path (sldt::tempDir ("corpus-b"));
    sldc::Spec sp; sp.files = 2000;
    sldc::Manifest ma, mb; std::string e;
    CHECK (sldc::synthetic (s8 (a), sp, ma, e)); CHECK_EQ (e, std::string());
    CHECK (sldc::synthetic (s8 (b), sp, mb, e));
    CHECK_EQ (ma.digest(), mb.digest());
    sldt::note ("digest_2000", ma.digest());
    sldt::note ("bytes_2000", std::to_string (ma.totalBytes));
    CHECK_EQ (ma.digest(), std::string (kGolden2000));
    std::map<std::string, int> kinds; for (auto& x : ma.entries) ++kinds[x.kind];
    std::string k; for (auto& [n, c] : kinds) k += n + "=" + std::to_string (c) + " ";
    sldt::note ("kinds", k);
    CHECK (kinds["byte_copy"] > 0); CHECK (kinds["renamed_copy"] > 0); CHECK (kinds["cross_container"] > 0); CHECK (kinds["near_neighbour"] > 0);
    // every listed file exists with the listed size
    int bad = 0; for (auto& x : ma.entries) { std::error_code ec; if (fsys::file_size (a / fsys::path (std::u8string (x.rel.begin(), x.rel.end())), ec) != x.size || ec) ++bad; }
    CHECK_EQ (bad, 0);
    // another seed gives another corpus
    sldc::Manifest mc; sp.seed = 7; const auto c = fsys::path (sldt::tempDir ("corpus-c"));
    CHECK (sldc::synthetic (s8 (c), sp, mc, e)); CHECK (mc.digest() != ma.digest());
}

TEST (Corpus, ScannerAgreesWithTheManifest)
{
    World w ("corpus-scan");
    sldc::Spec sp; sp.files = 3000;
    sldc::Manifest m; std::string e;
    CHECK (sldc::synthetic (s8 (w.base / "Src"), sp, m, e));
    FakeIdentifier fid;
    scan::Scanner sc (w.idx, w.reg, fid);
    const auto r = sc.scanRoot ("src", { 2, 256 });
    sldt::note ("scan", "completed=" + std::to_string (r.completed) + " dirs=" + std::to_string (r.dirs) + " files=" + std::to_string (r.files) + " identified=" + std::to_string (r.identified) + " skipped_names=" + std::to_string (r.skippedNames));
    CHECK (r.completed); CHECK_EQ (r.identified, 3000); CHECK_EQ (r.failed + r.unstable + r.busy, 0);
    std::map<std::string, std::string> want;                                   // rel -> sha256 (audio files only)
    for (auto& x : m.entries) if (x.kind != "other") want[x.rel] = x.sha256;
    std::vector<store::Row> rows;
    w.idx.db().query ("SELECT rel_path, content_hash FROM files WHERE root_id = 'src' AND state = 'present'", {}, rows);
    CHECK_EQ (rows.size(), want.size());
    int mismatched = 0;
    for (auto& row : rows)
    {
        const auto it = want.find (std::get<std::string> (row[0]));
        if (it == want.end() || it->second != std::get<std::string> (row[1])) ++mismatched;
    }
    CHECK_EQ (mismatched, 0);
    {
        std::set<std::string> have; for (auto& row : rows) have.insert (std::get<std::string> (row[0]));
        int shown = 0; for (auto& [rel, sha] : want) if (! have.count (rel) && shown++ < 20) sldt::note ("not_indexed", rel);
    }
    CHECK_EQ (w.idx.db().scalarInt ("SELECT count(*) FROM files WHERE rel_path = 'readme.txt'").value_or (-1), 0);
    // exact ContentHash groups == the manifest's groups of identical bytes (as sets of members)
    std::map<std::string, std::set<std::string>> expect;
    for (auto& [rel, sha] : want) expect[sha].insert ("src:" + rel);
    std::set<std::set<std::string>> expectGroups; for (auto& [sha, mem] : expect) if (mem.size() > 1) expectGroups.insert (mem);
    std::set<std::set<std::string>> got;
    for (std::int64_t off = 0;; off += 500)
    {
        std::vector<store::DuplicateGroup> page; store::GroupPage gp; gp.offset = off; gp.limit = 500;
        CHECK (w.idx.exactGroups (false, gp, page).ok);
        for (auto& g : page) got.insert (std::set<std::string> (g.members.begin(), g.members.end()));
        if ((std::int64_t) page.size() < gp.limit) break;
    }
    sldt::note ("hash_groups", std::to_string (got.size()) + " (manifest " + std::to_string (expectGroups.size()) + ")");
    CHECK (! expectGroups.empty());
    CHECK (got == expectGroups);
}

// L0b WP6 finding W2: names without an exact UTF-8 form (POSIX invalid UTF-8; Windows unpaired surrogates) were
// indexed under a lossy name. They are now skipped and counted, and never addressed by a substituted name.
TEST (Corpus, W2_StrictUtf8Names)
{
    CHECK (fs::validUtf8 ("plain.wav")); CHECK (fs::validUtf8 ("Se\xC3\xB1" "al.wav")); CHECK (fs::validUtf8 ("\xF0\x9F\x8E\xB5"));
    CHECK (! fs::validUtf8 ("bad-\xC3\x28")); CHECK (! fs::validUtf8 ("\xC0\xAF"));           // bad continuation; overlong '/'
    CHECK (! fs::validUtf8 ("\xED\xA0\x80"));                                                   // encoded surrogate (WTF-8 / CESU)
    CHECK (! fs::validUtf8 ("\xF4\x90\x80\x80")); CHECK (! fs::validUtf8 ("\xE2\x82"));        // above U+10FFFF; truncated
    std::vector<std::string> c;
    CHECK (! fs::splitRelativePath ("dir/bad-\xC3\x28.wav", c).ok);
#ifndef _WIN32
    World w ("w2-names");
    writeFile (w.base / "Src" / "good.wav", "RIFF....");
    writeFile (w.base / "Src" / std::string ("bad-\xC3\x28.wav"), "RIFF....");
    FakeIdentifier fid; scan::Scanner sc (w.idx, w.reg, fid);
    const auto r = sc.scanRoot ("src", { 1, 16 });
    CHECK (r.completed); CHECK_EQ (r.skippedNames, 1); CHECK_EQ (r.identified, 1);
#endif
}
