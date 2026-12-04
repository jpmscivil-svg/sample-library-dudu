// Review B5 (focused corrective review of the B4 resolution, on 1df8d51): counterexamples that FAIL on the reviewed
// code. Non-JUCE part. Each test names the finding (B5-NN) and the B4 item whose mechanism it attacks.
#include "T.h"
#include "LintPattern.h"
#include "similarity/Descriptor.h"
#include <cmath>
#include <string>
#include <vector>

using namespace sld;

// ------------------------------------------------------------------------------------------------ B5-03 (B4-03, G1)
// The widened pattern matches unqualified C names only when NOT preceded by a word character, so the MSVC CRT
// underscore spellings (_unlink, _mkdir, _open, _sopen_s ... - exactly what MSVC's C4996 deprecation warning tells a
// Windows developer to write instead of unlink/mkdir/open) are missed; '\b_w(...)\b' misses _wsopen_s; std::ofstream
// is matched literally, so std::wofstream, std::basic_ofstream, std::filebuf and an unqualified ofstream are missed;
// the *at / f* / 64 POSIX variants are not listed; SQL keywords are matched case-sensitively; a few JUCE / Win32 writers
// and process-spawning deletes are not listed at all.
TEST (ReviewB5, B5_03_TheRatchetMissesCrtUnderscoreWideStreamAndLowercaseSqlWrites)
{
    const std::vector<std::string> writes {
        // MSVC CRT (the spellings C4996 recommends)
        "_unlink (p);", "_mkdir (p);", "_rmdir (p);", "_open (p, _O_CREAT | _O_WRONLY, _S_IWRITE);", "_sopen_s (&fd, p, _O_CREAT, _SH_DENYNO, _S_IWRITE);",
        "_wsopen_s (&fd, w, _O_CREAT, _SH_DENYNO, _S_IWRITE);", "_chmod (p, _S_IWRITE);", "_creat (p, _S_IWRITE);",
        // C++ streams other than the three literal names
        "std::wofstream out (w);", "std::basic_ofstream<char> out (p);", "std::filebuf fb; fb.open (p, std::ios::out);", "ofstream out (p);   // using namespace std",
        // POSIX variants
        "mkdirat (dfd, p, 0755);", "linkat (AT_FDCWD, a, AT_FDCWD, b, 0);", "symlinkat (a, dfd, b);", "fchmodat (dfd, p, 0644, 0);", "fchmod (fd, 0644);",
        "lchown (p, u, g);", "utimes (p, tv);", "futimens (fd, ts);", "open64 (p, O_CREAT | O_WRONLY, 0644);", "mknod (p, S_IFREG | 0644, 0);",
        // Win32 / shell
        "SHCreateDirectoryExW (nullptr, w, nullptr);", "OpenFile (p, &of, OF_CREATE);",
        // JUCE writers
        "juce::MemoryMappedFile mm (f, juce::MemoryMappedFile::readWrite);", "juce::PropertiesFile props (f, opts);", "juce::FileLogger log (f, \"w\");",
        "juce::URL (u).downloadToFile (f);",
        // a delete through a process
        "std::system (\"rm -rf \" + p);",
        // SQL is case-insensitive
        "db.exec (\"vacuum into '\" + path + \"'\");", "db.exec (\"attach database '\" + path + \"' as x\");" };
    std::string missed; int nMissed = 0;
    for (auto& w : writes) if (sldt::fileCallCount (w) == 0) { ++nMissed; missed += (missed.empty() ? "" : " | ") + w; }
    sldt::note ("missed", std::to_string (nMissed) + " of " + std::to_string (writes.size()) + ": " + missed);
    CHECK (nMissed == 0);                                                     // FAILS
}

