// L0d D4: owner settings (user data, "ui.*" keys, bounded and re-validated on read) and the local problem report
// (written only into the data root; nothing is sent anywhere).
#include "T.h"
#include "AppModel.h"
#include <filesystem>
#include <fstream>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;
namespace { std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); } }

TEST (L0dSettings, SettingsAreBoundedAndTheReportStaysInTheDataRoot)
{
    const fsys::path base (sldt::tempDir ("l0d-settings"));
    fsys::create_directories (base / "Samples");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    CHECK (m.addSource (s8 (base / "Samples")).ok);
    CHECK (m.setting ("ui.gain", "0.7") == "0.7");
    CHECK (m.setSetting ("ui.gain", "0.5", err)); CHECK (m.setting ("ui.gain", "0.7") == "0.5");
    CHECK (! m.setSetting ("auto_backup_slot", "3", err));                   // the app's own keys are not owner settings
    CHECK (! m.setSetting ("ui.x", std::string (2000, 'a'), err));
    CHECK (m.userData().db().run ("UPDATE settings SET value = ? WHERE key = 'ui.gain'", { std::string (5000, 'b') }).ok);   // a tampered backup
    CHECK (m.setting ("ui.gain", "0.7") == "0.7");
    const auto path = m.writeErrorReport ({ "indexing: 3 files", "not assigned: busy" }, err);
    CHECK (! path.empty()); sldt::note ("report", path);
    CHECK (fsys::path (path).parent_path() == base / "Data" / "reports");
    std::ifstream in (path); std::string text ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char>());
    CHECK (text.find ("not assigned: busy") != std::string::npos); CHECK (text.find ("advice:") != std::string::npos);
    std::size_t inSource = 0; for (auto& e : fsys::recursive_directory_iterator (base / "Samples")) { (void) e; ++inSource; }
    CHECK (inSource == 0);
    CHECK (m.close());
}
