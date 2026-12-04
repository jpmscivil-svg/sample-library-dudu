// Review B3 (fresh-context adversarial review of L0d + the B2 corrections, on 4431d64): counterexamples that FAIL on
// the reviewed code. Non-JUCE part. Synthetic data only.
#include "T.h"
#include "LintPattern.h"
#include "AppModel.h"
#include "similarity/Descriptor.h"
#include "util/MiniJson.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <random>
#include <regex>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
}

// ------------------------------------------------------------------------------------------------ B3-09 (G3/G4)
// A stored descriptor row is untrusted, but decode() refuses only non-finite values and a wrong length. Finite extreme
// values (a corrupted index or a hostile restore of the data folder) pass, and Index::finalise/query compute in float:
// (x - mean) overflows to inf, so a hit gets distance inf and NaN shares (the explanation is not a split of 1). The
// same rows also blow up that dimension's std, which silently switches the dimension off for every other query.
TEST (ReviewB3, B3_09_FiniteExtremeDescriptorRowsGiveNaNExplanations)
{
    using namespace sld::similarity;
    std::mt19937 r (5); std::normal_distribution<float> n (0, 1);
    Index ix; std::int64_t key = 0;
    for (int i = 0; i < 10; ++i) { Vec v; for (auto& x : v) x = n (r); ix.add (key++, v); }
    auto hostile = [] (float x0) { Vec v; v.fill (0.0f); v[0] = x0; Vec back; const bool ok = decode (encode (v), back); return std::make_pair (ok, back); };
    int accepted = 0;
    for (float x0 : { 3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f })
    {
        const auto [ok, v] = hostile (x0);
        accepted += ok;
        if (ok) ix.add (key++, v);                                            // as ensureSimilarityIndex does after decode()
    }
    sldt::note ("hostile_rows_accepted_by_decode", std::to_string (accepted));
    ix.finalise();
    Vec q; for (auto& x : q) x = n (r);
    const auto hits = ix.query (q, 100, {});
    int bad = 0;
    for (auto& h : hits)
    {
        const float s = h.share[0] + h.share[1] + h.share[2];
        if (! std::isfinite (h.distance) || ! std::isfinite (s) || std::abs (s - 1.0f) > 1e-3f) ++bad;
    }
    sldt::note ("hits_with_non_finite_distance_or_explanation", std::to_string (bad) + " of " + std::to_string (hits.size()));
    CHECK (bad == 0);                                                         // FAILS: the hostile row's hit has inf / NaN
}

// ------------------------------------------------------------------------------------------------ B3-10 (G4)
// "Explanation shares sum to 1" - not when the distance is 0: every share is 0 ("timbre 0% envelope 0% pitch 0%").
// That is not a corner case: a polarity-inverted copy (a fact the index itself flags, "inverted_copy") has a different
// PcmId but a bit-identical descriptor, so it is everyone's nearest neighbour at distance 0. (The product's own test
// excuses h.distance == 0.)
TEST (ReviewB3, B3_10_AnInvertedCopyHasAnExplanationThatSumsToZero)
{
    using namespace sld::similarity;
    std::vector<float> x (24000), y (24000);
    std::mt19937 r (9); std::uniform_real_distribution<float> u (-1, 1);
    for (size_t i = 0; i < x.size(); ++i) { x[i] = 0.5f * u (r) * std::exp (-(float) i / 4000.0f); y[i] = -x[i]; }
    const auto a = computeDescriptor (x.data(), (std::int64_t) x.size(), 48000), b = computeDescriptor (y.data(), (std::int64_t) y.size(), 48000);
    CHECK (a == b);                                                           // the inverted copy's descriptor is identical
    Index ix; ix.add (1, a); ix.add (2, b);
    std::mt19937 r2 (3); std::normal_distribution<float> n (0, 1);
    for (int i = 0; i < 8; ++i) { Vec v; for (auto& e : v) e = n (r2); ix.add (10 + i, v); }
    ix.finalise();
    const auto hits = ix.query (a, 3, {}, 1);                                 // "similar to" the original
    CHECK (! hits.empty() && hits[0].key == 2);
    const float s = hits.empty() ? 0.0f : hits[0].share[0] + hits[0].share[1] + hits[0].share[2];
    sldt::note ("nearest_distance_and_share_sum", hits.empty() ? "-" : std::to_string (hits[0].distance) + " / " + std::to_string (s));
    CHECK (std::abs (s - 1.0f) < 1e-3f);                                      // FAILS: 0
}

