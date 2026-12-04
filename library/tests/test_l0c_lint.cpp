// L0c (design D2 4.6, review B1-14) CODE RULE: every open of a source-root file goes through the reviewed primitives
// (fs::openReadBeneath, fs::listBeneath, plat::statNoFollow). No other file-system call may take a source path. This is a
// RATCHET over the product sources: each direct file-system call site is listed below with the root it touches; a new
// site (or one more in a listed file) fails this test until it is reviewed and listed. The primitives themselves
// (src/fs/SafeWriter.cpp, src/util/Platform.cpp) are the reviewed implementation and are not counted.
#include "T.h"
#include "LintPattern.h"
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <string>

namespace fsys = std::filesystem;

TEST (L0cLint, SourceFilesAreOpenedOnlyThroughTheReviewedPrimitives)
{
    const auto lib = fsys::path (__FILE__).parent_path().parent_path();
    const auto& call = sldt::fileCallPattern();            // widened after review B2-14
    // file -> { allowed sites, what they touch }
    const std::map<std::string, std::pair<int, const char*>> allowed {
        { "app/AppModel.cpp",       { 15, "the DATA root only (existence/emptiness checks at open; backups/ listing and reading); path helpers" } },
        { "app/Diagnose.cpp",       { 23, "the DATA root and an owner-chosen restore TARGET (never a source); data-file headers; path helpers" } },
        { "app/Main.cpp",           {  2, "console handles (freopen_s of stdout/stderr for --diagnose/--selftest on Windows)" } },
        { "src/kit/Export.cpp",     {  6, "own scratch/exported files (hashOwnFile/fileProducer), STAGED export files; path joining; sources via beneathProducer" } },
        { "src/store/Db.cpp",       { 36, "the library's own SQLite files and WAL/intent sidecars in the DATA root (link/reparse checks); path helpers" } },
        { "src/store/Stores.cpp",   {  2, "UserData/Index open (SQLite files in the DATA root)" } },
        { "src/worker/WorkerHost.cpp", { 2, "/proc (Linux worker memory accounting)" } },
        { "src/worker/WorkerMain.cpp", { 4, "test-only write probe (scratch dir) and /dev/null; sources via openReadBeneath" } } };
    std::map<std::string, int> found;
    for (const char* dir : { "app", "src" })
        for (auto& e : fsys::recursive_directory_iterator (lib / dir))
        {
            const auto ext = e.path().extension();
            if (ext != ".cpp" && ext != ".h") continue;
            const auto rel = fsys::relative (e.path(), lib).generic_string();
            if (rel == "src/fs/SafeWriter.cpp" || rel == "src/util/Platform.cpp") continue;   // the reviewed primitives
            std::ifstream in (e.path()); std::string line;
            while (std::getline (in, line))
            {
                auto s = line.find_first_not_of (" \t");
                if (s != std::string::npos && line.compare (s, 2, "//") == 0) continue;
                if (std::regex_search (line, call)) ++found[rel];
            }
        }
    CHECK (! found.empty());                                                  // the scan itself works
    for (auto& [file, n] : found)
    {
        const auto it = allowed.find (file);
        sldt::note (file, std::to_string (n));
        if (it == allowed.end()) { sldt::note ("UNREVIEWED", file); CHECK (false); continue; }
        if (n != it->second.first) sldt::note ("count_changed", file + ": " + std::to_string (n) + " (listed " + std::to_string (it->second.first) + ")");
        CHECK (n == it->second.first);                      // B2-14: exact - a removed site cannot be swapped for a new one
    }
}
