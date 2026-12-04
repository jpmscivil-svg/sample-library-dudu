// Review B7 (focused corrective review of the B6 resolution, on 3a89487): counterexamples that FAIL on the reviewed
// code. Non-JUCE (AppModel with the test worker, lint stripper). Synthetic data only.
#include "T.h"
#include "AppModel.h"
#include "LintPattern.h"
#include "store/Stores.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8b7 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }

// three sources; `src` holds the state an interrupted removal (quit / Cancel / crash) leaves since B6: marked removed,
// its quarantine gone, dup_pcm rebuilt WITHOUT it, but `extra` synthetic rows plus the given real rows still present
struct Lib
{
    fsys::path base; app::AppModel m; std::string src, other, third;
    explicit Lib (const char* name)
    {
        base = sldt::tempDir (name);
        for (auto* d : { "Samples", "Other", "Third" }) { std::error_code ec; fsys::create_directories (base / d, ec); }
        std::string err;
        CHECK (m.open (s8b7 (base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m.addSource (s8b7 (base / "Samples")).ok);
        CHECK (m.addSource (s8b7 (base / "Other")).ok);
        CHECK (m.addSource (s8b7 (base / "Third")).ok);
        for (auto& r : m.roots())
        {
            if (r.kind != "source") continue;
            const auto leaf = fsys::path (r.path).filename().string();
            (leaf == "Samples" ? src : leaf == "Other" ? other : third) = r.id;
        }
        CHECK (! src.empty() && ! other.empty() && ! third.empty());
    }
    void row (const std::string& root, const char* rel, const char* pcm, const char* dir)
    {
        CHECK (m.index().db().run ("INSERT INTO files (root_id, rel_path, size, content_hash, pcm_id, generation, state, format, dir_rel, born_gen)"
                                   " VALUES (?, ?, 100, ?, ?, 1, 'present', 'wav', ?, 1)", { root, std::string (rel), std::string (rel), std::string (pcm), std::string (dir) }).ok);
    }
    void leftoverState (int extra)
    {
        CHECK (m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < ?)"
                                   " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c", { (std::int64_t) extra, src }).ok);
        CHECK (m.userData().db().run ("UPDATE roots SET removed_at = 1 WHERE id = ?", { src }).ok);
        CHECK (m.index().rebuildDuplicates ("[\"" + src + "\"]").ok);     // what removeSourceImpl does first since B6-01
    }
};
}

