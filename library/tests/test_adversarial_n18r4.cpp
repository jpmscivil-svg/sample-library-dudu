// N18 independent adversarial review, round 4 (suite ADV18R4), written by a separate reviewing agent against 88ca6ba.
// Scope: the two-step publication (private ".sld-pub-*" name, final no-replace rename, back()), makePrivateDir refuse().
// A test that demonstrates a counterexample FAILS against 88ca6ba; scenarios that held pass (with notes).
// Status on aba7908 (Windows CI follow-up): ADV18R4-1 tests (ForeignEntry / ForeignLink / ChangeBeforeFinalRename) PASS;
// Win_ForeignHandleInPublishedFolder... (ADV18R4-5, Windows only) is predicted to FAIL there - not run on Linux.
#include "T.h"
#include "fs/SafeWriter.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#if defined(__linux__)
 #include <unistd.h>
#endif
#if defined(_WIN32)
 #include <windows.h>
 #include <atomic>
 #include <thread>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary | std::ios::trunc) << bytes; }
std::vector<std::uint8_t> vb (const std::string& s) { return std::vector<std::uint8_t> (s.begin(), s.end()); }
fs::FileIdentity idAt (fs::SafeWriter& w, const std::string& root, const std::string& rel) { fs::FileIdentity i; w.identityOf (root, rel, i); return i; }
std::string listing (const fsys::path& dir)
{
    std::string s; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (dir, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        s += s8 (fsys::relative (it->path(), dir)) + (it->is_directory() ? "/ " : " ");
    return s;
}
std::vector<fsys::path> privateNames (const fsys::path& dir)
{
    std::vector<fsys::path> r; std::error_code ec;
    for (auto& e : fsys::directory_iterator (dir, ec)) if (e.path().filename().string().rfind (".sld-pub-", 0) == 0) r.push_back (e.path());
    return r;
}
fsys::path privateName (const fsys::path& dir) { auto v = privateNames (dir); return v.empty() ? dir / "(no private publication name)" : v.front(); }
struct Env
{
    fsys::path base, data; fs::RootRegistry reg; std::unique_ptr<fs::SafeWriter> w;
    explicit Env (const std::string& tag)
    {
        base = fsys::path (sldt::tempDir (tag)); data = base / "Data";
        fsys::create_directories (data); fsys::create_directories (base / "Samples");
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
    }
};
} // namespace

// ================================================================================================= G6 / G1b
// ADV18R4-1 (G6). A check AFTER the final rename fails (here: a foreign entry was inserted into the verified folder
// between the content check and the final rename) -> back() moves the publication from the EXPORT name directly to
// the staging name; if that is blocked (staging name taken meanwhile) it stays at the export name, holding foreign
// (unverified) content. G6: "if verification fails nothing stays at the export name (moved back or retained under the
// private name)". Same back() on Windows (inserting a file into a folder is not prevented by any held handle).
TEST (ADV18R4, G6_ForeignEntryAfterVerificationStaysAtExportNameWhenMoveBackBlocked)
{
    Env E ("r4-ins");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", vb ("AAAA")).status.ok);
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "publish_verified") return;
        writeFile (privateName (E.data) / "planted.exe", "FOREIGN");          // verification of the folder will fail
        writeFile (E.data / "stage" / "kit", "occupies the staging name");    // the move back will fail
    };
    const auto p = E.w->publishOwned ("data", "stage/kit", "Out", idAt (*E.w, "data", "stage/kit"));
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    sldt::note ("data_after", listing (E.data));
    CHECK (! p.ok);
    CHECK (! fsys::exists (E.data / "Out" / "planted.exe"));                  // fails: foreign content at the export name
    CHECK (! fsys::exists (E.data / "Out"));
}

// ADV18R4-1 (G6), single-file variant (the monolith path): a foreign hard link appears after the content check; the
// post-rename validate() fails (multiple_links), the move back is blocked -> the file stays at the export name with a
// foreign, writable alias. Windows equivalent: CreateHardLink needs no write access/sharing on the held file.
#if defined(__linux__)
TEST (ADV18R4, G6_ForeignLinkAfterVerificationStaysAtExportNameWhenMoveBackBlocked)
{
    Env E ("r4-link");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit.bin", vb ("VERIFIED BYTES")).status.ok);
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "publish_verified") return;
        CHECK (::link (s8 (privateName (E.data)).c_str(), s8 (E.base / "alias.bin").c_str()) == 0);
        writeFile (E.data / "stage" / "kit.bin", "occupies the staging name");
    };
    const auto p = E.w->publishOwned ("data", "stage/kit.bin", "Export.bin", idAt (*E.w, "data", "stage/kit.bin"));
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    sldt::note ("data_after", listing (E.data));
    CHECK (! p.ok);
    CHECK (! fsys::exists (E.data / "Export.bin"));                           // fails: failed verification, export name holds it
}
#endif

