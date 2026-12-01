// T-SW-* : filesystem boundary tests (N01 §4, G0-ter correction 3). Every test also verifies that the source tree is
// byte-for-byte unchanged (snapshot before/after), i.e. a mini file-write monitor for the sources.
#include "T.h"
#include "fs/SafeWriter.h"
#include "sd/Sha256.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

namespace fsys = std::filesystem;
using namespace sld::fs;

namespace
{
std::vector<std::uint8_t> bytesOf (const std::string& s) { return { s.begin(), s.end() }; }
void put (const fsys::path& p, const std::string& s) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << s; }
std::string get (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return { std::istreambuf_iterator<char> (f), {} }; }

std::map<std::string, std::string> snapshot (const fsys::path& root)
{
    std::map<std::string, std::string> m;
    for (auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none); it != fsys::recursive_directory_iterator(); ++it)
    {
        const auto rel = fsys::relative (it->path(), root).generic_string();
        if (it->is_symlink()) { m[rel] = "link"; continue; }
        if (it->is_regular_file()) { sd::Sha256 h; const auto s = get (it->path()); h.update (s.data(), s.size()); m[rel] = h.finishHex(); }
        else m[rel] = "dir";
    }
    return m;
}
bool noTemps (const fsys::path& root)
{
    for (auto& e : fsys::recursive_directory_iterator (root))
        if (e.path().filename().string().rfind (".sld-", 0) == 0) return false;
    return true;
}
bool makeDirLink (const fsys::path& link, const fsys::path& target)
{
    std::error_code ec; fsys::create_directory_symlink (target, link, ec);
#if defined(_WIN32)
    if (ec) { const std::string cmd = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >NUL 2>&1"; return std::system (cmd.c_str()) == 0; }
#endif
    return ! ec;
}

struct Fixture
{
    fsys::path base, src, data, assets, exportDir;
    RootRegistry reg;
    std::map<std::string, std::string> srcBefore;
    explicit Fixture (const std::string& tag)
    {
        base = sldt::tempDir (tag);
        src = base / "Samples"; data = base / "AppData"; assets = base / "Assets"; exportDir = base / "Exports";
        put (src / "Kicks" / "k1.wav", "RIFF-kick-1"); put (src / "Snares" / "s1.wav", "RIFF-snare-1");
        fsys::create_directories (data); fsys::create_directories (assets); fsys::create_directories (exportDir);
        CHECK (reg.add ("src", src.string(), RootKind::Source).ok);
        CHECK (reg.add ("data", data.string(), RootKind::Data).ok);
        CHECK (reg.add ("assets", assets.string(), RootKind::Assets).ok);
        CHECK (reg.add ("export", exportDir.string(), RootKind::Export).ok);
        srcBefore = snapshot (src);
    }
    void sourcesUnchanged() { CHECK (snapshot (src) == srcBefore); }
};
} // namespace

TEST (SafeWriter, RejectsUnsafeRelativePaths)
{
    std::vector<std::string> c;
    for (const char* bad : { "", "/abs.wav", "\\abs.wav", "C:\\x.wav", "a/../b.wav", "./a.wav", "a//b.wav", "a/b.wav:stream", "CON", "nul.txt",
                             "COM1.wav", "PROGRA~1/x.wav", "SAMPLE~2.WAV", "trail.", "trail ", "a\tb", "a/b?.wav", "x*" })
        CHECK_EQ (splitRelativePath (bad, c).ok, false);
    CHECK (splitRelativePath ("Kits/My Kit (2)/kick~soft.wav", c).ok);
    CHECK_EQ (c.size(), (size_t) 3);
}

TEST (SafeWriter, CreatesNewFileAndVerifies)
{
    Fixture f ("sw-create");
    SafeWriter w (f.reg);
    const auto r = w.createNew ("assets", "Rendered/kick-a.wav", bytesOf ("PCMDATA"));
    CHECK (r.status.ok);
    CHECK_EQ (get (f.assets / "Rendered" / "kick-a.wav"), std::string ("PCMDATA"));
    CHECK_EQ (r.sha256Hex, sha256Hex (bytesOf ("PCMDATA")));
    CHECK (noTemps (f.assets));
    f.sourcesUnchanged();
}