// ------------------------------------------------------------------------------------------------ B7-01 (B6-01 regression)
// removedRootsJson() returns "[]" as soon as closed_ is set (AppModel.cpp:471), and every rebuildDuplicates caller passes
// that result without looking at `ok`. A quit during the leftover purge at the start of an indexing run (the path B5-05
// added for exactly a removal a quit cut short) stops the purge between batches - and then rebuilds dup_pcm with NOTHING
// excluded (AppModel.cpp:491). dup_pcm is persisted: after reopening, "Duplicates only" lists a live file whose only
// other copy is in the removed source, and Health counts it - the B6-01 symptom, on the quit path. It lasts until the
// next indexing run's purge completes.
TEST (ReviewB7, B7_01_AQuitDuringTheLeftoverPurgeRebuildsDuplicatesWithTheRemovedSource)
{
    Lib L ("b7-01");
    L.row (L.src, "Strings/Violin.wav", "p3", "Strings");
    L.row (L.other, "Violin copy.wav", "p3", "");
    L.leftoverState (300000);
    app::AppModel::DiscoverFilter dups; dups.duplicatesOnly = true;
    CHECK (L.m.discoverCount (dups) == 0);                                   // precondition: B6-01 holds before the quit

    CHECK (L.m.startScan ({ L.third }, {}, {}));                             // the purge starts on the scan thread ...
    CHECK (L.m.close (-1));                                                  // ... and the owner quits
    {
        app::AppModel m2; std::string err;
        CHECK (m2.open (s8b7 (L.base / "Data"), SLD_TEST_WORKER_EXE, err));
        CHECK (m2.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ? AND pcm_id = 'p3'", { L.src }).value_or (0) == 1);   // precondition: interrupted
        const auto d = m2.discoverCount (dups);
        const auto h = m2.health();
        sldt::note ("discover_duplicates_only_after_quit_in_purge", std::to_string (d) + " (before the quit: 0)");
        sldt::note ("health_duplicate_files_after_quit_in_purge", std::to_string (h.duplicateFiles));
        CHECK (d == 0);                                                      // FAILS: 1
        CHECK (h.duplicateFiles == 0);                                       // FAILS: 2
        CHECK (m2.close());
    }
}

// ------------------------------------------------------------------------------------------------ B7-02 (B6-01, NIT)
// Health's duplicate-files count (Health.cpp:62) counts every present row whose pcm is in dup_pcm, including the rows a
// cut-short removal left of a removed source. dup_pcm now ignores those rows, but Health still counts them, so Health
// and Discover's "Duplicates only" disagree for an audio with two live copies and a leftover third one.
TEST (ReviewB7, B7_02_HealthCountsLeftoverRowsOfARemovedSourceAsDuplicateFiles)
{
    Lib L ("b7-02");
    L.row (L.src, "Kick.wav", "p4", "");
    L.row (L.other, "Kick.wav", "p4", "");
    L.row (L.third, "Kick.wav", "p4", "");
    L.leftoverState (0);
    app::AppModel::DiscoverFilter dups; dups.duplicatesOnly = true;
    const auto d = L.m.discoverCount (dups);
    const auto h = L.m.health();
    sldt::note ("discover_duplicates_only", std::to_string (d));
    sldt::note ("health_duplicate_files", std::to_string (h.duplicateFiles));
    CHECK (d == 2);
    CHECK (h.duplicateFiles == d);                                           // FAILS: 3 (the removed source's leftover row)
    CHECK (L.m.close());
}

// ------------------------------------------------------------------------------------------------ B7-03 (B6-03, NIT)
// Remaining stripper misreadings that put it OUTSIDE a literal / comment where the compiler is inside one, so real
// calls are hidden; and the B6 SQL change made ATTACH case-sensitive in places where 3398919 matched it.
TEST (ReviewB7, B7_03_TheStatefulStripperStillHidesCallsAndAttachBecameCaseSensitive)
{
    auto count = [] (const std::vector<std::string>& lines)
    {
        sldt::StripState st; int n = 0;
        for (auto& l : lines) n += sldt::fileCallCount (sldt::stripComments (l, st));
        return n;
    };
    struct C { const char* what; std::vector<std::string> code; int calls; };
    const std::vector<C> cases {
        // a pp-number that starts with '.': numTok is never set, so its digit separator opens a "character literal"
        { "digit separator in .5'0", { "const double d = .5'0; const char* sep = \"'//\"; remove (p);" }, 1 },
        // a // comment ending in a backslash continues onto the next line (phase 2): that line is comment too, so its
        // "/*" opens nothing - the stripper reads it as code and blanks every line up to the next "*/"
        { "// comment continued by a trailing backslash", { "// default folder: C:\\Samples\\", "/* (legacy) */ /* old", "unlink (p);", "rename (a, b);" }, 2 } };
    std::string missed; int bad = 0;
    for (auto& c : cases) if (const int n = count (c.code); n != c.calls) { ++bad; missed += std::string (c.what) + ": " + std::to_string (n) + " of " + std::to_string (c.calls) + "; "; }
    sldt::note ("hidden", missed.empty() ? "none" : missed);
    CHECK (bad == 0);                                                          // FAILS: 2 of 2 cases hide calls
    // SQL keywords are case-insensitive; 3398919 matched all of these except the printf one
    const std::vector<std::string> sql { "db.exec (\"attach DATABASE ? AS x\", { p });", "db.exec (\"aTTACH ? AS x\", { p });",
                                         "db.exec (\"attach printf ('%s', ?) AS x\", { p });", "db.exec (\"VACUUM \\\"main\\\" INTO ?\", { p });" };
    std::string sqlMissed; for (auto& l : sql) { sldt::StripState st; if (sldt::fileCallCount (sldt::stripComments (l, st)) == 0) sqlMissed += l + " | "; }
    sldt::note ("sql_missed", sqlMissed.empty() ? "none" : sqlMissed);
    CHECK (sqlMissed.empty());                                                 // FAILS: all 4
}
