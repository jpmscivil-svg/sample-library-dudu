// Review B4 (focused corrective review of the B3 resolution, on 5209913): counterexamples that FAIL on the reviewed
// code. Non-JUCE part. Each test names the finding (B4-NN) and the B3 item whose mechanism it attacks.
#include "T.h"
#include "LintPattern.h"
#include "AppModel.h"
#include <filesystem>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;
namespace { std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); } }

// ------------------------------------------------------------------------------------------------ B4-03 (B3-12, G1)
// The widened ratchet pattern needs "::" before most POSIX/C calls (::open, ::remove, ::mkdir, ::rmdir, ::link,
// ::symlink, ::creat, ::truncate, ::chmod), matches only the W/Ex spellings of Win32 calls, and catches std::filesystem
// aliases only through a list of member names. An ordinary unqualified C call - `remove (p)`, `open (p, O_CREAT ...)` -
// or an A-suffixed / CRT wide Win32 call still adds a write/delete/rename the exact per-file counts never see.
TEST (ReviewB4, B4_03_TheRatchetStillMissesUnqualifiedAndAnsiWriteCalls)
{
    const std::vector<std::string> writes {
        // C / POSIX, unqualified (the usual spelling in C++ with <cstdio> / <unistd.h> / <fcntl.h>)
        "remove (p.c_str());", "open (p, O_WRONLY | O_CREAT | O_TRUNC, 0644);", "mkdir (p, 0755);", "rmdir (p);", "creat (p, 0644);",
        "symlink (a, b);", "link (a, b);", "truncate (p, 0);", "chmod (p, 0644);",
        // CRT wide / Win32 ANSI and newer spellings
        "_wremove (p);", "_wrename (a, b);", "_wunlink (p);", "_wmkdir (p);", "DeleteFileA (p);", "MoveFileA (a, b);", "CopyFileA (a, b, FALSE);",
        "CopyFile2 (a, b, nullptr);", "CreateDirectoryA (p, nullptr);", "RemoveDirectoryA (p);", "SHFileOperationW (&op);",
        // std::filesystem through an alias (the alias line is counted once; these uses are not)
        "stdfs::copy (a, b, stdfs::copy_options::overwrite_existing);", "stdfs::copy_symlink (a, b);",
        // JUCE writers / attribute changes not in the list
        "f.appendData (d, n);", "f.replaceFileIn (g);", "f.setExecutePermission (true);", "f.setCreationTime (t);", "p->create();",
        "juce::ZipFile (z).uncompressTo (dir);",
        // SQLite writes a file named in SQL
        "db.exec (\"VACUUM INTO '\" + path + \"'\");", "db.exec (\"ATTACH DATABASE '\" + path + \"' AS x\");" };
    std::string missed; int nMissed = 0;
    for (auto& w : writes) if (sldt::fileCallCount (w) == 0) { ++nMissed; missed += (missed.empty() ? "" : " | ") + w; }
    sldt::note ("missed", std::to_string (nMissed) + " of " + std::to_string (writes.size()) + ": " + missed);
    CHECK (nMissed == 0);                                                     // FAILS
}

// ------------------------------------------------------------------------------------------------ check (B3-11, passes)
// an index written by the v13 schema (JSON descriptor rows) opens: migration 14 drops the JSON rows (a cache) and
// creates the WITHOUT ROWID BLOB table; nothing else of the index is touched
TEST (ReviewB4Measure, AV13IndexMigratesToV14)
{
    const fsys::path base (sldt::tempDir ("b4-m2"));
    fsys::create_directories (base / "Samples");
    std::string err;
    {
        app::AppModel m;
        CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        auto& db = m.index().db();
        CHECK (db.exec ("DROP TABLE audio_descriptors; CREATE TABLE audio_descriptors (pcm_id TEXT NOT NULL, descriptor_version INTEGER NOT NULL,"
                        " json TEXT NOT NULL, PRIMARY KEY (pcm_id, descriptor_version)); INSERT INTO audio_descriptors VALUES ('ab', 1, '{}');"
                        " INSERT INTO files (root_id, rel_path, generation, state) VALUES ('r', 'x.wav', 1, 'present'); PRAGMA user_version=13;").ok);
        CHECK (m.close());
    }
    app::AppModel m;
    CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    auto& db = m.index().db();
    sldt::note ("user_version", std::to_string (db.scalarInt ("PRAGMA user_version").value_or (-1)));
    CHECK (db.scalarInt ("PRAGMA user_version").value_or (-1) == 14);
    CHECK (db.scalarInt ("SELECT count(*) FROM audio_descriptors").value_or (-1) == 0);
    CHECK (db.scalarInt ("SELECT count(*) FROM pragma_table_info ('audio_descriptors') WHERE name = 'vec'").value_or (0) == 1);
    CHECK (db.scalarInt ("SELECT count(*) FROM files WHERE rel_path = 'x.wav'").value_or (0) == 1);
    CHECK (m.close());
}
