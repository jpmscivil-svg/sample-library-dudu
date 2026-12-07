#include "T.h"
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

namespace sldt
{
std::vector<Case>& registry() { static std::vector<Case> r; return r; }
static std::vector<std::string> fails; static std::vector<std::pair<std::string, std::string>> notes; static std::string skipped;
static std::filesystem::path scratch;
void fail (const char* file, int line, const std::string& what)
{
    const auto m = std::filesystem::path (file).filename().string() + ":" + std::to_string (line) + " " + what;
    fails.push_back (m); std::printf ("    FAIL %s\n", m.c_str());
}
void note (const std::string& k, const std::string& v) { notes.emplace_back (k, v); std::printf ("    %s = %s\n", k.c_str(), v.c_str()); }
void skip (const std::string& why) { skipped = why; std::printf ("    SKIP %s\n", why.c_str()); }
void vp1 (const std::string& rest)
{   // WO-L2: durable per-test evidence for the CI job's test step (VP-1 C6); flushed so a later cancel cannot lose it
    static const char* job = std::getenv ("SLD_VP1_JOB");
    if (! job || ! *job) return;
    std::printf ("VP1|C6-%s|%s\n", job, rest.c_str());
    std::fflush (stdout);
}
std::string selfExe;
int (*childEntry) (int, char**) = nullptr;
std::string tempDir (const std::string& tag)
{
    static int n = 0;
    auto d = scratch / (tag + "-" + std::to_string (++n));
    std::filesystem::remove_all (d); std::filesystem::create_directories (d);
    return d.string();
}
static std::string esc (const std::string& s)
{
    std::string o; for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if ((unsigned char) c < 0x20) { o += ' '; continue; } o += c; } return o;
}
} // namespace sldt

int main (int argc, char** argv)
{
    sldt::selfExe = std::filesystem::absolute (argv[0]).string();
    // a test may run part of itself in a child process (e.g. to exit abruptly at a chosen point)
    if (argc >= 2 && std::string (argv[1]) == "--child" && sldt::childEntry) return sldt::childEntry (argc, argv);
    std::string filter, results;
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "--filter" && i + 1 < argc) filter = argv[++i];
        else if (a == "--results" && i + 1 < argc) results = argv[++i];
    }
    std::random_device rd;
    sldt::scratch = std::filesystem::temp_directory_path() / ("sld-tests-" + std::to_string (rd()));
    std::filesystem::create_directories (sldt::scratch);
    std::ofstream out; if (! results.empty()) out.open (results);
    int passed = 0, failed = 0, skippedN = 0;
    for (auto& c : sldt::registry())
    {
        const std::string full = std::string (c.suite) + "." + c.name;
        if (! filter.empty() && full.find (filter) == std::string::npos) continue;
        sldt::fails.clear(); sldt::notes.clear(); sldt::skipped.clear();
        std::printf ("[ RUN ] %s\n", full.c_str());
        const auto t0 = std::chrono::steady_clock::now();
        try { c.fn(); } catch (const std::exception& e) { sldt::fail (__FILE__, __LINE__, std::string ("exception: ") + e.what()); }
        catch (...) { sldt::fail (__FILE__, __LINE__, "unknown exception"); }
        const double ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        const bool ok = sldt::fails.empty();
        if (! sldt::skipped.empty() && ok) ++skippedN; else if (ok) ++passed; else ++failed;
        std::printf ("[ %s ] %s (%.1f ms)\n", ! sldt::skipped.empty() && ok ? "SKIP" : ok ? " OK " : "FAIL", full.c_str(), ms);
        if (sldt::skipped.empty() || ! ok) sldt::vp1 ("t|" + full + "|" + (ok ? "passed" : "failed"));   // a skip is not a run test
        if (out)
        {
            out << "{\"suite\":\"" << c.suite << "\",\"name\":\"" << c.name << "\",\"pass\":" << (ok && sldt::skipped.empty() ? "true" : "false")
                << ",\"skipped\":\"" << sldt::esc (sldt::skipped) << "\",\"ms\":" << ms << ",\"failures\":[";
            for (size_t i = 0; i < sldt::fails.size(); ++i) out << (i ? "," : "") << "\"" << sldt::esc (sldt::fails[i]) << "\"";
            out << "],\"notes\":{";
            for (size_t i = 0; i < sldt::notes.size(); ++i) out << (i ? "," : "") << "\"" << sldt::esc (sldt::notes[i].first) << "\":\"" << sldt::esc (sldt::notes[i].second) << "\"";
            out << "}}\n";
        }
    }
    std::printf ("\n%d passed, %d failed, %d skipped\n", passed, failed, skippedN);
    std::error_code ec; std::filesystem::remove_all (sldt::scratch, ec);
    return failed == 0 ? 0 : 1;
}