// ------------------------------------------------------------------------------------------------ B5-01 (B4-05, G3/G4)
// finalise() falls back to the plain standard deviation wherever the MAD is 0, i.e. wherever MORE THAN HALF of the
// rows share one value. In a drum library that is the normal case for the attack element v[16]: every one-shot whose
// onset rises within one 5 ms window gets exactly log10 (1e-3) = -3. There, one damaged row in bounds (999) inflates the
// scale ~80x and switches the attack element off for every query again - the B4-05 attack, on the fallback path.
// Here: 200 rows, 60 % with the instant attack; the envelope distance of a slow-attack copy of the query collapses.
TEST (ReviewB5, B5_01_OneDamagedRowStillSwitchesOffAMostlyConstantDimension)
{
    std::uint32_t s = 4242;
    auto rnd = [&] { s = s * 1664525u + 1013904223u; return (double) ((s >> 8) & 0xffff) / 65535.0; };
    std::vector<similarity::Vec> rows;
    for (int i = 0; i < 200; ++i)
    {
        similarity::Vec v {}; v.fill (0.0f);
        for (int d = 0; d < 22; ++d) v[(size_t) d] = (float) (rnd() * 2 - 1);
        for (int d = 24; d < 28; ++d) v[(size_t) d] = (float) (rnd() * 2 - 1);
        v[16] = i < 120 ? -3.0f : (float) (-2.5 + 1.5 * rnd());              // 60 % instant attack (one 5 ms window)
        rows.push_back (v);
    }
    similarity::Vec q = rows[0], slow = rows[0]; slow[16] = -1.5f;          // the same sound with a 30 ms attack
    auto envGap = [&] (bool damaged)
    {
        similarity::Index ix;
        for (size_t i = 0; i < rows.size(); ++i) ix.add ((std::int64_t) i, rows[i]);
        ix.add (1000, slow);
        if (damaged) { auto bad = rows[5]; bad[16] = 999.0f; ix.add (2000, bad); }   // inside the 1e3 bound
        ix.finalise();
        for (auto& h : ix.query (q, 400, { 0.0f, 1.0f, 0.0f }, 0)) if (h.key == 1000) return (double) h.distance;
        return -1.0;
    };
    const double before = envGap (false), after = envGap (true);
    sldt::note ("envelope_distance_to_slow_attack_copy_before", std::to_string (before));
    sldt::note ("envelope_distance_after_one_damaged_row", std::to_string (after));
    CHECK (before > 0);
    CHECK (after >= 0.5 * before);                                            // FAILS: ~0 - the attack element is off
}

// ------------------------------------------------------------------------------------------------ B5-02 (B4-05, NIT)
// The resolution says one damaged row "changes neither the scale nor any other distance". The unused elements
// (22, 23, 28..31) are 0 in every computed row, so their MAD and std are 0 and they are off. One stored row with a value
// there (accepted by fromStoredHex) gives that element a non-zero std, so it becomes "used": the aspect's divisor
// grows (Envelope 6 -> 7) and every Envelope distance between two normal rows shrinks by 1/7.
TEST (ReviewB5, B5_02_ADamagedUnusedElementRescalesEveryDistanceOfItsAspect)
{
    std::uint32_t s = 99;
    auto rnd = [&] { s = s * 1664525u + 1013904223u; return (double) ((s >> 8) & 0xffff) / 65535.0; };
    std::vector<similarity::Vec> rows;
    for (int i = 0; i < 200; ++i)
    {
        similarity::Vec v {}; v.fill (0.0f);
        for (int d = 0; d < 22; ++d) v[(size_t) d] = (float) (rnd() * 2 - 1);
        for (int d = 24; d < 28; ++d) v[(size_t) d] = (float) (rnd() * 2 - 1);
        rows.push_back (v);
    }
    auto d01 = [&] (bool damaged)
    {
        similarity::Index ix;
        for (size_t i = 0; i < rows.size(); ++i) ix.add ((std::int64_t) i, rows[i]);
        if (damaged) { auto bad = rows[7]; bad[22] = 999.0f; ix.add (2000, bad); }
        ix.finalise();
        for (auto& h : ix.query (rows[0], 400, { 0.0f, 1.0f, 0.0f }, 0)) if (h.key == 1) return (double) h.distance;
        return -1.0;
    };
    const double before = d01 (false), after = d01 (true);
    sldt::note ("envelope_distance_row0_row1_before", std::to_string (before));
    sldt::note ("envelope_distance_row0_row1_after_damage_in_unused_element", std::to_string (after));
    CHECK (std::abs (after / before - 1.0) < 0.05);                           // FAILS: x 6/7
}
