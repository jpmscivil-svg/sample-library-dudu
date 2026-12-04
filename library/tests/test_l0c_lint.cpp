// L0c (design D2 4.6, review B1-14) CODE RULE: every open of a source-root file goes through the reviewed primitives
// (fs::openReadBeneath, fs::listBeneath, plat::statNoFollow). No other file-system call may take a source path. This is a
// RATCHET over the product sources: each direct file-system call site is listed below with the root it touches; a new
// site (or one more in a listed file) fails this test until it is reviewed and listed. The primitives themselves
// (src/fs/SafeWriter.cpp, src/util/Platform.cpp) are the reviewed implementation and are not counted.
#include "T.h"
#include "LintPattern.h"
#include <algorithm>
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
    // counts are CALLS (B3-12), with the pattern widened by reviews B3-12 and B4-03; every site below was reviewed.
    // "name only" entries are member functions / declarations / text that share a C function's name (no file call).
    const std::map<std::string, std::pair<int, const char*>> allowed {
        { "app/AppModel.cpp",       { 24, "the DATA root only (existence/emptiness checks at open; backups/ listing, dates and reading); path helpers; the fsys alias; 'link (' in a message (name only)" } },
        { "app/AppModel.h",         {  2, "AppModel::open declaration and a comment (name only)" } },
        { "app/Diagnose.cpp",       { 31, "the DATA root and an owner-chosen restore TARGET (never a source); data-file headers; path helpers; the fsys alias; 'link (' in messages (name only)" } },
        { "app/Main.cpp",           {  9, "console handles (freopen_s of stdout/stderr for --diagnose/--selftest on Windows); TextEditor::setReadOnly and KitView::open (UI, name only)" } },
        { "src/fs/SafeWriter.h",    {  1, "SafeWriter's own API declaration (the reviewed primitive)" } },
        { "src/kit/Draft.cpp",      {  1, "Draft::remove - a user-data row delete (SQL), not a file call" } },
        { "src/kit/Draft.h",        {  1, "Draft::remove declaration (name only)" } },
        { "src/kit/Export.cpp",     {  7, "own scratch/exported files (hashOwnFile/fileProducer), STAGED export files; path joining; sources via beneathProducer; the fsys alias" } },
        { "src/scan/Follow.cpp",    {  4, "Follow's remove(db, loc) - a user-data row helper (SQL), not a file call" } },
        { "src/store/Db.cpp",       { 41, "the library's own SQLite files and WAL/intent sidecars in the DATA root (link/reparse checks; WriteFile on the intent sidecar handle); path helpers" } },
        { "src/store/Db.h",         {  1, "Db::open declaration (DATA root only)" } },
        { "src/store/Stores.cpp",   {  2, "UserData/Index open (SQLite files in the DATA root)" } },
        { "src/store/Stores.h",     {  2, "UserData/Index open declarations (DATA root only)" } },
        { "src/worker/Ipc.cpp",     {  1, "WriteFile on the worker PIPE handle (Windows), not a file" } },
        { "src/worker/WorkerHost.cpp", { 2, "/proc (Linux worker memory accounting)" } },
        { "src/worker/WorkerHost.h",   { 1, "a comment ('kill + remove') - name only" } },
        { "src/worker/WorkerMain.cpp", { 8, "test-only write probe (scratch dir) and /dev/null; WriteFile on the reply PIPE (Windows); the request open() (name only); sources via openReadBeneath" } } };
    std::map<std::string, int> found;
    for (const char* dir : { "app", "src" })
        for (auto& e : fsys::recursive_directory_iterator (lib / dir))
        {
            const auto ext = e.path().extension();
            static const char* exts[] = { ".cpp", ".h", ".c", ".cc", ".cxx", ".hpp", ".hh", ".inl", ".mm" };   // B4-03: every C/C++ source kind
            if (std::none_of (std::begin (exts), std::end (exts), [&] (const char* x) { return ext == x; })) continue;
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