// ------------------------------------------------------------------------------------------------ B3-11 (G4 / L-P7)
// L-P7 "vectors <= 256 B per audio" is gated by the bench as avg(length(json)) of audio_descriptors (~196 B). The
// stored cost of one descriptor is far larger: the 64-character pcm_id key is stored in the table AND again in the
// PRIMARY KEY's autoindex (the table is not WITHOUT ROWID), the vector is base64 inside JSON (128 B -> ~196 B), plus
// row headers. Measured on the index file itself (pages used per 20,000 rows written exactly as describeImpl writes).
TEST (ReviewB3, B3_11_TheStoredDescriptorCostExceeds256BytesPerAudio)
{
    const fsys::path base (sldt::tempDir ("b3-11"));
    fsys::create_directories (base / "Samples");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_TEST_WORKER_EXE, err));
    auto& db = m.index().db();
    const auto pages0 = db.scalarInt ("PRAGMA page_count").value_or (0), psz = db.scalarInt ("PRAGMA page_size").value_or (4096);
    const int N = 20000;
    std::mt19937 r (1); std::normal_distribution<float> n (0, 1);
    {
        store::Db::Tx tx (db);
        CHECK (tx.active());
        for (int i = 0; i < N; ++i)
        {
            char pcm[65]; std::snprintf (pcm, sizeof pcm, "%016llx%016llx%016llx%016llx", (unsigned long long) r(), (unsigned long long) i, (unsigned long long) r(), (unsigned long long) r());
            similarity::Vec v; for (auto& x : v) x = n (r);
            // ADAPTED (disclosed, B3 resolution): rows are written exactly as describeImpl now writes them (schema v14: a
            // 129-byte BLOB in a WITHOUT ROWID table); the measurement and the assertion are unchanged
            CHECK (db.run ("INSERT INTO audio_descriptors (pcm_id, descriptor_version, vec) VALUES (?, ?, unhex (?))", { std::string (pcm), (std::int64_t) 1, similarity::toStoredHex (v, false) }).ok);
        }
        CHECK (tx.commit().ok);
    }
    const auto pages1 = db.scalarInt ("PRAGMA page_count").value_or (0);
    const double perAudio = (double) (pages1 - pages0) * (double) psz / N;
    const double benchFigure = (double) db.scalarInt ("SELECT sum (length (vec)) FROM audio_descriptors").value_or (0) / N;   // ADAPTED: the column is vec
    sldt::note ("bench_LP7_vector_bytes_per_audio", std::to_string (benchFigure));
    sldt::note ("stored_bytes_per_audio", std::to_string (perAudio));
    CHECK (benchFigure <= 256);                                               // what the gate checks (passes)
    CHECK (perAudio <= 256);                                                  // FAILS: what one descriptor really costs
    CHECK (m.close());
}

