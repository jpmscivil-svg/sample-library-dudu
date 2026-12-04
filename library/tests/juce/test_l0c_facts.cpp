// L0c C6 (design D2 4.7, review B1-11): facts v2 - RMS per channel and sampler metadata read from the chunk directory
// only (WAV smpl/inst, AIFF INST/MARK, FLAC APPLICATION "riff"), bounded; and the background upgrade of v1 rows, bound
// to the indexed file and never overwriting a newer version. Real workers; synthetic files only.
#include "T.h"
#include "AppModel.h"
#include "JuceUtil.h"
#include "util/MiniJson.h"
#include <cmath>
#include <filesystem>
#include <fstream>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
void le (std::string& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }
void be (std::string& b, std::uint64_t v, int n) { for (int i = n - 1; i >= 0; --i) b.push_back ((char) ((v >> (8 * i)) & 0xff)); }
std::string readAll (const fsys::path& p) { std::ifstream i (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (i)), std::istreambuf_iterator<char>()); }
void writeAll (const fsys::path& p, const std::string& s) { std::ofstream (p, std::ios::binary) << s; }
std::string smplChunk (int root, std::uint32_t loopStart, std::uint32_t loopEnd)
{
    std::string c; le (c, 0, 4); le (c, 0, 4); le (c, 20833, 4); le (c, (std::uint64_t) root, 4); le (c, 0x80000000u, 4); le (c, 0, 4); le (c, 0, 4); le (c, 1, 4); le (c, 0, 4);
    le (c, 0, 4); le (c, 0, 4); le (c, loopStart, 4); le (c, loopEnd, 4); le (c, 0, 4); le (c, 0, 4);
    return c;
}
std::string instChunk() { return std::string ("\x3c\x00\x00\x37\x41\x01\x40", 7); }   // root 60, keys 55..65, velocity 1..64
// appends chunks to a JUCE-written WAV and fixes the RIFF size
void addWavChunks (const fsys::path& p, const std::vector<std::pair<std::string, std::string>>& chunks)
{
    auto s = readAll (p);
    for (auto& [id, body] : chunks) { s += id; le (s, body.size(), 4); s += body; if (body.size() & 1) s.push_back (0); }
    std::string sz; le (sz, s.size() - 8, 4); s.replace (4, 4, sz);
    writeAll (p, s);
}
mj::Value factsOf (app::AppModel& m, const std::string& rel, std::int64_t* version = nullptr)
{
    std::vector<store::Row> rows;
    store::Db& db = m.index().db();
    if (! db.query ("SELECT c.json, c.facts_version FROM files f JOIN container_facts c ON c.content_hash = f.content_hash WHERE f.rel_path = ?", { rel }, rows).ok || rows.empty()) return {};
    if (version) *version = std::get<std::int64_t> (rows[0][1]);
    mj::Value v; std::string e; mj::parse (std::get<std::string> (rows[0][0]), v, e); return v;
}
struct Session
{
    fsys::path base; app::AppModel m; std::string rootId;
    explicit Session (const char* tag) : base (sldt::tempDir (tag)) { fsys::create_directories (base / "Src"); }
    juce::File src (const std::string& rel) { return juce::File (juce::String ((base / "Src" / rel).u8string().c_str())); }
    bool openAndScan()
    {
        std::string err;
        if (! m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err)) return false;
        if (! m.addSource (s8 (base / "Src")).ok) return false;
        for (auto& r : m.roots()) if (r.kind == "source") rootId = r.id;
        return m.scanSource (rootId).completed;
    }
};
} // namespace

