// Review B6 (focused corrective review of the B5 resolution, on 3398919): counterexamples that FAIL on the reviewed
// code. Non-JUCE part (AppModel with the test worker, Descriptor index, lint stripper). Synthetic data only.
#include "T.h"
#include "AppModel.h"
#include "LintPattern.h"
#include "similarity/Descriptor.h"
#include "store/Stores.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8b6 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
}

// ------------------------------------------------------------------------------------------------ B6-01 (B5-04/05, B2-17)
// A removal stopped between batches (here: a real Cancel from another thread while removeSource runs) returns BEFORE
// the root's quarantine rows are dropped and BEFORE dup_pcm is rebuilt (AppModel.cpp removeSourceImpl, interrupted
// branch). purgeRemovedLeftovers (the next indexing run) deletes the file rows and rebuilds dup_pcm, but never drops the
// quarantine rows. So (a) until the next indexing run, Discover's "Duplicates only" lists a live file whose only other
// copy is in the removed source, and Health counts the removed source's rows as duplicates; (b) Health lists the
// removed source's quarantined files FOREVER - exactly what B2-17 fixed for a completed removal.
TEST (ReviewB6, B6_01_AnInterruptedRemovalLeavesQuarantineAndDuplicatesOfTheRemovedSource)
{
    const fsys::path base (sldt::tempDir ("b6-01"));
    for (auto* d : { "Samples", "Other", "Third" }) { std::error_code ec; fsys::create_directories (base / d, ec); }
    app::AppModel m; std::string err;
    CHECK (m.open (s8b6 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    CHECK (m.addSource (s8b6 (base / "Samples")).ok);
    CHECK (m.addSource (s8b6 (base / "Other")).ok);
    CHECK (m.addSource (s8b6 (base / "Third")).ok);
    std::string src, other, third;
    for (auto& r : m.roots())
    {
        if (r.kind != "source") continue;
        const auto leaf = fsys::path (r.path).filename().string();
        (leaf == "Samples" ? src : leaf == "Other" ? other : third) = r.id;
    }
    CHECK (! src.empty() && ! other.empty() && ! third.empty());
    auto& db = m.index().db();
    // the removed source: one real-looking row of audio p3, a quarantined file, and 600k synthetic rows (NULL dir_rel:
    // deleted first, so the p3 row is still there when the removal is stopped)
    CHECK (db.run ("INSERT INTO files (root_id, rel_path, size, content_hash, pcm_id, generation, state, format, dir_rel, born_gen) VALUES (?, 'Strings/Violin.wav', 100, 'c3', 'p3', 1, 'present', 'wav', 'Strings', 1)", { src }).ok);
    CHECK (db.run ("INSERT INTO files (root_id, rel_path, size, content_hash, pcm_id, generation, state, format, dir_rel, born_gen) VALUES (?, 'Violin copy.wav', 100, 'c3b', 'p3', 1, 'present', 'wav', '', 1)", { other }).ok);
    CHECK (db.run ("INSERT INTO quarantine (fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, location, op, reason, at) VALUES (1, 0, 77, 1, 1, ?, 'identify', 'crash', 1)", { src + ":Misc/broken.wav" }).ok);
    CHECK (db.run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 600000)"
                   " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c", { src }).ok);
    CHECK (m.index().rebuildDuplicates().ok);
    app::AppModel::DiscoverFilter dups; dups.duplicatesOnly = true;
    CHECK (m.discoverCount (dups) == 2);                                     // before: p3 in two sources

    // the removal, stopped by a real Cancel between two batches. WO-L2 B (flaky on loaded runners): the order comes from
    // synchronisation, not timing. The removal reports each finished batch through the existing test seam
    // AppModel::testRemovalPhase; at the FIRST "batch" the removal thread waits there until this thread releases it -
    // no timeout on that wait, so the hold cannot expire: Cancel is issued only while the removal is provably held
    // between batch 1 and batch 2 (the next loop pass sees it), on any runner speed. If the precondition does not hold
    // (batch 1 never reported within 120 s, or the removal already finished), Cancel is NOT issued and the test fails.
    fs::Status st; std::atomic<bool> finished { false };
    std::mutex mu; std::condition_variable cv;
    bool reached = false, holding = false, released = false; int batches = 0; std::string phases;
    struct ResetSeam { ~ResetSeam() { app::AppModel::testRemovalPhase = nullptr; } } resetSeam;
    app::AppModel::testRemovalPhase = [&] (const char* p)
    {
        std::unique_lock<std::mutex> g (mu);
        phases += std::string (p) + " ";
        if (std::strcmp (p, "batch") != 0 || ++batches != 1) return;
        reached = holding = true; cv.notify_all();
        cv.wait (g, [&] { return released; });                               // held until this test releases it (always)
        holding = false;
    };
    auto release = [&] { { std::lock_guard<std::mutex> g (mu); released = true; } cv.notify_all(); };
    std::thread t ([&] { st = m.removeSource (src); finished.store (true); { std::lock_guard<std::mutex> g (mu); } cv.notify_all(); });
    // one guard, declared AFTER the thread so it is destroyed first: on every path (also if a check throws) it releases
    // the hold, then joins the removal thread, then clears the seam - the thread is never destroyed while joinable
    struct Joiner { std::function<void()> rel; std::thread& th; ~Joiner() { rel(); if (th.joinable()) th.join(); app::AppModel::testRemovalPhase = nullptr; } } joiner { release, t };
    bool held = false;
    {
        std::unique_lock<std::mutex> g (mu);
        cv.wait_for (g, std::chrono::seconds (120), [&] { return reached || finished.load(); });
        held = reached && holding && ! finished.load();
        // precondition, asserted BEFORE Cancel: the removal is held between its first and second batch, not finished
        sldt::note ("precondition_before_cancel", std::string (reached ? "removal held after batch 1" : "batch 1 never reported")
                                                  + (finished.load() ? ", removal already finished" : ", removal not finished")
                                                  + (held ? "; Cancel issued while held" : "; Cancel NOT issued") + "; phases: " + phases);
        CHECK (reached);
        CHECK (! finished.load());
    }
    if (held) m.cancelScan();                                                 // the removal cannot leave the hold before release()
    release();
    t.join();                                                                 // the guard sees it joined and does nothing more
    if (! held) { app::AppModel::testRemovalPhase = nullptr; sldt::note ("removal_phases", phases); return; }   // already failed above
    app::AppModel::testRemovalPhase = nullptr;
    sldt::note ("removal_phases", phases);
    sldt::note ("removal_result", std::string (st.ok ? "ok" : "fail ") + st.error + " | " + st.detail);
    CHECK (st.ok);
    CHECK (st.detail.find ("interrupted") != std::string::npos);             // precondition: the removal was stopped
    CHECK (db.scalarInt ("SELECT count(*) FROM files WHERE root_id = ? AND pcm_id = 'p3'", { src }).value_or (0) == 1);   // precondition

    // (a) until the next indexing run: the removed source still makes a live file a "duplicate"
    const auto dupRows = m.discoverCount (dups);
    const auto h1 = m.health();
    sldt::note ("discover_duplicates_only_after_interrupted_removal", std::to_string (dupRows) + " (a completed removal: 0)");
    sldt::note ("health_duplicate_files_after_interrupted_removal", std::to_string (h1.duplicateFiles));
    sldt::note ("health_quarantine_after_interrupted_removal", std::to_string (h1.quarantineTotal));
    CHECK (dupRows == 0);                                                     // FAILS: 1 - Other's copy, "duplicate" of a removed file
    CHECK (h1.duplicateFiles == 0);                                           // FAILS: 2

    // (b) the next indexing run "finishes the removal" (B5-05) - but never the quarantine rows
    std::atomic<bool> done { false };
    CHECK (m.startScan ({ third }, {}, [&] (const std::string&) { done.store (true); }));
    for (int i = 0; i < 6000 && ! done.load(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (done.load());
    CHECK (db.scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { src }).value_or (-1) == 0);   // purged
    const auto h2 = m.health();
    std::string loc; for (auto& q : h2.quarantine) loc += q.location + " ";
    sldt::note ("health_quarantine_after_next_indexing", std::to_string (h2.quarantineTotal) + " " + loc);
    CHECK (h2.quarantineTotal == 0);                                          // FAILS: 1 - listed (and advised) forever
    CHECK (m.close());
}

// ------------------------------------------------------------------------------------------------ B6-02 (B5-01/02, G3)
// kMinVarying = 3: a dimension where only one or two rows differ from the majority value is switched OFF. That is not
// only damage: in a drum library, the two pads / swells are exactly such rows on the attack element v[16]. With the
// attack off, a pad and an instant-attack version of it (same everything else) have distance 0 and are reported as
// `identical` (B3-10: "a bit-identical descriptor, e.g. an inverted copy") although their descriptors differ - and
// the envelope weight cannot tell them apart at all. (B4's std fallback kept the element on with 2 differing rows.)
TEST (ReviewB6, B6_02_TwoSlowAttackSoundsInADrumLibraryLoseTheAttackDimension)
{
    std::uint32_t s = 777;
    auto rnd = [&] { s = s * 1664525u + 1013904223u; return (double) ((s >> 8) & 0xffff) / 65535.0; };
    similarity::Index ix;
    similarity::Vec padA {};
    for (int i = 0; i < 200; ++i)
    {
        similarity::Vec v {}; v.fill (0.0f);
        for (int d = 0; d < 22; ++d) v[(size_t) d] = (float) (rnd() * 2 - 1);
        for (int d = 24; d < 28; ++d) v[(size_t) d] = (float) (rnd() * 2 - 1);
        v[16] = i < 198 ? -3.0f : (float) (-0.5 - 0.1 * (i - 198));          // 198 one-shots, 2 pads (300 / 250 ms attack)
        if (i == 198) padA = v;
        ix.add (i, v);
    }
    similarity::Vec hit = padA; hit[16] = -3.0f;                             // the same pad with an instant attack
    ix.add (1000, hit);
    ix.finalise();
    double dist = -1; bool identical = false;
    for (auto& h : ix.query (padA, 400, { 0.0f, 1.0f, 0.0f }, 198)) if (h.key == 1000) { dist = h.distance; identical = h.identical; }
    sldt::note ("envelope_distance_pad_vs_instant_attack_version", std::to_string (dist));
    sldt::note ("reported_identical", identical ? "true" : "false");
    CHECK (dist > 0);                                                          // FAILS: 0
    CHECK (! identical);                                                       // FAILS: "identical"
}

// ------------------------------------------------------------------------------------------------ B6-03 (B5-03, NIT)
// stripComments tracks quotes per line and knows neither raw string literals, digit separators nor line-continued
// strings. Each misreading puts the stripper OUTSIDE a string where the code is inside one, so a "//" or "/*" inside a
// real string literal blanks real code: the rest of the line, or (for "/*") every following line up to the next "*/".
TEST (ReviewB6, B6_03_TheCommentStripperHidesRealCallsAfterAMisreadLiteral)
{
    auto count = [] (const std::vector<std::string>& lines)
    {
        // ADAPTED (disclosed, B6 resolution): the stripper's cross-line state is now sldt::StripState (it carries raw
        // strings and backslash-continued strings, which a bool cannot); the ratchet uses exactly this. Cases unchanged.
        sldt::StripState st; int n = 0;
        for (auto& l : lines) n += sldt::fileCallCount (sldt::stripComments (l, st));
        return n;
    };
    struct C { const char* what; std::vector<std::string> code; int calls; };
    const std::vector<C> cases {
        { "digit separator", { "const int n = 10'000; const char* sep = \"'//\"; remove (p);" }, 1 },
        { "raw string with a quote, then \"/*\" (hides the following lines)",
          { "const char* q = R\"(\")\"; const char* glob = \"/*\";", "unlink (p);", "std::ofstream out (p);", "rename (a, b);" }, 3 },
        { "line-continued string", { "const char* s = \"abc\\", "//\"; remove (p);" }, 1 } };
    std::string missed; int bad = 0;
    for (auto& c : cases) if (const int n = count (c.code); n != c.calls) { ++bad; missed += std::string (c.what) + ": " + std::to_string (n) + " of " + std::to_string (c.calls) + "; "; }
    sldt::note ("hidden", missed.empty() ? "none" : missed);
    CHECK (bad == 0);                                                          // FAILS: 3 of 3 cases hide calls
    // the widened SQL alternatives: SQLite's own grammar "VACUUM schema-name INTO file" and an ATTACH whose file is any
    // expression not starting with a quote / parameter / parenthesis
    const std::vector<std::string> sql { "db.exec (\"VACUUM main INTO ?\", { p });", "db.exec (\"ATTACH printf ('%s', ?) AS x\", { p });" };
    std::string sqlMissed; for (auto& l : sql) if (sldt::fileCallCount (l) == 0) sqlMissed += l + " | ";
    sldt::note ("sql_missed", sqlMissed.empty() ? "none" : sqlMissed);
    CHECK (sqlMissed.empty());                                                 // FAILS: both
}
