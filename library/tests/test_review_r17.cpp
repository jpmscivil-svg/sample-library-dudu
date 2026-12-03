// Adversarial review R17 (of 27996e0): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "fs/SafeWriter.h"
#include "AppModel.h"
#include <atomic>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#include <cstdio>
#endif

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string states17 (app::AppModel& m) { std::string s; for (auto& r : m.roots()) s += r.kind + "=" + r.state + "; "; return s; }
// a directory link at `at` pointing to `target` (Windows: a directory symlink needs a privilege - skipped when it cannot
// be made; an owner would make a junction, which add() reports the same way)
bool makeDirLink17 (const fsys::path& target, const fsys::path& at)
{
    std::error_code ec; fsys::create_directory_symlink (target, at, ec);
    return ! ec;
}
size_t entries17 (const fsys::path& p) { std::error_code ec; if (! fsys::is_directory (p, ec)) return 0; size_t n = 0; for (auto it = fsys::recursive_directory_iterator (p, ec); it != fsys::recursive_directory_iterator(); it.increment (ec)) ++n; return n; }
// "moved to another drive": a copy (new identity) and the original removed
void moveAsCopy17 (const fsys::path& from, const fsys::path& to)
{
    fsys::create_directories (to.parent_path());
    fsys::copy (from, to, fsys::copy_options::recursive);
    fsys::remove_all (from);
}
} // namespace

// R17-A: R16-03's fix (seenTargets_) remembers a moved library only once a followLink entry has RESOLVED to it at some
// check. When the link left behind is dangling at start (the drive with the moved library is not connected yet) and the
// owner connects the drive and then tidies up the leftover link before the app makes any check (no write happens while
// the app is idle), the app never resolves the target: the saved identity is the deleted original, the path text is
// the old path, and seenTargets_ is empty. An export folder inside the moved library (at its real path) is registered
// and written. The app KNEW at start that the old path was a link (it registered "replaced by a link"), and the link's
// target text was readable then (readlink / the junction's reparse data) - so this is not the disclosed "moved with no
// link left behind" case. Two variants: the link at the source's own path, and one level up (R16-B's shape).
TEST (ReviewR17, MovedLibraryIsWrittenWhenADanglingLeftoverLinkIsRemovedBeforeAnyCheck)
{
    const auto base = fsys::path (sldt::tempDir ("r17-a"));
    for (int variant = 0; variant < 2; ++variant)
    {
        const auto w = base / ("v" + std::to_string (variant));
        // variant 0: source = w/Lib, link at w/Lib. variant 1: source = w/Music/Lib, link at w/Music (one level up)
        const fsys::path moved = variant == 0 ? w / "Lib" : w / "Music";
        const fsys::path lib = variant == 0 ? w / "Lib" : w / "Music" / "Lib";
        for (int i = 0; i < 10; ++i) writeFile (lib / "kit" / ("s" + std::to_string (i) + ".wav"), "RIFF....data" + std::to_string (i));
        fsys::create_directories (lib / "Out");                                  // made BEFORE the move (no inode reuse on Linux)
        {
            app::AppModel m; std::string err;
            CHECK (m.open (s8 (w / "Data"), SLD_TEST_WORKER_EXE, err));
            CHECK (m.addSource (s8 (lib)).ok);
        }
        const auto newMoved = w / "NewDrive" / moved.filename();
        moveAsCopy17 (moved, newMoved);                                         // moved to another drive ...
        if (! makeDirLink17 (newMoved, moved)) { sldt::skip ("no directory link"); return; }   // ... junction left behind
        fsys::rename (w / "NewDrive", w / "NewDrive-unplugged");                // drive not connected at start: link dangling
        app::AppModel m; std::string err;
        const bool opened = m.open (s8 (w / "Data"), SLD_TEST_WORKER_EXE, err);
        const std::string tag = "v" + std::to_string (variant) + (variant == 0 ? "_link_at_source" : "_link_one_level_up");
        sldt::note (tag + "_start", opened ? "ok | " + states17 (m) : err);
        CHECK (opened);
        if (! opened) continue;
        fsys::rename (w / "NewDrive-unplugged", w / "NewDrive");                // the owner connects the drive ...
        fsys::remove (moved);                                                   // ... and deletes the leftover link (app idle)
        const auto movedLib = variant == 0 ? newMoved : newMoved / "Lib";
        const auto before = entries17 (movedLib);
        const auto fp = sourceFingerprint (movedLib);
        const auto e = m.addExport (s8 (movedLib / "Out"));
        sldt::note (tag + "_export_inside_moved_library", e.ok ? std::string ("ok (registered)") : e.error + " " + e.detail);
        if (e.ok)
        {
            std::string id; for (auto& r : m.roots()) if (r.kind == "export" && r.state == "ok") id = r.id;
            const auto wr = m.writer().createNew (id, "kit.dudukitz", std::vector<std::uint8_t> (16, 7));
            sldt::note (tag + "_write_into_export", wr.status.ok ? std::string ("written inside the moved library") : wr.status.error);
        }
        CHECK (! e.ok);
        CHECK (entries17 (movedLib) == before);
        CHECK (sourceFingerprint (movedLib) == fp);
    }
}

