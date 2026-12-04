// Review B2 (fresh-context adversarial review of L0c, on fa5059a): counterexamples that FAIL on the reviewed code.
// Non-JUCE part. Synthetic data only.
#include "T.h"
#include "LintPattern.h"
#include "AppModel.h"
#include "organise/Group.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
organise::GroupItem gi (const std::string& rel, double rms = 0.1)
{
    static std::int64_t id = 0;
    organise::GroupItem g; g.id = ++id; g.rel = rel; g.family = "drums"; g.rms = rms; g.rate = 48000; g.channels = 2; g.frames = 48000;
    return g;
}
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
} // namespace

// ------------------------------------------------------------------------------------------------ B2-10 (G11)
// One declared dynamics token in a group makes every OTHER item of that group level 0 (= softer than 'ppp'): a plain
// "Snare.wav" next to "Snare_soft.wav" is GUESSED to be the softest layer - stacked, no 'ambiguous' flag, no report.
TEST (ReviewB2, B2_10_AnUndeclaredItemIsGuessedToBeTheSoftestLayer)
{
    const auto plan = organise::planKit ({ gi ("Drums/Snare.wav"), gi ("Drums/Snare_soft.wav") });
    bool flagged = false;
    for (auto& r : plan.report) flagged |= r.code == "ambiguous";
    for (auto& p : plan.pads) for (auto& f : p.flags) flagged |= f.find ("ambiguous") != std::string::npos || f.find ("inferred") != std::string::npos;
    std::string s; for (auto& p : plan.pads) { s += p.name + ":"; for (auto& l : p.layers) s += std::to_string (l.velLo) + "-" + std::to_string (l.velHi) + ";"; }
    sldt::note ("plan", s);
    // [integration note] the reviewer's first assertion recorded the defect's precondition ("stacked as two velocity
    // layers"); the fix follows the review's own suggestion (flag and do NOT stack), so it now reads "if it is stacked,
    // it is flagged". The guarantee assertion (flagged) is unchanged.
    const bool stacked = plan.pads.size() == 1 && plan.pads[0].layers.size() == 2;
    CHECK (! stacked || flagged);
    CHECK (flagged);                                                         // FAILS: a guess, not flagged
}

// ------------------------------------------------------------------------------------------------ B2-11 (G11)
// Velocity scales are mixed without a flag: dynamics words rank 0..7, numbered tokens are taken as they are. "v1".."v4"
// and "mf" in one group: mf (rank 4) takes the SAME level as v4 -> one of them is dropped as a duplicate slot, and the
// order between the two scales is a guess.
TEST (ReviewB2, B2_11_DynamicsWordsAndNumberedVelocityTokensAreMixedOnOneScale)
{
    const auto plan = organise::planKit ({ gi ("K/Kick_v1.wav"), gi ("K/Kick_v2.wav"), gi ("K/Kick_v3.wav"), gi ("K/Kick_v4.wav"), gi ("K/Kick_mf.wav") });
    bool ambiguous = false, dropped = false;
    for (auto& r : plan.report) { ambiguous |= r.code == "ambiguous"; dropped |= r.code == "duplicate_slot"; }
    sldt::note ("dropped_duplicate", dropped ? "yes" : "no");
    CHECK (! dropped || ambiguous);                                          // FAILS: a file dropped by a cross-scale collision, not flagged as ambiguous
}

// ------------------------------------------------------------------------------------------------ B2-12 (G11)
// A declared inst velocity range on one layer and an inferred even range on the other overlap (velocity 64 plays both).
TEST (ReviewB2, B2_12_DeclaredAndEvenVelocityRangesOverlap)
{
    auto a = gi ("S/Snare_pp.wav"); a.velLo = 1; a.velHi = 64;               // declared by inst
    auto b = gi ("S/Snare_ff.wav");                                          // undeclared: even range of 2 levels
    const auto plan = organise::planKit ({ a, b });
    CHECK (plan.pads.size() == 1);
    std::vector<std::pair<int, int>> r; for (auto& l : plan.pads[0].layers) r.push_back ({ l.velLo, l.velHi });
    std::sort (r.begin(), r.end());
    sldt::note ("ranges", std::to_string (r[0].first) + "-" + std::to_string (r[0].second) + ", " + std::to_string (r[1].first) + "-" + std::to_string (r[1].second));
    CHECK (r.size() == 2 && r[0].second < r[1].first);                       // FAILS: 1-64 and 64-127
}

// ------------------------------------------------------------------------------------------------ B2-13 (G9)
// The automatic slot number comes from user data (restorable from an untrusted backup) and is only reduced "% 10": a
// negative value writes slots auto--N.json outside the 10-slot rotation (more than 10 automatic backups are kept).
TEST (ReviewB2, B2_13_ANegativeSlotFromUserDataBreaksTheTenSlotRotation)
{
    const auto base = fsys::path (sldt::tempDir ("b2-13"));
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    CHECK (m.userData().db().run ("INSERT INTO settings (key, value) VALUES ('auto_backup_slot', '-9')", {}).ok);
    std::vector<std::string> written;
    for (int i = 0; i < 25; ++i) { const auto rel = m.autoBackup (true, err); if (! rel.empty()) written.push_back (rel); }
    int autos = 0; for (auto& b : m.listBackups()) autos += b.automatic;
    sldt::note ("first", written.empty() ? "" : written[0]); sldt::note ("automatic_files", std::to_string (autos));
    CHECK (autos <= app::AppModel::kAutoBackupSlots);                        // FAILS: 19
    CHECK (m.close());
}

// ------------------------------------------------------------------------------------------------ B2-14 (G1)
// The L0cLint ratchet's pattern (copied verbatim from tests/test_l0c_lint.cpp) does not match common WRITE calls: a new
// site that writes, renames or deletes a file under a source root would pass the ratchet unreviewed.
TEST (ReviewB2, B2_14_TheSourceOpenRatchetMissesWriteCalls)
{
    // [integration note] the ratchet's pattern now lives in tests/LintPattern.h; the reviewer's verbatim copy of the old
    // pattern is replaced by that shared definition (the list of write calls and the assertion are unchanged)
    const auto& call = sldt::fileCallPattern();
    const char* writes[] = {
        "juce::FileOutputStream out (juce::File (abs));",
        "auto os = juce::File (abs).createOutputStream();",
        "juce::File (abs).appendText (\"x\");",
        "std::filesystem::remove (p);",
        "fsys::copy_file (a, b);",
        "fsys::last_write_time (p, t);",
        "fsys::permissions (p, fsys::perms::all);",
        "::unlink (path.c_str());",
        "std::rename (a.c_str(), b.c_str());",
        "int fd = ::openat (dirfd, name, O_WRONLY | O_TRUNC);",
        "juce::File (abs).setLastModificationTime (t);",
        "juce::File (abs).create();" };
    int missed = 0;
    for (auto* w : writes) if (! std::regex_search (std::string (w), call)) { ++missed; sldt::note ("missed", w); }
    CHECK (missed == 0);                                                     // FAILS: 12 of 12 missed
}
