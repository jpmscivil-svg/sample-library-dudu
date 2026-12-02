// N17 SLD-G1a-023 (and the N18 adversarial self-review): ownership is proved only by exclusive creation; a known name
// is never evidence. Publication rollback never replaces anything and reports where the publication actually is. The
// ownership marker is deleted only if it is the marker the app created. Deterministic (test hooks), both platforms.
#include "T.h"
#include "fs/SafeWriter.h"
#include <filesystem>
#include <fstream>
#include <map>
#include <tuple>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << bytes; }
fs::FileIdentity idAt (fs::SafeWriter& w, const std::string& root, const std::string& rel) { fs::FileIdentity i; w.identityOf (root, rel, i); return i; }
// N18: publication first moves to a private ".sld-pub-*" name in the destination folder (verified there)
fsys::path privateIn (const fsys::path& dir)
{
    for (auto& e : fsys::directory_iterator (dir)) if (e.path().filename().string().rfind (".sld-pub-", 0) == 0) return e.path();
    return {};
}
struct Env
{
    fsys::path base; fs::RootRegistry reg; std::unique_ptr<fs::SafeWriter> w;
    explicit Env (const std::string& tag)
    {
        base = fsys::path (sldt::tempDir (tag)); fsys::create_directories (base / "Data");
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
    }
};
} // namespace

// GPT R-023 (unit form, without the removed claim API): a file written by another process under the name an app output
// would have is never owned; cleanup retains it and never reports success
TEST (N17, R023_ForeignFileAtAnAnticipatedOutputNameSurvivesCleanup)
{
    Env E ("n17-r023");
    auto stage = E.w->makePrivateDir ("data", "stage");
    CHECK (stage.status.ok);
    { std::ofstream f (E.base / "Data" / "stage" / "kit.dudukitz", std::ios::binary); f << "foreign file not created by app"; }
    CHECK (E.w->createNew ("data", "stage/own.bin", { 1, 2, 3 }).status.ok);
    const auto r = E.w->removeOwnedTree ("data", "stage", stage.identity, stage.token);
    sldt::note ("cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (! r.ok); CHECK_EQ (r.error, std::string ("foreign_residue_retained"));
    CHECK_EQ (bytesOf (E.base / "Data" / "stage" / "kit.dudukitz"), std::string ("foreign file not created by app"));
    CHECK (! fsys::exists (E.base / "Data" / "stage" / "own.bin"));             // what the app created is removed
}

// publication rollback, FILE: the validation at the destination fails (a second link appears) and a foreign file takes
// the original name meanwhile. The move back must not replace it, the report must say where the publication is, and
// (N18, ADV18R3-1) the export name must never have held it.
TEST (N17, R023_RollbackNeverReplacesAForeignFileAtTheOriginalName)
{
    Env E ("n17-rb-file");
    auto stage = E.w->makePrivateDir ("data", "stage");
    CHECK (E.w->createNew ("data", "stage/kit.dudukitz", { 'O', 'U', 'R', 'S' }).status.ok);
    const auto id = idAt (*E.w, "data", "stage/kit.dudukitz");
    const auto from = E.base / "Data" / "stage" / "kit.dudukitz";
    fsys::path priv;
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "published") return;
        priv = privateIn (E.base / "Data");
        std::error_code ec; fsys::create_hard_link (priv, E.base / "Data" / "second-link", ec);
        writeFile (from, "FOREIGN file at the original name");
    };
    const auto p = E.w->publishOwned ("data", "stage/kit.dudukitz", "Out.dudukitz", id);
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok);
    CHECK_EQ (p.error, std::string ("publish_rollback_failed"));
    CHECK (! priv.empty()); CHECK (p.detail.find (priv.filename().string()) != std::string::npos);
    CHECK_EQ (bytesOf (from), std::string ("FOREIGN file at the original name"));     // never replaced
    CHECK (! fsys::exists (E.base / "Data" / "Out.dudukitz"));                       // the export name never held it
    CHECK_EQ (bytesOf (priv), std::string ("OURS"));                                 // the publication is where the report says
}

