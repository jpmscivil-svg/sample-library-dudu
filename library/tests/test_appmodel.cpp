// N09 SLD-G1a-003: protection is bootstrapped from the saved roots BEFORE any writable store opens; the session fails
// closed when protection cannot be re-established; a root that cannot be saved is not kept.
#include "T.h"
#include "AppModel.h"
#include "sqlite3.h"
#include <filesystem>
#include <fstream>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
size_t entries (const fsys::path& p) { size_t n = 0; std::error_code ec; for (auto it = fsys::recursive_directory_iterator (p, ec); ! ec && it != fsys::recursive_directory_iterator(); ++it) ++n; return n; }
} // namespace

TEST (AppModel, N09_003_SavedRootsComeBackBeforeStoresOpen)
{
    const auto base = fsys::path (sldt::tempDir ("am-boot"));
    fsys::create_directories (base / "Samples"); fsys::create_directories (base / "Exports");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "Samples")).ok);
        CHECK (m.addExport (s8 (base / "Exports")).ok);
    }
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    int src = 0, exp = 0; for (auto& r : m.roots()) { src += r.kind == "source" && r.state == "ok"; exp += r.kind == "export" && r.state == "ok"; }
    CHECK_EQ (src, 1); CHECK_EQ (exp, 1);
}

TEST (AppModel, N09_003_OverlapAfterRelocationFailsClosed)
{
    const auto base = fsys::path (sldt::tempDir ("am-overlap"));
    fsys::create_directories (base / "Samples");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "Samples")).ok);
    }
    // the data folder is moved INSIDE the saved source (e.g. restored from a backup to the wrong place)
    fsys::rename (base / "Data", base / "Samples" / "Data");
    const auto before = entries (base / "Samples");
    app::AppModel m; std::string err;
    CHECK (! m.open (s8 (base / "Samples" / "Data"), kExe, err));
    sldt::note ("refusal", err);
    CHECK (err.find ("protection unresolved") == 0);
    CHECK_EQ (entries (base / "Samples"), before);                 // the read-only bootstrap wrote nothing
}

TEST (AppModel, N09_003_OfflineSourceStillProtects)
{
    const auto base = fsys::path (sldt::tempDir ("am-offline"));
    fsys::create_directories (base / "Drive" / "Samples");
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "Drive" / "Samples")).ok);
    }
    fsys::rename (base / "Drive", base / "Drive-elsewhere");          // the drive "comes back" under another path
    fsys::create_directories (base / "Drive-elsewhere" / "Samples" / "inner");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    bool offline = false; for (auto& r : m.roots()) offline |= r.state.find ("offline") == 0;
    CHECK (offline);
    const auto st = m.setAssets (s8 (base / "Drive-elsewhere" / "Samples" / "inner"));
    CHECK (! st.ok); CHECK_EQ (st.error, std::string ("not_disjoint"));
}

TEST (AppModel, N09_003_ReplacedSourceIsProtectedTwice)
{
    const auto base = fsys::path (sldt::tempDir ("am-replaced"));
    fsys::create_directories (base / "Samples");
    { app::AppModel m; std::string err; CHECK (m.open (s8 (base / "Data"), kExe, err)); CHECK (m.addSource (s8 (base / "Samples")).ok); }
    fsys::rename (base / "Samples", base / "Old"); fsys::create_directories (base / "Samples" / "x");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    CHECK (! m.setAssets (s8 (base / "Samples" / "x")).ok);                // the new folder at the path is protected
    fsys::create_directories (base / "Old" / "y");
    CHECK (! m.setAssets (s8 (base / "Old" / "y")).ok);                    // and so is the old one by identity
}

TEST (AppModel, N09_003_RootThatCannotBeSavedIsNotKept)
{
    const auto base = fsys::path (sldt::tempDir ("am-full"));
    fsys::create_directories (base / "Samples"); fsys::create_directories (base / "Exports");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    auto& db = m.userData().db();
    // the insert of the root record fails (as on a full disk); simulated deterministically with a trigger
    CHECK (db.exec ("CREATE TEMP TRIGGER fail_roots BEFORE INSERT ON main.roots BEGIN SELECT RAISE(ABORT, 'SQLITE_FULL (simulated)'); END;").ok);
    const auto st = m.addExport (s8 (base / "Exports"));
    sldt::note ("save_result", st.error + " " + st.detail);
    CHECK (! st.ok); CHECK_EQ (st.error, std::string ("root_not_saved"));
    for (auto& r : m.roots()) CHECK (r.kind != "export");                   // not registered after a failed save
}

// ------------------------------------------------------------------------------------------------ L0b T-ID-4
// A relabelled drive (the same folder - same identity - under another path) is recognised and reattached under its own
// root id; a clone or copy (same content signature, different identity) is asked about and never merged.
TEST (AppModel, TID4_RelabelledDriveIsRecognisedAndACloneIsAskedAbout)
{
    const auto base = fsys::path (sldt::tempDir ("am-tid4"));
    for (auto d : { "Kicks", "Snares", "Pads" }) fsys::create_directories (base / "E-Drive" / "Library" / d);
    for (auto f : { "Kicks/k1.wav", "Snares/s1.wav", "Pads/p1.wav", "readme.txt" }) std::ofstream (base / "E-Drive" / "Library" / f, std::ios::binary) << "data-" << f;
    std::string firstId;
    {
        app::AppModel m; std::string err;
        CHECK (m.open (s8 (base / "Data"), kExe, err));
        CHECK (m.addSource (s8 (base / "E-Drive" / "Library")).ok);
        for (auto& r : m.roots()) if (r.kind == "source") firstId = r.id;
    }
    fsys::rename (base / "E-Drive", base / "F-Drive");                       // the drive comes back with another letter
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    std::string state; for (auto& r : m.roots()) if (r.id == firstId) state = r.state;
    sldt::note ("before", state);
    const auto s = m.addSource (s8 (base / "F-Drive" / "Library"));
    sldt::note ("relabel", s.ok ? "ok " + s.detail : s.error + " " + s.detail);
    CHECK (s.ok); CHECK_EQ (s.detail, "relabelled:" + firstId);
    int sources = 0; std::string path;
    for (auto& r : m.roots()) if (r.kind == "source") { ++sources; if (r.id == firstId && r.state == "ok") path = r.path; }
    CHECK_EQ (sources, 1);
    CHECK_EQ (path, s8 (base / "F-Drive" / "Library"));
    // a copy of the library (same content, another folder): asked about, not added
    fsys::create_directories (base / "Backup");
    fsys::copy (base / "F-Drive" / "Library", base / "Backup" / "Library", fsys::copy_options::recursive);
    const auto c = m.addSource (s8 (base / "Backup" / "Library"));
    sldt::note ("clone", c.ok ? "ok" : c.error + " " + c.detail);
    CHECK (! c.ok); CHECK_EQ (c.error, std::string ("possible_clone_or_copy"));
    sources = 0; for (auto& r : m.roots()) if (r.kind == "source") ++sources;
    CHECK_EQ (sources, 1);
    // the owner decides it is a separate library
    CHECK (m.addSource (s8 (base / "Backup" / "Library"), app::AppModel::SameAs::NewRoot).ok);
    sources = 0; for (auto& r : m.roots()) if (r.kind == "source") ++sources;
    CHECK_EQ (sources, 2);
    // two unrelated EMPTY folders are never "the same"
    fsys::create_directories (base / "EmptyA"); fsys::create_directories (base / "EmptyB");
    CHECK (m.addSource (s8 (base / "EmptyA")).ok); CHECK (m.addSource (s8 (base / "EmptyB")).ok);
}