TEST (L0cFacts, SamplerMetadataAndRmsAreReadFromTheContainerOnly)
{
    Session S ("l0c-facts1");
    const double r = 48000;
    sldj::writeAudio (S.src ("Keys/Piano C4.wav"), { sldj::sine (24000, 261.63, r, 0.5f) }, r, 24);
    addWavChunks (S.base / "Src" / "Keys" / "Piano C4.wav", { { "smpl", smplChunk (60, 1000, 20000) }, { "inst", instChunk() } });
    sldj::writeAudio (S.src ("Keys/Organ.aif"), { sldj::sine (8000, 440.0, r, 0.25f) }, r, 16, "aiff");
    {   // AIFF INST (root 57, keys 50..64, velocity 1..127) and MARK (2 markers) appended to the FORM
        auto s = readAll (S.base / "Src" / "Keys" / "Organ.aif");
        std::string inst; inst += (char) 57; inst += (char) 0; inst += (char) 50; inst += (char) 64; inst += (char) 1; inst += (char) 127; be (inst, 0, 2); be (inst, 1, 2); be (inst, 1, 2); be (inst, 2, 2); be (inst, 0, 2); be (inst, 0, 2); be (inst, 0, 2);
        std::string mark; be (mark, 2, 2); be (mark, 1, 2); be (mark, 100, 4); mark += '\x01'; mark += 'a'; be (mark, 2, 2); be (mark, 7000, 4); mark += '\x01'; mark += 'b';
        s += "INST"; be (s, inst.size(), 4); s += inst; s += "MARK"; be (s, mark.size(), 4); s += mark;
        std::string sz; be (sz, s.size() - 8, 4); s.replace (4, 4, sz);
        writeAll (S.base / "Src" / "Keys" / "Organ.aif", s);
    }
    sldj::writeAudio (S.src ("Keys/Bell.flac"), { sldj::sine (12000, 880.0, r, 0.5f) }, r, 16, "flac");
    {   // FLAC APPLICATION block "riff" carrying a smpl chunk, inserted after STREAMINFO
        auto s = readAll (S.base / "Src" / "Keys" / "Bell.flac");
        std::string body = "riff"; body += "smpl"; const auto sm = smplChunk (81, 0, 100); le (body, sm.size(), 4); body += sm;
        std::string blk; blk += (char) 2; be (blk, body.size(), 3); blk += body;
        const bool siLast = (s[4] & 0x80) != 0;
        if (siLast) { s[4] = (char) (s[4] & 0x7f); blk[0] = (char) (blk[0] | 0x80); }
        s.insert (4 + 4 + 34, blk);
        writeAll (S.base / "Src" / "Keys" / "Bell.flac", s);
    }
    sldj::writeAudio (S.src ("Keys/plain.wav"), { sldj::noise (4000, 3) }, r, 16);
    {   // hostile chunk directory: a smpl that claims 4 GB and 1,500 junk chunks - bounded, nothing hangs
        sldj::writeAudio (S.src ("Keys/hostile.wav"), { sldj::noise (4000, 4) }, r, 16);
        auto s = readAll (S.base / "Src" / "Keys" / "hostile.wav");
        for (int i = 0; i < 1500; ++i) { s += "junk"; le (s, 2, 4); s += "xx"; }
        s += "smpl"; le (s, 0xFFFFFFF0u, 4); s += std::string (40, '\0');
        std::string sz; le (sz, s.size() - 8, 4); s.replace (4, 4, sz);
        writeAll (S.base / "Src" / "Keys" / "hostile.wav", s);
    }
    CHECK (S.openAndScan());
    std::int64_t ver = 0;
    const auto p = factsOf (S.m, "Keys/Piano C4.wav", &ver);
    CHECK (ver == 2);
    const auto& sp = p.get ("sampler");
    sldt::note ("wav_sampler", mj::write (sp));
    CHECK (sp.get ("root_note").i == 60); CHECK (std::abs (sp.get ("fine_tune_cents").d - 50.0) < 0.01);
    CHECK (sp.get ("loops").a.size() == 1 && sp.get ("loops").a[0].get ("start").i == 1000 && sp.get ("loops").a[0].get ("end").i == 20000);
    CHECK (sp.get ("key_range").a.size() == 2 && sp.get ("key_range").a[0].i == 55 && sp.get ("key_range").a[1].i == 65);
    CHECK (sp.get ("vel_range").a.size() == 2 && sp.get ("vel_range").a[1].i == 64);
    const double rms = p.get ("rms_u").a.empty() ? 0 : (double) p.get ("rms_u").a[0].i / 1e6;   // integer millionths (L-P7)
    sldt::note ("sine_rms", std::to_string (rms));
    CHECK (std::abs (rms - 0.5 / std::sqrt (2.0)) < 0.002);
    const auto a = factsOf (S.m, "Keys/Organ.aif").get ("sampler");
    sldt::note ("aiff_sampler", mj::write (a));
    CHECK (a.get ("root_note").i == 57); CHECK (a.get ("key_range").a.size() == 2 && a.get ("key_range").a[0].i == 50); CHECK (a.get ("markers").i == 2);
    const auto f = factsOf (S.m, "Keys/Bell.flac").get ("sampler");
    sldt::note ("flac_sampler", mj::write (f));
    CHECK (f.get ("root_note").i == 81);
    CHECK (factsOf (S.m, "Keys/plain.wav").get ("sampler").type == mj::Type::Null);   // absent = unknown (L-P7)
    const auto h = factsOf (S.m, "Keys/hostile.wav");
    sldt::note ("hostile", mj::write (h.get ("sampler")));
    CHECK (h.get ("sampler").type == mj::Type::Null);                           // the 4 GB smpl lies beyond the 1,024-chunk cap / not read
    CHECK (S.m.close());
}

