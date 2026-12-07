// Sample Library Dudu - minimal test framework (JUCE-free). TEST(suite, name) { CHECK(...); }
// Writes JSON lines to the --results file: {"suite","name","pass","ms","failures":[...],"notes":{...},"skipped"}.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace sldt
{
struct Case { const char* suite; const char* name; std::function<void()> fn; };
std::vector<Case>& registry();
struct Reg { Reg (const char* s, const char* n, std::function<void()> f) { registry().push_back ({ s, n, std::move (f) }); } };
void fail (const char* file, int line, const std::string& what);
void note (const std::string& key, const std::string& value);
void skip (const std::string& why);       // marks the current case as skipped (not passed) with a reason
// WO-L2 (VP-1 C6 evidence): when SLD_VP1_JOB is set, prints "VP1|C6-<job>|<rest>" and flushes at once; else nothing
void vp1 (const std::string& rest);
std::string tempDir (const std::string& tag); // fresh, empty directory under the run's scratch root
extern std::string selfExe;                      // absolute path of the running test executable
extern int (*childEntry) (int, char**);          // run by "<selfExe> --child ..." (set by a test file)
} // namespace sldt

#define SLD_CAT2(a, b) a##b
#define SLD_CAT(a, b) SLD_CAT2 (a, b)
#define TEST(suite, name) static void SLD_CAT (t_, SLD_CAT (suite, name)) (); \
    static sldt::Reg SLD_CAT (r_, SLD_CAT (suite, name)) (#suite, #name, SLD_CAT (t_, SLD_CAT (suite, name))); \
    static void SLD_CAT (t_, SLD_CAT (suite, name)) ()
#define CHECK(c) do { if (! (c)) sldt::fail (__FILE__, __LINE__, #c); } while (0)
#define CHECK_EQ(a, b) do { if (! ((a) == (b))) sldt::fail (__FILE__, __LINE__, std::string (#a " == " #b " (got '") + sldt_str (a) + "' vs '" + sldt_str (b) + "')"); } while (0)

#include <sstream>
template <typename T> std::string sldt_str (const T& v) { std::ostringstream o; o << v; return o.str(); }
