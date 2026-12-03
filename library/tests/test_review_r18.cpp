// Adversarial review R18 (of 920a0cd): each test asserts the REQUIRED behaviour; a failure = defect. Synthetic data only.
#include "ScanFixtures.h"
#include "fs/SafeWriter.h"
#include "worker/WorkerHost.h"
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
std::string childSummary18 (const fsys::path& log)
{
    std::string summary; std::ifstream f (log); std::string line;
    while (std::getline (f, line))
        if (line.find ("SUMMARY:") != std::string::npos || line.find ("ERROR: AddressSanitizer") != std::string::npos
            || line.find ("WARNING: ThreadSanitizer") != std::string::npos || line.find ("R18-CHILD:") != std::string::npos) summary += line + " | ";
    return summary;
}
} // namespace

// R18-01: 920a0cd synchronises every RootRegistry call, but find() and locate() still hand out POINTERS into roots_ and
// the lock is released when they return. The header says those pointers "are for the thread that changes roots (the UI
// thread)" - but the product's own background code uses them: the audition prefetcher / feeder thread calls
// WorkerPool::lease("audition") (Auditioner::fetch), which, whenever it spawns a worker, calls
// SafeWriter::makePrivateDir("data", ...) -> writableRootP -> reg.find("data") and then uses root->path / root->identity
// across several further registry calls (revalidate, isProtected per component, createNew of the .sld-owned marker),
// i.e. after the lock was released and re-taken many times. Root changes run on the UI thread (Add source / Set assets /
// Add export are only disabled during a SCAN, not while auditioning): reg_.add() push_back reallocates roots_ and frees
// the buffer the background thread's Root* points into -> heap-use-after-free (and a plain data race on remove()).
// Required: background registry users never hold a pointer into registry storage across an unlock (or roots_ storage is
// stable / reference-counted). The child process runs the product path (WorkerPool::lease("audition") with the writer,
// retired each time so the next lease spawns again) while the main thread adds source folders, as the UI thread does.
#ifndef _WIN32
namespace
{
int (*prevR18Child) (int, char**) = nullptr;
int r18Child (int argc, char** argv)
{
    if (argc >= 4 && std::string (argv[2]) == "r18-lease-vs-add")
    {
        const fsys::path base (argv[3]);
        const int N = 1100;
        for (int i = 0; i < N; ++i) fsys::create_directories (base / "Src" / std::to_string (i));
        fsys::create_directories (base / "Data");
        fs::RootRegistry reg;
        if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok) return 2;
        fs::SafeWriter w (reg);
        worker::WorkerPool pool (SLD_TEST_WORKER_EXE, &w, "data");
        std::atomic<bool> stop { false };
        std::atomic<int> leases { 0 };
        std::thread prefetcher ([&]
        {   // as Auditioner::fetch on its own thread: a lease that spawns a worker (scratch made by the SafeWriter)
            while (! stop.load())
            {
                std::string err;
                auto l = pool.lease ("audition", err, 0);
                if (l) { ++leases; l.retire(); }                               // the next lease spawns again
            }
        });
        for (int i = 0; i < N; ++i)                                             // the UI thread adds folders
        {
            (void) reg.add ("s" + std::to_string (i), s8 (base / "Src" / std::to_string (i)), fs::RootKind::Source);
            if (i % 64 == 0) std::this_thread::sleep_for (std::chrono::milliseconds (1));
        }
        stop.store (true);
        prefetcher.join();
        std::fprintf (stderr, "R18-CHILD: leases=%d\n", leases.load());
        return 0;
    }
    return prevR18Child ? prevR18Child (argc, argv) : 64;
}
struct InstallR18Child { InstallR18Child() { prevR18Child = sldt::childEntry; sldt::childEntry = &r18Child; } } installR18Child;
} // namespace
#endif

TEST (ReviewR18, BackgroundWorkerSpawnUsesARootPointerFreedByAConcurrentRootChange)
{
#ifndef _WIN32
    const auto base = fsys::path (sldt::tempDir ("r18-a"));
    const auto log = base / "child-stderr.txt";
    const std::string cmd = "\"" + sldt::selfExe + "\" --child r18-lease-vs-add \"" + s8 (base) + "\" 2> \"" + s8 (log) + "\"";
    const int rc = std::system (cmd.c_str());
    const auto summary = childSummary18 (log);
    sldt::note ("child_exit", std::to_string (rc));
    sldt::note ("child_sanitizer", summary.empty() ? std::string ("(none)") : summary);
    CHECK (rc == 0);
    CHECK (summary.find ("AddressSanitizer") == std::string::npos && summary.find ("ThreadSanitizer") == std::string::npos);
    std::error_code ec; fsys::remove_all (base / "Src", ec);
#else
    sldt::skip ("POSIX child fixture");
#endif
}