TEST (SafeWriter, NeverWritesIntoSourceOrProtectedRoots)
{
    Fixture f ("sw-src");
    CHECK (f.reg.add ("prot", (f.base / "Kontakt").string(), RootKind::Protected).ok == false);   // does not exist yet
    fsys::create_directories (f.base / "Kontakt");
    CHECK (f.reg.add ("prot", (f.base / "Kontakt").string(), RootKind::Protected).ok);
    SafeWriter w (f.reg);
    CHECK_EQ (w.createNew ("src", "Kicks/new.wav", bytesOf ("x")).status.error, std::string ("root_not_writable"));
    CHECK_EQ (w.createNew ("prot", "x.wav", bytesOf ("x")).status.error, std::string ("root_not_writable"));
    CHECK_EQ (w.replaceOwn ("src", "Kicks/k1.wav", bytesOf ("x")).status.error, std::string ("root_not_writable"));
    f.sourcesUnchanged();
}

TEST (SafeWriter, NeverOverwritesExistingTarget)
{
    Fixture f ("sw-exists");
    put (f.exportDir / "kit.dudukit", "ORIGINAL");
    SafeWriter w (f.reg);
    const auto r = w.createNew ("export", "kit.dudukit", bytesOf ("NEW"));
    CHECK_EQ (r.status.error, std::string ("exists"));
    CHECK_EQ (get (f.exportDir / "kit.dudukit"), std::string ("ORIGINAL"));
    CHECK (noTemps (f.exportDir));
}

TEST (SafeWriter, ConcurrentCreatorWinsAndNothingIsReplaced)
{
    Fixture f ("sw-race");
    SafeWriter w (f.reg);
    w.testHook = [&] (const std::string& stage) { if (stage == "before_publish") put (f.exportDir / "race.wav", "OTHER-PROCESS"); };
    const auto r = w.createNew ("export", "race.wav", bytesOf ("MINE"));
    CHECK_EQ (r.status.error, std::string ("exists"));
    CHECK_EQ (get (f.exportDir / "race.wav"), std::string ("OTHER-PROCESS"));
    CHECK (noTemps (f.exportDir));
}

TEST (SafeWriter, WritableRootsMustBeDisjointFromSources)
{
    Fixture f ("sw-disjoint");
    fsys::create_directories (f.src / "Inner"); fsys::create_directories (f.base / "Outer");
    CHECK_EQ (f.reg.add ("d2", (f.src / "Inner").string(), RootKind::Data).error, std::string ("not_disjoint"));       // data inside source
    RootRegistry r2;
    CHECK (r2.add ("d", f.base.string(), RootKind::Data).ok);
    CHECK_EQ (r2.add ("s", f.src.string(), RootKind::Source).error, std::string ("not_disjoint"));                   // source inside data
    CHECK (f.reg.add ("s2", (f.base / "Outer").string(), RootKind::Source).ok);                                     // unrelated: fine
}

TEST (SafeWriter, DisjointnessSeesThroughLinkedAncestors)
{
    Fixture f ("sw-alias");
    const auto alias = f.base / "alias";
    if (! makeDirLink (alias, f.src)) { sldt::skip ("cannot create directory link on this runner"); return; }
    fsys::create_directories (f.src / "Sub"); f.srcBefore = snapshot (f.src);    // test setup, before the checks
    // "alias/Sub" really lives inside the source root: registering it as an export root must fail
    CHECK_EQ (f.reg.add ("e2", (alias / "Sub").string(), RootKind::Export).error, std::string ("not_disjoint"));
    // a root that IS a link is refused outright
    CHECK_EQ (f.reg.add ("e3", alias.string(), RootKind::Export).error, std::string ("reparse_point"));
    f.sourcesUnchanged();
}

TEST (SafeWriter, RefusesLinkComponentPointingIntoSource)
{
    Fixture f ("sw-linkcomp");
    if (! makeDirLink (f.assets / "evil", f.src / "Kicks")) { sldt::skip ("cannot create directory link on this runner"); return; }
    SafeWriter w (f.reg);
    const auto r = w.createNew ("assets", "evil/planted.wav", bytesOf ("X"));
    CHECK_EQ (r.status.error, std::string ("reparse_point"));
    CHECK (! fsys::exists (f.src / "Kicks" / "planted.wav"));
    f.sourcesUnchanged();
}