// held: the export name is taken between verification and the final rename -> "exists", the publication is moved back
// to the staging name, the foreign object is untouched, no private name is left behind
TEST (ADV18R4, G1b_FinalRenameCollisionMovesBack)
{
    Env E ("r4-coll");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", vb ("AAAA")).status.ok);
    E.w->testHook = [&] (const std::string& at) { if (at == "publish_verified") writeFile (E.data / "Out", "FOREIGN EXPORT"); };
    const auto p = E.w->publishOwned ("data", "stage/kit", "Out", idAt (*E.w, "data", "stage/kit"));
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok); CHECK_EQ (p.error, std::string ("exists"));
    CHECK (p.detail.find ("moved back to stage/kit") != std::string::npos);
    CHECK_EQ (bytesOf (E.data / "Out"), std::string ("FOREIGN EXPORT"));
    CHECK_EQ (bytesOf (E.data / "stage" / "kit" / "a.bin"), std::string ("AAAA"));
    CHECK (privateNames (E.data).empty());
    const auto r = E.w->removeOwnedTree ("data", "stage", d.identity, d.token);
    sldt::note ("cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (r.ok); CHECK_EQ (bytesOf (E.data / "Out"), std::string ("FOREIGN EXPORT"));
}

// held: export name AND staging name taken -> publish_rollback_failed naming the actual (private, nested) location;
// nothing foreign replaced. A later publication into the same folder is not disturbed by the leftover, and the staging
// cleanup neither touches nor claims it (residue only named in the first report - see ADV18R4-3)
TEST (ADV18R4, G1b_BlockedMoveBackReportsPrivateNestedLocation)
{
    Env E ("r4-nested");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", vb ("AAAA")).status.ok);
    CHECK (E.w->createNew ("data", "stage/kit2/b.bin", vb ("BBBB")).status.ok);
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "publish_verified") return;
        writeFile (E.data / "x" / "y" / "Out", "FOREIGN EXPORT");
        writeFile (E.data / "stage" / "kit", "FOREIGN STAGING NAME");
    };
    const auto p = E.w->publishOwned ("data", "stage/kit", "x/y/Out", idAt (*E.w, "data", "stage/kit"));
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    const auto priv = privateName (E.data / "x" / "y");
    CHECK (! p.ok); CHECK_EQ (p.error, std::string ("publish_rollback_failed"));
    CHECK (p.detail.find ("retained at x/y/" + priv.filename().string()) != std::string::npos);
    CHECK_EQ (bytesOf (priv / "a.bin"), std::string ("AAAA"));
    CHECK_EQ (bytesOf (E.data / "x" / "y" / "Out"), std::string ("FOREIGN EXPORT"));
    CHECK_EQ (bytesOf (E.data / "stage" / "kit"), std::string ("FOREIGN STAGING NAME"));
    const auto p2 = E.w->publishOwned ("data", "stage/kit2", "x/y/Out2", idAt (*E.w, "data", "stage/kit2"));
    sldt::note ("second_publish", p2.ok ? "ok" : p2.error + " | " + p2.detail);
    CHECK (p2.ok); CHECK_EQ (bytesOf (E.data / "x" / "y" / "Out2" / "b.bin"), std::string ("BBBB"));
    CHECK_EQ (privateNames (E.data / "x" / "y").size(), (size_t) 1);
    const auto r = E.w->removeOwnedTree ("data", "stage", d.identity, d.token);
    sldt::note ("staging_cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (! r.ok);                                                   // the foreign file at stage/kit is retained, reported
    CHECK_EQ (bytesOf (E.data / "stage" / "kit"), std::string ("FOREIGN STAGING NAME"));
    CHECK_EQ (bytesOf (priv / "a.bin"), std::string ("AAAA"));       // leftover untouched
    sldt::note ("data_after", listing (E.data));
}