// R17-B: R16-03 made RootRegistry::isProtected / writableClearOfOffline / revalidate MUTATE shared state
// (mutable seenTargets_, push_back from const methods) without any synchronisation. Before 27996e0 these const calls were
// read-only and could run on several threads at once - and the product does exactly that: the scan thread spawns
// workers (WorkerPool -> SafeWriter::makePrivateDir -> revalidate + isProtected per component) while the UI thread may
// run "Back up user data" (SafeWriter::createNew in the data root; the button stays enabled during a scan - only the
// root buttons are disabled), and the pool's own mutex does not cover the UI thread's writer. As soon as a followLink
// entry resolves to a new identity (e.g. the drive with a moved library is connected during a scan), concurrent
// push_back / find / copy on one std::vector is a data race (undefined behaviour: lost entries = lost protection
// memory, or heap corruption / a crash of the UI process). Required: concurrent use of the registry's const API is
// race-free. Under AddressSanitizer this shows as a heap-use-after-free / double free; the functional check below also
// asserts that every link target the registry resolved is still protected afterwards (R16-03's own promise).
#ifndef _WIN32
namespace
{
// the race runs in a child process (re-exec of this test binary), so that an AddressSanitizer abort fails this test
// only and does not end the whole suite. No test framework calls in the child.
int (*prevR17Child) (int, char**) = nullptr;
int r17Child (int argc, char** argv)
{
    if (argc >= 4 && std::string (argv[2]) == "r17-race")
    {
        const fsys::path base (argv[3]);
        const int N = 20000;
        for (int i = 0; i < N; ++i) fsys::create_directories (base / "T" / std::to_string (i));
        fs::RootRegistry reg;
        if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) return 2;
        const auto link = base / "Lib";
        if (::symlink ((base / "T" / "0").c_str(), link.c_str()) != 0) return 3;
        if (! reg.addOfflineLink ("src-follow", s8 (link), fs::RootKind::Source).ok) return 4;   // as registerSavedRoots does
        std::atomic<bool> stop { false };
        std::thread repoint ([&]
        {   // the leftover link is re-pointed (stands in for any sequence of new resolutions during a session)
            for (int i = 1; i < N; ++i)
            {
                const auto tmp = base / ("Lib.tmp" + std::to_string (i));
                if (::symlink ((base / "T" / std::to_string (i)).c_str(), tmp.c_str()) != 0) break;
                if (std::rename (tmp.c_str(), link.c_str()) != 0) break;
            }
            stop.store (true);
        });
        // const calls only, as SafeWriter makes them from the scan thread (worker scratch) and the UI thread (backup)
        auto hammer = [&] { const fs::FileIdentity x { 1, 2, 3 }; while (! stop.load()) (void) reg.isProtected (x); };
        std::thread a (hammer), b (hammer), c (hammer);
        std::thread v ([&] { while (! stop.load()) (void) reg.revalidate(); });
        repoint.join(); a.join(); b.join(); c.join(); v.join();
        return 0;
    }
    return prevR17Child ? prevR17Child (argc, argv) : 64;
}
struct InstallR17Child { InstallR17Child() { prevR17Child = sldt::childEntry; sldt::childEntry = &r17Child; } } installR17Child;
} // namespace
#endif