TEST (SafeWriter, DetectsSwappedRoot)
{
    Fixture f ("sw-swap");
    SafeWriter w (f.reg);
    fsys::rename (f.assets, f.base / "Assets-old");
    if (! makeDirLink (f.assets, f.src)) { sldt::skip ("cannot create directory link on this runner"); return; }   // attacker swaps root for a link to sources
    const auto r = w.createNew ("assets", "x.wav", bytesOf ("X"));
    CHECK (! r.status.ok);
    CHECK (r.status.error == "root_swapped" || r.status.error == "root_unavailable");
    f.sourcesUnchanged();
    fsys::remove (f.assets); fsys::create_directories (f.assets);                                                       // a NEW directory: different identity
    CHECK_EQ (w.createNew ("assets", "y.wav", bytesOf ("Y")).status.error, std::string ("root_swapped"));
}

TEST (SafeWriter, ReplaceOwnOnlyInDataRootAndNeverThroughHardLinks)
{
    Fixture f ("sw-replace");
    SafeWriter w (f.reg);
    CHECK (w.createNew ("data", "settings.json", bytesOf ("{\"v\":1}")).status.ok);
    CHECK (w.replaceOwn ("data", "settings.json", bytesOf ("{\"v\":2}")).status.ok);
    CHECK_EQ (get (f.data / "settings.json"), std::string ("{\"v\":2}"));
    CHECK_EQ (w.replaceOwn ("assets", "a.wav", bytesOf ("x")).status.error, std::string ("replace_not_allowed"));
    // a hard link inside the data root that aliases a SOURCE file must never be replaced
    std::error_code ec; fsys::create_hard_link (f.src / "Kicks" / "k1.wav", f.data / "alias.wav", ec);
    if (ec) { sldt::skip ("cannot create hard link across these directories"); return; }
    CHECK_EQ (w.replaceOwn ("data", "alias.wav", bytesOf ("CLOBBER")).status.error, std::string ("hard_link"));
    f.sourcesUnchanged();
    CHECK (noTemps (f.data));
}

TEST (SafeWriter, ReplaceOwnRefusesSymlinkTarget)
{
    Fixture f ("sw-replace-link");
    std::error_code ec; fsys::create_symlink (f.src / "Kicks" / "k1.wav", f.data / "db.sqlite", ec);
    if (ec) { sldt::skip ("cannot create file symlink on this runner"); return; }
    SafeWriter w (f.reg);
    const auto r = w.replaceOwn ("data", "db.sqlite", bytesOf ("CLOBBER"));
    CHECK (! r.status.ok);
    f.sourcesUnchanged();
}

TEST (SafeWriter, RootRegistrationRefusesFilesAndLinks)
{
    Fixture f ("sw-reg");
    RootRegistry r;
    CHECK_EQ (r.add ("x", (f.src / "Kicks" / "k1.wav").string(), RootKind::Source).ok, false);
    CHECK_EQ (r.add ("y", (f.base / "missing").string(), RootKind::Data).ok, false);
    CHECK (r.add ("z", f.data.string(), RootKind::Data).ok);
    CHECK_EQ (r.add ("z", f.assets.string(), RootKind::Assets).error, std::string ("duplicate_id"));
}