// held (and predicted Windows counterexample, ADV18R4-2 - source-only): a plain folder publication succeeds and leaves
// no private name. On Windows the final rename of the FOLDER runs while `held` keeps every file inside it open;
// MS-FSA 2.1.5.14.11 / 2.1.4.2: a directory with open files below it MUST NOT be renamed (STATUS_ACCESS_DENIED).
TEST (ADV18R4, G6_FolderPublicationSucceedsWithoutResidue)
{
    Env E ("r4-plain");
    auto d = E.w->makePrivateDir ("data", ".sld-staging-1");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", ".sld-staging-1/kit/Samples/a.wav", vb ("AAAA")).status.ok);
    CHECK (E.w->createNew ("data", ".sld-staging-1/kit/Kit.dudukit", vb ("{}")).status.ok);
    const auto p = E.w->publishOwned ("data", ".sld-staging-1/kit", "My Kit", idAt (*E.w, "data", ".sld-staging-1/kit"));
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (p.ok);
    CHECK (privateNames (E.data).empty());
    CHECK_EQ (bytesOf (E.data / "My Kit" / "Samples" / "a.wav"), std::string ("AAAA"));
    const auto r = E.w->removeOwnedTree ("data", ".sld-staging-1", d.identity, d.token);
    CHECK (r.ok);
}

#if defined(__linux__)
// ADV18R4-4 (reporting). The first (private) move fails -> the report names the private path, where nothing is; the
// publication is still at the staging name (and the "exists" distinction is gone from this step).
TEST (ADV18R4, Report_FirstMoveFailureNamesANonexistentPath)
{
    Env E ("r4-first");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit.bin", vb ("K")).status.ok);
    fsys::create_directories (E.data / "dst");
    const std::string dst = s8 (E.data / "dst");
    E.w->testHook = [&] (const std::string& at) { if (at == "publish_validated") std::system (("chattr +i '" + dst + "' 2>/dev/null").c_str()); };
    const auto p = E.w->publishOwned ("data", "stage/kit.bin", "dst/Out.bin", idAt (*E.w, "data", "stage/kit.bin"));
    E.w->testHook = nullptr;
    std::system (("chattr -i '" + dst + "' 2>/dev/null").c_str());
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    if (p.ok) { sldt::skip ("immutable flag not honoured here"); return; }
    CHECK_EQ (bytesOf (E.data / "stage" / "kit.bin"), std::string ("K"));
    const bool namesPrivate = p.detail.find (".sld-pub-") != std::string::npos;
    sldt::note ("detail_names_private_path", namesPrivate ? "yes (nothing exists there)" : "no");
    CHECK (privateNames (E.data / "dst").empty());
}

// held: makePrivateDir refuse() after a foreign ".sld-owned" appears in the new folder: marker_failed, the folder is
// NOT removed (not empty), the report says retained, the foreign file is untouched, no temp residue
TEST (ADV18R4, G1_RefuseNeverRemovesForeignContent)
{
    Env E ("r4-refuse");
    E.w->testHook = [&] (const std::string& at) { if (at == "before_publish") writeFile (E.data / "priv" / ".sld-owned", "FOREIGN MARKER"); };
    auto d = E.w->makePrivateDir ("data", "priv");
    E.w->testHook = nullptr;
    sldt::note ("make_private_dir", d.status.ok ? "ok" : d.status.error + " | " + d.status.detail);
    sldt::note ("priv_after", listing (E.data / "priv"));
    CHECK (! d.status.ok); CHECK_EQ (d.status.error, std::string ("marker_failed"));
    CHECK (d.status.detail.find ("retained") != std::string::npos);
    CHECK_EQ (bytesOf (E.data / "priv" / ".sld-owned"), std::string ("FOREIGN MARKER"));
    CHECK_EQ (listing (E.data / "priv"), std::string (".sld-owned "));
}

// held: refuse() with an empty, swapped folder (the new folder replaced by a foreign empty folder of the same name
// before the marker write fails) never removes the foreign folder
TEST (ADV18R4, G1_RefuseDoesNotRemoveASwappedFolder)
{
    Env E ("r4-swap");
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "before_publish") return;
        fsys::rename (E.data / "priv", E.base / "moved-away");   // the app's folder (with the temp marker inside)
        fsys::create_directories (E.data / "priv");               // foreign, empty
        writeFile (E.base / "moved-away" / ".sld-owned", "X");    // make the marker publish fail (exists)
    };
    auto d = E.w->makePrivateDir ("data", "priv");
    E.w->testHook = nullptr;
    sldt::note ("make_private_dir", d.status.ok ? "ok" : d.status.error + " | " + d.status.detail);
    CHECK (! d.status.ok);
    CHECK (fsys::is_directory (E.data / "priv"));                // the foreign folder survives
    CHECK (d.status.detail.find ("retained") != std::string::npos);
}
#endif