// R17-B: R16-03 made RootRegistry::isProtected / writableClearOfOffline / revalidate MUTATE shared state (mutable
// seenTargets_: push_back from const methods) with no synchronisation. Before 27996e0 these const calls were read-only and
// safe to make from several threads - and the product does make them from several threads: the scan thread spawns
// workers (WorkerPool::lease -> SafeWriter::makePrivateDir -> revalidate + isProtected per component; the pool's mutex
// covers only pool callers) while the UI thread may run "Back up user data" (SafeWriter::createNew in the data root - the
// backup button stays enabled during a scan; only the root buttons are disabled). As soon as a followLink entry resolves
// to a new identity during such overlap (e.g. the drive with a moved library is connected during a scan), push_back /
// find / copy race on one std::vector: undefined behaviour - heap corruption or a crash of the UI process, or a lost
// entry (= lost R16-03 protection memory). Required: concurrent use of the registry's const API is race-free.
// The child process runs 3 threads calling isProtected and 1 calling revalidate while the link is re-pointed; under
// AddressSanitizer the child aborts with heap-use-after-free (exit code != 0). (Without a sanitizer the race may go
// unnoticed in a given run; it is still a race.)
TEST (ReviewR17, ConcurrentWritersRaceOnTheSessionSetOfResolvedLinkTargets)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r17-b"));
    fsys::create_directories (base / "Data");
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r17-race \"" + s8 (base) + "\" 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    std::string summary; { std::ifstream f (log); std::string line; while (std::getline (f, line)) if (line.find ("SUMMARY:") != std::string::npos || line.find ("ERROR: AddressSanitizer") != std::string::npos) summary += line + " | "; }
    sldt::note ("child_exit", std::to_string (rc));
    sldt::note ("child_sanitizer", summary.empty() ? std::string ("(none)") : summary);
    CHECK (rc == 0);
    std::error_code ec; fsys::remove_all (base / "T", ec);
#else
    sldt::skip ("POSIX symlink fixture");
#endif
}

// ---- author test (N20 R17 reviewer concern b; not part of the reviewer's file as delivered) ------------------------
// Root CHANGES (add / remove / addOffline - the UI thread) concurrent with the checks background threads make
// (revalidate / isProtected / locate / find - worker spawns by the scan or the audition prefetcher). Before the
// registry's lock (N20 R17), add() could reallocate roots_ under a concurrent revalidate(). Run in a child process
// (as the reviewer's race test) so that a sanitizer abort fails this test only.
#ifndef _WIN32
namespace
{
int (*prevAuthorR17Child) (int, char**) = nullptr;
int authorR17Child (int argc, char** argv)
{
    if (argc >= 4 && std::string (argv[2]) == "r17-author-mutate")
    {
        const fsys::path base (argv[3]);
        for (int i = 0; i < 64; ++i) fsys::create_directories (base / "Src" / std::to_string (i));
        fsys::create_directories (base / "Data");
        writeFile (base / "Src" / "0" / "a.wav", "RIFF....");
        fs::RootRegistry reg;
        if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) return 2;
        std::atomic<bool> stop { false };
        std::thread changer ([&]
        {
            for (int round = 0; round < 40; ++round)
            {
                for (int i = 0; i < 64; ++i) (void) reg.add ("s" + std::to_string (i), s8 (base / "Src" / std::to_string (i)), fs::RootKind::Source);
                (void) reg.addOffline ("off" + std::to_string (round), s8 (base / "Gone" / std::to_string (round)), fs::RootKind::Source, fs::FileIdentity { 9, 9, (std::uint64_t) round });
                for (int i = 0; i < 64; ++i) reg.remove ("s" + std::to_string (i));
            }
            stop.store (true);
        });
        auto checks = [&]
        {
            const fs::FileIdentity x { 1, 2, 3 };
            while (! stop.load()) { (void) reg.isProtected (x); (void) reg.revalidate(); (void) reg.locate (s8 (base / "Src" / "0" / "a.wav")); (void) reg.find ("data"); }
        };
        std::thread a (checks), b (checks);
        changer.join(); a.join(); b.join();
        return 0;
    }
    return prevAuthorR17Child ? prevAuthorR17Child (argc, argv) : 64;
}
struct InstallAuthorR17Child { InstallAuthorR17Child() { prevAuthorR17Child = sldt::childEntry; sldt::childEntry = &authorR17Child; } } installAuthorR17Child;
} // namespace
#endif

TEST (ReviewR17, AuthorRootChangesConcurrentWithBackgroundChecksAreRaceFree)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r17-author"));
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r17-author-mutate \"" + s8 (base) + "\" 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    std::string summary; { std::ifstream f (log); std::string line; while (std::getline (f, line)) if (line.find ("SUMMARY:") != std::string::npos || line.find ("ERROR: AddressSanitizer") != std::string::npos) summary += line + " | "; }
    sldt::note ("child_exit", std::to_string (rc));
    sldt::note ("child_sanitizer", summary.empty() ? std::string ("(none)") : summary);
    CHECK (rc == 0);
#else
    sldt::skip ("POSIX child fixture");
#endif
}