// publication rollback, DIRECTORY: a foreign EMPTY directory takes the original name (POSIX rename would silently
// replace an empty directory). It must survive with its identity, and the report must name the actual location.
TEST (N17, R023_RollbackNeverReplacesAForeignEmptyDirectoryAtTheOriginalName)
{
    Env E ("n17-rb-dir");
    auto stage = E.w->makePrivateDir ("data", "stage");
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", { 1 }).status.ok);
    const auto id = idAt (*E.w, "data", "stage/kit");
    const auto from = E.base / "Data" / "stage" / "kit";
    fs::FileIdentity foreignDir;
    fsys::path priv;
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "published") return;
        priv = privateIn (E.base / "Data");
        writeFile (priv / "intruder.wav", "inserted during publication");
        fsys::create_directory (from);
        foreignDir = idAt (*E.w, "data", "stage/kit");
    };
    const auto p = E.w->publishOwned ("data", "stage/kit", "Published", id);
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok);
    CHECK_EQ (p.error, std::string ("publish_rollback_failed"));
    CHECK (! priv.empty()); CHECK (p.detail.find (priv.filename().string()) != std::string::npos);
    CHECK (fsys::is_directory (from)); CHECK (fsys::is_empty (from));
    CHECK (idAt (*E.w, "data", "stage/kit") == foreignDir);                         // the foreign directory itself
    CHECK (! fsys::exists (E.base / "Data" / "Published"));                         // the export name never held it
    CHECK (fsys::exists (priv / "a.bin"));
    CHECK_EQ (bytesOf (priv / "intruder.wav"), std::string ("inserted during publication"));
}

// control: without a collision the publication is moved back and the report says so
TEST (N17, R023_RollbackWithoutCollisionMovesBackAndSaysSo)
{
    Env E ("n17-rb-ok");
    auto stage = E.w->makePrivateDir ("data", "stage");
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", { 1 }).status.ok);
    const auto id = idAt (*E.w, "data", "stage/kit");
    E.w->testHook = [&] (const std::string& at) { if (at == "published") writeFile (privateIn (E.base / "Data") / "intruder.wav", "x"); };
    const auto p = E.w->publishOwned ("data", "stage/kit", "Published", id);
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok); CHECK_EQ (p.error, std::string ("foreign_content"));
    CHECK (p.detail.find ("moved back") != std::string::npos);
    CHECK (! fsys::exists (E.base / "Data" / "Published"));
    CHECK (idAt (*E.w, "data", "stage/kit") == id);
    CHECK (fsys::exists (E.base / "Data" / "stage" / "kit" / "intruder.wav"));
}

// ADV-2 (deterministic form): the marker NAME now points at a foreign file carrying the very token bytes. Cleanup must
// not delete it (its identity is not the marker the app created) and must not report success.
TEST (N17, ADV2_ASwappedOwnershipMarkerIsRetained)
{
    Env E ("n17-marker");
    auto stage = E.w->makePrivateDir ("data", "stage");
    CHECK (stage.status.ok);
    CHECK (E.w->createNew ("data", "stage/a.bin", { 1 }).status.ok);
    writeFile (E.base / "Elsewhere" / "user-file", stage.token);                  // same bytes as the marker
    fsys::rename (E.base / "Elsewhere" / "user-file", E.base / "Data" / "stage" / ".sld-owned");
    const auto r = E.w->removeOwnedTree ("data", "stage", stage.identity, stage.token);
    sldt::note ("cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (! r.ok);
    CHECK (fsys::exists (E.base / "Data" / "stage" / ".sld-owned"));
    CHECK_EQ (bytesOf (E.base / "Data" / "stage" / ".sld-owned"), stage.token);
}
