// N20: a long-lived scan worker's memory must not grow with the number of files it has identified (a 1M-file scan would
// otherwise reach the 512 MB limit and a valid file would be quarantined as "rss_over_limit").
#include "T.h"
#include "Corpus.h"
#include "scan/WorkerIdentifier.h"
#include "util/Platform.h"
#ifndef _WIN32
 #include <unistd.h>
#endif
#include <filesystem>
#include <fstream>
#include <thread>

namespace fsys = std::filesystem;
using namespace sld;
namespace { std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); } }

TEST (WorkerMemory, IdentifyingManyFilesDoesNotGrowTheWorker)
{
#ifdef _WIN32
    sldt::skip ("resident-set sampling is POSIX here; Windows is bounded by the job limit and reported by the bench");
#else
    const auto base = fsys::path (sldt::tempDir ("wmem"));
    fsys::create_directories (base / "Data"); fsys::create_directories (base / "Src");
    sldc::Spec sp; sp.files = 800; sp.seed = 3; sldc::Manifest m; std::string e;
    CHECK (sldc::synthetic (s8 (base / "Src"), sp, m, e));
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
    fs::SafeWriter w (reg);
    worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data");
    scan::WorkerIdentifier id (pool);
    const auto* root = reg.find ("src");
    std::vector<std::string> rels; for (auto& x : m.entries) if (x.kind != "other") rels.push_back (x.rel);
    auto rssOfScanWorker = [&]
    {
        std::string err; auto l = pool.lease ("scan", err, 5000); if (! l) return (std::uint64_t) 0;
        std::ifstream f ("/proc/" + std::to_string (l.get()->pid()) + "/statm"); std::uint64_t pages = 0, res = 0; f >> pages >> res;
        return res * (std::uint64_t) sysconf (_SC_PAGESIZE);
    };
    std::vector<std::uint64_t> rss;
    for (int round = 0; round < 6; ++round)
    {
        for (auto& rel : rels)
        {
            const auto st = plat::statNoFollow (s8 (base / "Src" / fsys::path (std::u8string (rel.begin(), rel.end()))));
            fs::DirEntry de; de.kind = fs::DirEntry::File; de.id = fs::FileIdentity { st.volume, st.idHigh, st.idLow }; de.size = st.size; de.mtimeNs = st.mtimeNs;
            scan::IdentifyRequest q { "src", root->path, rel, root->identity, de };
            id.identify (q);
        }
        rss.push_back (rssOfScanWorker());
        sldt::note ("rss_mb_after_round_" + std::to_string (round), std::to_string ((double) rss.back() / 1048576.0));
    }
    CHECK (rss.size() == 6 && rss[5] < rss[1] + (16ull << 20));            // flat after warm-up (allowing 16 MB of noise)
#endif
}

TEST (WorkerMemory, LargeFilePeakPerIdentification)
{
#ifdef _WIN32
    sldt::skip ("POSIX measurement");
#else
    const auto base = fsys::path (sldt::tempDir ("wmem-big"));
    fsys::create_directories (base / "Data"); fsys::create_directories (base / "Src");
    sldc::Spec sp; sp.files = 12; sp.seed = 31; sp.minFrames = 200000; sp.maxFrames = 600000; sp.byteCopies = sp.renamedCopies = sp.crossContainer = sp.nearNeighbours = 0;
    sldc::Manifest m; std::string e; CHECK (sldc::synthetic (s8 (base / "Src"), sp, m, e));
    fs::RootRegistry reg; CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok); CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
    fs::SafeWriter w (reg); worker::WorkerPool pool (SLD_PRODUCT_EXE, &w, "data"); scan::WorkerIdentifier id (pool);
    const auto* root = reg.find ("src");
    auto hwm = [&] { std::string err; auto l = pool.lease ("scan", err, 5000); std::ifstream f ("/proc/" + std::to_string (l.get()->pid()) + "/status"); std::string line;
                     while (std::getline (f, line)) if (line.rfind ("VmHWM:", 0) == 0) return line; return std::string ("?"); };
    for (auto& x : m.entries)
    {
        if (x.kind == "other") continue;
        const auto st = plat::statNoFollow (s8 (base / "Src" / fsys::path (std::u8string (x.rel.begin(), x.rel.end()))));
        fs::DirEntry de; de.kind = fs::DirEntry::File; de.id = fs::FileIdentity { st.volume, st.idHigh, st.idLow }; de.size = st.size; de.mtimeNs = st.mtimeNs;
        const auto r = id.identify ({ "src", root->path, x.rel, root->identity, de });
        sldt::note (x.rel.substr (x.rel.rfind ('/') + 1) + " " + std::to_string (x.size >> 10) + "KB", hwm());
    }
#endif
}