// held on the working tree (fix of ADV18R4-1/-2): a same-size in-place change made between the check under the private
// name and the final rename is caught by the post-rename re-hash; with the staging name taken it is moved to a FRESH
// private name (never left at the export name) and the report names that existing location
TEST (ADV18R4, G6_ChangeBeforeFinalRenameNeverStaysAtExportName)
{
    Env E ("r4-post");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", vb ("AAAA")).status.ok);
    CHECK (E.w->createNew ("data", "stage/kit/s/b.bin", vb ("BBBB")).status.ok);
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "publish_verified") return;
        std::fstream f (privateName (E.data) / "s" / "b.bin", std::ios::in | std::ios::out | std::ios::binary); f.seekp (0); f.put ('X');
        writeFile (E.data / "stage" / "kit", "occupies the staging name");
    };
    const auto p = E.w->publishOwned ("data", "stage/kit", "Out", idAt (*E.w, "data", "stage/kit"));
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    sldt::note ("data_after", listing (E.data));
    CHECK (! p.ok);
    CHECK (! fsys::exists (E.data / "Out"));
    const auto priv = privateNames (E.data);
    CHECK_EQ (priv.size(), (size_t) 1);
    if (! priv.empty()) CHECK (p.detail.find ("retained at " + priv.front().filename().string()) != std::string::npos);
}

#if defined(_WIN32)
// ADV18R4-5 (G6, Windows only - NOT run by the reviewer; predicted to FAIL on aba7908; kept as a limitation probe). After the final rename a folder is
// re-hashed file by file WITHOUT held handles. A same-user process opens one file of the freshly visible export folder
// (here: for write, share-all) before its re-hash: the re-hash fails ("busy"), and back() cannot move the folder
// (NTFS refuses to rename a folder with open files below it - both the move to the staging name and to a fresh private
// name), so the failed publication stays at the export name.
TEST (ADV18R4, Win_ForeignHandleInPublishedFolderPinsFailedPublicationAtExportName)
{
    Env E ("r4-winpin");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    std::vector<std::uint8_t> blob ((size_t) 256 << 10, 7);
    char nm[32];
    for (int i = 0; i < 200; ++i) { std::snprintf (nm, sizeof nm, "stage/kit/f%03d.bin", i); CHECK (E.w->createNew ("data", nm, blob).status.ok); }
    const std::wstring target = (E.data / "Out" / "f199.bin").wstring();
    std::atomic<bool> stop { false }; HANDLE foreign = INVALID_HANDLE_VALUE;
    std::thread t ([&]
    {
        while (! stop.load())
        {
            HANDLE x = CreateFileW (target.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (x != INVALID_HANDLE_VALUE) { foreign = x; return; }
        }
    });
    const auto p = E.w->publishOwned ("data", "stage/kit", "Out", idAt (*E.w, "data", "stage/kit"));
    stop = true; t.join();
    const bool atExport = fsys::exists (E.data / "Out");
    if (foreign != INVALID_HANDLE_VALUE) CloseHandle (foreign);
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    sldt::note ("foreign_handle_opened", foreign != INVALID_HANDLE_VALUE ? "yes" : "no (race lost)");
    if (foreign == INVALID_HANDLE_VALUE) { sldt::skip ("the foreign open did not land in the window"); return; }
    // N18 triage (developer): accepted, documented Windows limitation for FOLDER publications (NTFS cannot rename a
    // folder with open files below it, so neither holding the files nor moving the folder back is possible while a
    // foreign process keeps one open). Pass criterion: it is never silent - the publication fails and, if it is left
    // at the export name, the report says it is NOT a valid export.
    sldt::note ("windows_folder_limitation", atExport ? "failed publication left at the export name (reported)" : "moved away");
    if (atExport) { CHECK (! p.ok); CHECK (p.detail.find ("NOT a valid export") != std::string::npos); }
}
#endif