TEST (L0cFacts, OlderFactsAreUpgradedOnlyForTheIndexedFileAndNeverOverANewerVersion)
{
    Session S ("l0c-facts2");
    const double r = 48000;
    for (int i = 0; i < 5; ++i) sldj::writeAudio (S.src ("Hits/h" + std::to_string (i) + ".wav"), { sldj::noise (3000 + 100 * i, 40 + (unsigned) i) }, r, 24);
    CHECK (S.openAndScan());
    auto& db = S.m.index().db();
    // as an L0b index left them: version 1, no RMS, no sampler metadata
    CHECK (db.run ("UPDATE container_facts SET facts_version = 1, json = json_remove (json, '$.rms_u', '$.sampler')", {}).ok);
    // one row already carries a NEWER version: never overwritten
    CHECK (db.run ("UPDATE container_facts SET facts_version = 3 WHERE content_hash = (SELECT content_hash FROM files WHERE rel_path = 'Hits/h4.wav')", {}).ok);
    // one file changed after indexing: its facts are not re-analysed under the old content hash
    { std::ofstream (S.base / "Src" / "Hits" / "h3.wav", std::ios::binary | std::ios::app) << "tail"; }
    // resumable: two items now, the rest in the next run
    auto u1 = S.m.upgradeFacts (2);
    sldt::note ("run1", std::to_string (u1.upgraded) + " upgraded, " + std::to_string (u1.remaining) + " remaining");
    CHECK (u1.error.empty()); CHECK (u1.remaining >= 1);
    int progress = 0;
    auto u2 = S.m.upgradeFacts (100, [&] (int, int) { ++progress; });
    sldt::note ("run2", std::to_string (u2.upgraded) + " upgraded, " + std::to_string (u2.skippedChanged) + " changed, " + std::to_string (u2.remaining) + " remaining");
    CHECK (u1.upgraded + u2.upgraded == 3); CHECK (u2.skippedChanged + u1.skippedChanged == 1); CHECK (u2.remaining == 1);   // h3 waits for the next scan
    CHECK (progress == u2.upgraded);
    std::int64_t v = 0;
    CHECK (factsOf (S.m, "Hits/h0.wav", &v).get ("rms_u").a.size() == 1); CHECK (v == 2);
    CHECK (factsOf (S.m, "Hits/h0.wav").get ("fs").type == mj::Type::Null);   // the file identity is not stored as a fact
    factsOf (S.m, "Hits/h4.wav", &v); CHECK (v == 3);
    factsOf (S.m, "Hits/h3.wav", &v); CHECK (v == 1);
    // the next indexing re-reads the changed file (new content hash, current version)
    CHECK (S.m.scanSource (S.rootId).completed);
    factsOf (S.m, "Hits/h3.wav", &v); CHECK (v == 2);
    CHECK (S.m.close());
}