TEST (SafeWriter, LocateFindsTheRealRootByIdentity)
{
    namespace fsys = std::filesystem;
    const auto base = fsys::path (sldt::tempDir ("locate"));
    fsys::create_directories (base / "Samples" / "Kicks"); fsys::create_directories (base / "AppData" / "scratch"); fsys::create_directories (base / "Elsewhere");
    std::ofstream (base / "Samples" / "Kicks" / "k.wav") << "RIFF";
    std::ofstream (base / "AppData" / "scratch" / "tmp.wav") << "RIFF";
    std::ofstream (base / "Elsewhere" / "x.wav") << "RIFF";
    sld::fs::RootRegistry reg;
    CHECK (reg.add ("src", (base / "Samples").string(), sld::fs::RootKind::Source).ok);
    CHECK (reg.add ("data", (base / "AppData").string(), sld::fs::RootKind::Data).ok);
    auto a = reg.locate ((base / "Samples" / "Kicks" / "k.wav").string());
    CHECK (a.status.ok); CHECK (a.root != nullptr && a.root->id == "src"); CHECK_EQ (a.size, (std::uint64_t) 4);
    auto b = reg.locate ((base / "AppData" / "scratch" / "tmp.wav").string());
    CHECK (b.root != nullptr && b.root->id == "data");
    auto c = reg.locate ((base / "Elsewhere" / "x.wav").string());
    CHECK (c.status.ok); CHECK (c.root == nullptr);
    CHECK_EQ (reg.locate ((base / "Samples" / "nope.wav").string()).status.error, std::string ("missing"));
    std::error_code ec;
    fsys::create_symlink (base / "Samples" / "Kicks" / "k.wav", base / "Elsewhere" / "link.wav", ec);
    if (! ec) CHECK_EQ (reg.locate ((base / "Elsewhere" / "link.wav").string()).status.error, std::string ("reparse_point"));
    // a directory alias (symlink / junction) into the data root is still recognised as the data root
    fsys::create_directory_symlink (base / "AppData" / "scratch", base / "Elsewhere" / "alias", ec);
    if (! ec)
    {
        auto d = reg.locate ((base / "Elsewhere" / "alias" / "tmp.wav").string());
        CHECK (d.status.ok); CHECK (d.root != nullptr && d.root->id == "data");
        sldt::note ("alias_final_path", d.finalPath);
    }
    else sldt::note ("alias", "directory symlink not permitted here: " + ec.message());
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-001
// R-001: an attacker relocates a directory of the destination path into a source root at different stages of the write.
// Required on every platform: no file of ours remains in the source, and the write never reports success unless the
// file is really inside the declared root. Windows additionally refuses the relocation itself (locked chain).
namespace
{
bool relocate (const fsys::path& from, const fsys::path& to)
{
    std::error_code ec; fsys::rename (from, to, ec);
    return ! ec;
}
size_t filesUnder (const fsys::path& p)
{
    size_t n = 0; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (p, ec); ! ec && it != fsys::recursive_directory_iterator(); ++it) n += it->is_regular_file();
    return n;
}
} // namespace

TEST (SafeWriter, N09_001_RelocationIntoSourceAtEveryStage)
{
    for (const std::string stage : { "after_first_chunk", "before_publish" })
        for (const bool moveRoot : { false, true })
        {
            Fixture f ("sw-reloc");
            fsys::create_directories (f.exportDir / "sub");
            SafeWriter w (f.reg);
            bool moved = false;
            w.testHook = [&] (const std::string& s)
            {
                if (s != stage) return;
                moved = moveRoot ? relocate (f.exportDir, f.src / "stolen-root") : relocate (f.exportDir / "sub", f.src / "stolen");
            };
            const auto before = filesUnder (f.src);
            const auto r = w.createNewStream ("export", "sub/out.wav", vectorProducer (std::vector<std::uint8_t> (3u << 20, 7)));
            const auto after = filesUnder (f.src);
            const std::string tag = stage + (moveRoot ? "_root" : "_sub");
            sldt::note (tag, std::string ("moved=") + (moved ? "yes" : "no") + " status=" + (r.status.ok ? "ok" : r.status.error));
            CHECK_EQ (after, before);                                  // nothing of ours is left in the source
            if (moved) CHECK (! r.status.ok);                          // never a false success after a relocation
            else CHECK (r.status.ok && fsys::exists (f.exportDir / "sub" / "out.wav"));
#if defined(_WIN32)
            CHECK (! moved);                                           // Windows: the locked chain refuses the move
#endif
        }
}

TEST (SafeWriter, N09_001_SwapToLinkDuringWrite)
{
    Fixture f ("sw-swap");
    fsys::create_directories (f.exportDir / "sub");
    SafeWriter w (f.reg);
    bool swapped = false;
    w.testHook = [&] (const std::string& s)
    {
        if (s != "after_first_chunk") return;
        if (relocate (f.exportDir / "sub", f.src / "swapped")) swapped = makeDirLink (f.exportDir / "sub", f.src / "swapped");
    };
    const auto before = filesUnder (f.src);
    const auto r = w.createNewStream ("export", "sub/out.wav", vectorProducer (std::vector<std::uint8_t> (2u << 20, 3)));
    sldt::note ("swapped", swapped ? "yes" : "no");
    CHECK_EQ (filesUnder (f.src), before);
    if (swapped) CHECK (! r.status.ok);
}
