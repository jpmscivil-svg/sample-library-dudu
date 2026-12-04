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
    // file -> { allowed sites, what they touch }
    // counts are CALLS (B3-12), with the pattern widened by review B3-12; every new site below was reviewed
    const std::map<std::string, std::pair<int, const char*>> allowed {
        { "app/AppModel.cpp",       { 23, "the DATA root only (existence/emptiness checks at open; backups/ listing, dates and reading); path helpers; the fsys alias" } },
        { "app/Diagnose.cpp",       { 28, "the DATA root and an owner-chosen restore TARGET (never a source); data-file headers; path helpers; the fsys alias" } },
        { "app/Main.cpp",           {  6, "console handles (freopen_s of stdout/stderr for --diagnose/--selftest on Windows); TextEditor::setReadOnly (UI, not a file)" } },
        { "src/kit/Draft.cpp",      {  1, "Draft::remove - a user-data row delete (SQL), not a file call" } },
        { "src/kit/Export.cpp",     {  7, "own scratch/exported files (hashOwnFile/fileProducer), STAGED export files; path joining; sources via beneathProducer; the fsys alias" } },
        { "src/store/Db.cpp",       { 40, "the library's own SQLite files and WAL/intent sidecars in the DATA root (link/reparse checks; WriteFile on the intent sidecar handle); path helpers" } },
        { "src/store/Stores.cpp",   {  2, "UserData/Index open (SQLite files in the DATA root)" } },
        { "src/worker/Ipc.cpp",     {  1, "WriteFile on the worker PIPE handle (Windows), not a file" } },
        { "src/worker/WorkerHost.cpp", { 2, "/proc (Linux worker memory accounting)" } },
        { "src/worker/WorkerMain.cpp", { 7, "test-only write probe (scratch dir) and /dev/null; WriteFile on the reply PIPE (Windows); sources via openReadBeneath" } } };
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
                if (const int n = sldt::fileCallCount (line)) found[rel] += n;   // B3-12: calls, not lines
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