// ------------------------------------------------------------------------------------------------ B3-12 (G1)
// The "exact" ratchet (L0cLint, == per file) still counts LINES that match, not calls, so a write call appended to a
// line that already holds a listed call is invisible; and the widened pattern still misses common write / rename /
// delete / attribute calls (several of them space-sensitive: "::open(" or "unlink(" without the space).
TEST (ReviewB3, B3_12_TheRatchetCountsLinesAndStillMissesWriteCalls)
{
    const auto& call = sldt::fileCallPattern();
    // ADAPTED (disclosed, B3 resolution): the review counted with a local line counter (regex_search per line), which
    // no product change can affect; it now counts exactly as the ratchet does (sldt::fileCallCount). Assertion unchanged.
    auto linesMatching = [&] (const std::vector<std::string>& lines) { int c = 0; for (auto& l : lines) c += sldt::fileCallCount (l); return c; };
    const std::string listed = "    std::error_code ec; const auto n = fsys::file_size (p, ec);";
    const int before = linesMatching ({ listed }), after = linesMatching ({ listed + " fsys::remove (src / \"x.wav\", ec);" });
    sldt::note ("count_before_after_adding_a_delete", std::to_string (before) + " -> " + std::to_string (after));
    CHECK (after > before);                                                   // FAILS: 1 -> 1
    const char* writes[] = { "std::remove (p.c_str());", "::remove (p.c_str());", "::renameat (a, b, c, d);", "::unlinkat (fd, n, 0);", "::symlink (a, b);",
                             "::link (a, b);", "::creat (p, 0644);", "::ftruncate (fd, 0);", "CopyFileW (a, b, FALSE);", "CreateDirectoryW (p, nullptr);",
                             "RemoveDirectoryW (p);", "SetFileInformationByHandle (h, FileRenameInfo, &ri, n);", "CreateHardLinkW (a, b, nullptr);",
                             "f.moveToTrash();", "f.createSymbolicLink (t, true);", "src.copyDirectoryTo (dst);", "juce::TemporaryFile tmp (f);",
                             "namespace stdfs = std::filesystem;", "stdfs::remove_all (p);", "_wfopen (p, L\"wb\");", "_wopen (p, _O_WRONLY);",
                             "mkstemp (tmpl);", "::open(p, O_WRONLY | O_TRUNC);", "unlink(p);", "rename(a, b);", "WriteFile (h, b, n, &w, nullptr);" };
    std::string missed; int nMissed = 0;
    for (auto* w : writes) if (! std::regex_search (std::string (w), call)) { ++nMissed; missed += std::string (missed.empty() ? "" : " | ") + w; }
    sldt::note ("missed", std::to_string (nMissed) + " of " + std::to_string (std::size (writes)) + ": " + missed);
    CHECK (nMissed == 0);                                                     // FAILS
}

// ------------------------------------------------------------------------------------------------ B3-13 (G9, outside the L0d scope)
// A restored backup is untrusted, but its `settings` rows are restored as they are - including the internal key
// 'system_write' (the N20 R5-02 transaction-local flag). The restore deletes the flag only BEFORE restoring `settings`,
// so a backup carrying it leaves it set for good: every location_edits trigger is silenced afterwards (the owner-edit
// times that re-attach decisions rely on are never recorded again).
TEST (ReviewB3, B3_13_ARestoredSystemWriteSettingSilencesTheEditLog)
{
    store::UserData a, b;
    CHECK (a.openInMemory().ok); CHECK (b.openInMemory().ok);
    // ADAPTED (disclosed, B3 resolution): one location_user insert logs TWO rows by design ('fav' and 'prot', N20 R8-01),
    // so the control's literal 1 was wrong on the reviewed code too. The control's own count is now the reference: an
    // owner edit after the restore must be logged exactly as in a store that never saw the flag (stronger than >= 1).
    std::int64_t control = -1;
    {   // control: an owner edit in a store without the flag is logged
        store::UserData c; CHECK (c.openInMemory().ok);
        CHECK (c.db().run ("INSERT INTO location_user (location, favourite, updated_at) VALUES ('src-1:a.wav', 1, 1)", {}).ok);
        control = c.db().scalarInt ("SELECT count(*) FROM location_edits").value_or (-1);
        CHECK (control >= 1);
    }
    CHECK (a.db().run ("INSERT INTO settings (key, value) VALUES ('system_write', '1')", {}).ok);   // a crafted backup
    std::string json; CHECK (a.exportJson (json).ok);
    const auto r = b.importJson (json);
    sldt::note ("restore", r.ok ? "ok" : r.message);
    CHECK (r.ok);
    CHECK (b.db().run ("INSERT INTO location_user (location, favourite, updated_at) VALUES ('src-1:a.wav', 1, 1)", {}).ok);   // an owner edit after the restore
    const auto logged = b.db().scalarInt ("SELECT count(*) FROM location_edits").value_or (-1);
    sldt::note ("location_edits_after_an_owner_edit", std::to_string (logged));
    CHECK (logged == control);                                                // FAILED on 4431d64: 0 - the edit log was off for good
}
