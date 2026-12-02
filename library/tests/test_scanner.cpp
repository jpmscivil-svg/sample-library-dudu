// L0b WP1 - scanner core: generations, per-directory completion, resume, offline, links, mutation binding, sources
// untouched. The identifier here is an in-process stand-in (SHA-256 through a beneath-root handle) so the scanner's own
// logic is tested deterministically and JUCE-free; the worker-backed identifier is tested in the JUCE suite.
#include "ScanFixtures.h"
#include <atomic>
#include <chrono>
#include <thread>
#include <map>
namespace fsys = std::filesystem;
using namespace sld;

using namespace scanfx;
namespace
{
// a small genre-neutral tree: nested folders, several formats, duplicates, a non-audio file, odd names
void makeCorpus (const fsys::path& src, int perDir = 5)
{
    const char* dirs[] = { "Drums/Kicks", "Drums/Snares", "Keys/Piano/Soft", "Keys/Piano/Hard", "Strings/Violin", "Vox", "FX/Risers", "Loops", "" };
    const char* exts[] = { ".wav", ".aif", ".flac", ".WAV", ".wave" };
    int n = 0;
    for (auto* d : dirs)
        for (int i = 0; i < perDir; ++i, ++n)
            writeFile (src / d / ("s" + std::to_string (i) + exts[(size_t) (n % 5)]), "AUDIO-" + std::to_string (n % 17) + std::string ((size_t) (n % 7) * 13, 'x'));
    writeFile (src / "Keys" / "readme.txt", "not audio");
    writeFile (src / "Drums" / "Kicks" / "kick copy.wav", "AUDIO-1");          // duplicate bytes
}

struct TreeState { std::map<std::string, std::string> files; };
TreeState snapshot (const fsys::path& root)
{
    TreeState t;
    for (auto& e : fsys::recursive_directory_iterator (root))
    {
        const auto rel = s8 (fsys::relative (e.path(), root));
        const auto st = plat::statNoFollow (s8 (e.path()));
        std::string v = std::to_string (st.size) + "/" + std::to_string (st.mtimeNs) + "/" + std::to_string (st.idLow);
        if (e.is_regular_file()) { std::ifstream f (e.path(), std::ios::binary); v += "/" + std::string ((std::istreambuf_iterator<char> (f)), {}); }
        t.files[rel] = v;
    }
    return t;
}

std::int64_t countState (store::Index& idx, const std::string& state)
{
    return idx.db().scalarInt ("SELECT count(*) FROM files WHERE root_id = 'src' AND state = ?", { state }).value_or (-1);
}
} // namespace

TEST (Scan, FirstScanIndexesEveryAudioFileAndRescanIsUnchanged)
{
    World W ("scan-basic");
    makeCorpus (W.base / "Src");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    const auto r1 = sc.scanRoot ("src", { 2, 7 });
    sldt::note ("scan1", "completed=" + std::to_string (r1.completed) + " dirs=" + std::to_string (r1.dirs) + " files=" + std::to_string (r1.files) + " identified=" + std::to_string (r1.identified) + " error=" + r1.error);
    CHECK (r1.completed); CHECK_EQ (r1.generation, 1);
    CHECK_EQ (r1.files, 46); CHECK_EQ (r1.identified, 46); CHECK_EQ (r1.dirs, 14);
    CHECK_EQ (countState (W.idx, "present"), 46);
    const auto calls = id.calls;
    const auto r2 = sc.scanRoot ("src", { 2, 7 });
    CHECK (r2.completed); CHECK_EQ (r2.generation, 2); CHECK_EQ (r2.identified, 0); CHECK_EQ (r2.unchanged, 46); CHECK_EQ (id.calls, calls);
    CHECK_EQ (countState (W.idx, "missing"), 0);
    // exact duplicates are visible through the existing group query (same bytes in two places)
    const auto groups = W.idx.exactGroups (false, 1000);
    sldt::note ("content_groups", std::to_string (groups.size()));
    CHECK (! groups.empty());
}

TEST (Scan, MissingOnlyWhenTheDirectoryWasEnumerated)
{
    World W ("scan-missing");
    makeCorpus (W.base / "Src");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    CHECK (sc.scanRoot ("src").completed);
    fsys::remove (W.base / "Src" / "Vox" / "s0.wav");                          // absent from an enumerated directory
    fsys::remove_all (W.base / "Src" / "FX");                                  // a whole subtree vanished
    const auto r = sc.scanRoot ("src");
    sldt::note ("rescan", "missing=" + std::to_string (r.missing));
    CHECK (r.completed);
    CHECK_EQ (r.missing, 6);
    CHECK_EQ (countState (W.idx, "missing"), 6);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE root_id='src' AND state='missing' AND rel_path LIKE 'FX/%'").value_or (-1), 5);
    // back again: present, re-identified (new instance)
    writeFile (W.base / "Src" / "Vox" / "s0.wav", "AUDIO-back");
    const auto r3 = sc.scanRoot ("src");
    CHECK_EQ (r3.identified, 1);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE root_id='src' AND rel_path='Vox/s0.wav' AND state='present'").value_or (-1), 1);
}

TEST (Scan, UnreadableDirectoryKeepsItsPreviousRows)
{
#ifdef _WIN32
    sldt::skip ("POSIX permission fixture (the Windows ACL variant is a WP8 item)"); return;
#else
    if (::geteuid() == 0) { sldt::skip ("running as root: permissions do not deny reads"); return; }
    World W ("scan-unreadable");
    makeCorpus (W.base / "Src");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    CHECK (sc.scanRoot ("src").completed);
    fsys::permissions (W.base / "Src" / "Keys" / "Piano", fsys::perms::none);
    const auto r = sc.scanRoot ("src");
    fsys::permissions (W.base / "Src" / "Keys" / "Piano", fsys::perms::owner_all);
    sldt::note ("rescan", "unreadable=" + std::to_string (r.unreadableDirs) + " missing=" + std::to_string (r.missing));
    CHECK (r.completed); CHECK_EQ (r.unreadableDirs, 1); CHECK_EQ (r.missing, 0);
    CHECK_EQ (countState (W.idx, "present"), 46);
#endif
}

TEST (Scan, OfflineRootIsNotTouched)
{
    World W ("scan-offline");
    makeCorpus (W.base / "Src");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    CHECK (sc.scanRoot ("src").completed);
    const auto before = scan::stateDigest (W.idx, "src");
    fsys::rename (W.base / "Src", W.base / "Unplugged");
    const auto r = sc.scanRoot ("src");
    sldt::note ("offline", r.error);
    CHECK (r.offline); CHECK (! r.completed);
    CHECK (scan::stateDigest (W.idx, "src") == before);                        // nothing missing, nothing new, no generation
    fsys::rename (W.base / "Unplugged", W.base / "Src");
    const auto back = sc.scanRoot ("src");
    CHECK (back.completed); CHECK_EQ (back.unchanged, 46); CHECK_EQ (back.missing, 0);
}

TEST (Scan, LinksAndOtherObjectsAreNeverFollowed)
{
#ifdef _WIN32
    sldt::skip ("symbolic links need a privilege on Windows runners; junctions are covered by the SafeWriter suite"); return;
#else
    World W ("scan-links");
    makeCorpus (W.base / "Src", 1);
    writeFile (W.base / "Outside" / "secret.wav", "OUTSIDE");
    fsys::create_directory_symlink (W.base / "Outside", W.base / "Src" / "linkdir");
    fsys::create_symlink (W.base / "Outside" / "secret.wav", W.base / "Src" / "link.wav");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    const auto r = sc.scanRoot ("src");
    sldt::note ("links", std::to_string (r.links));
    CHECK (r.completed); CHECK_EQ (r.links, 2);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE rel_path LIKE '%link%' OR rel_path LIKE '%secret%'").value_or (-1), 0);
#endif
}

// T-MUT (scanner side): a file replaced or changed between the listing and the read is never committed as verified
TEST (Scan, MutationBetweenListingAndReadIsNeverVerified)
{
    World W ("scan-mutation");
    makeCorpus (W.base / "Src", 2);
    FakeIdentifier id; int replacedNames = 0;
    id.beforeRead = [&] (const scan::IdentifyRequest& q)
    {
        if (q.rel == "Vox/s0.flac" || q.rel == "Vox/s0.wav")
        {   // replacement: a new file (new identity) under the same name
            ++replacedNames;
            const auto p = W.base / "Src" / fsys::path (q.rel);
            writeFile (W.base / "tmp.bin", "REPLACED");
            fsys::rename (W.base / "tmp.bin", p);
        }
        if (q.rel.rfind ("Loops/", 0) == 0)
        {   // in-place change of size
            std::ofstream (W.base / "Src" / fsys::path (q.rel), std::ios::binary | std::ios::app) << "grown";
        }
    };
    scan::Scanner sc (W.idx, W.reg, id);
    const auto r = sc.scanRoot ("src");
    sldt::note ("scan", "unstable=" + std::to_string (r.unstable) + " identified=" + std::to_string (r.identified));
    CHECK (r.completed);
    // N20 R1-07 (disclosed change of expectation): a REPLACEMENT (another file id under the listed name) is unstable; an
    // in-place growth that was read consistently is verified with the size and LastWrite the read itself saw (the
    // listing comes from the directory index, which NTFS updates lazily) - the row's content always matches its metadata
    CHECK (replacedNames >= 1); CHECK_EQ (r.unstable, (std::int64_t) replacedNames);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE state='unstable' AND (content_hash IS NOT NULL OR pcm_id IS NOT NULL)").value_or (-1), 0);
    {
        std::vector<store::Row> rows; W.idx.db().query ("SELECT rel_path, size FROM files WHERE rel_path LIKE 'Loops/%' AND state = 'present'", {}, rows);
        CHECK (! rows.empty());
        for (auto& x : rows) CHECK_EQ (std::get<std::int64_t> (x[1]), (std::int64_t) fsys::file_size (W.base / "Src" / fsys::path (std::get<std::string> (x[0]))));
    }
    // next scan (no mutation): verified
    id.beforeRead = nullptr;
    const auto r2 = sc.scanRoot ("src");
    CHECK_EQ (countState (W.idx, "unstable"), 0);
    CHECK_EQ (r2.identified, r.unstable);                                            // the replacements, now verified
}

// T-L02 (scanner part): sources are byte-identical (content, size, mtime, identity) after any number of scans
TEST (Scan, SourcesAreUntouched)
{
    World W ("scan-l02");
    makeCorpus (W.base / "Src");
    const auto before = snapshot (W.base / "Src");
    const auto fpBefore = sourceFingerprint (W.base / "Src");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    for (int i = 0; i < 3; ++i) CHECK (sc.scanRoot ("src", { 3, 5, i == 2 }).completed);   // the last one is a verify scan
    CHECK (snapshot (W.base / "Src").files == before.files);
    CHECK (sourceFingerprint (W.base / "Src") == fpBefore);                                // incl. ctime/ChangeTime, mode/attributes, no new names
}

TEST (Scan, CancelStopsAndResumeCompletes)
{
    World W ("scan-cancel");
    makeCorpus (W.base / "Src");
    FakeIdentifier id;
    scan::Scanner sc (W.idx, W.reg, id);
    int seen = 0;
    sc.onProgress = [&] (const scan::Progress&) { if (++seen == 3) sc.cancel(); };
    const auto r = sc.scanRoot ("src", { 2, 4 });
    CHECK (r.cancelled); CHECK (! r.completed);
    sc.onProgress = nullptr;
    const auto r2 = sc.scanRoot ("src", { 2, 4 });
    CHECK (r2.completed); CHECK_EQ (r2.generation, r.generation);              // the same generation was resumed
    CHECK_EQ (countState (W.idx, "present"), 46);
}

// ---------------------------------------------------------------------------------------------- T-L09 / T-GEN-1
// Kill at every testPoint k of a scan (a separate process that exits abruptly: no destructors, no commit of the open
// transaction), then resume in this process. Oracle: the final index state (stateDigest: every file row, every
// scan_dirs row, generation completion, container facts) equals the state of one uninterrupted scan, and the
// database passes integrity_check.
namespace
{
int (*prevScanChild) (int, char**) = nullptr;
int scanChild (int argc, char** argv)
{
    if (argc >= 5 && std::string (argv[2]) == "scan-kill-at")
    {   // no test framework calls in the child
        const fsys::path base (argv[3]);
        fs::RootRegistry reg; store::Index idx;
        if (! reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok || ! reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok || ! idx.open (reg, "data").ok) return 2;
        FakeIdentifier id;
        scan::Scanner sc (idx, reg, id);
        const int killAt = std::atoi (argv[4]);
        int k = 0;
        scan::ScanOptions o { 2, 2 };
        o.testPoint = [&] (const char*) { if (++k == killAt) { std::fflush (nullptr); std::_Exit (0); } };
        const auto r = sc.scanRoot ("src", o);
        return r.completed ? 7 : 3;              // 7: the kill point was never reached
    }
    return prevScanChild ? prevScanChild (argc, argv) : 64;
}
struct InstallScanChild { InstallScanChild() { prevScanChild = sldt::childEntry; sldt::childEntry = &scanChild; } } installScanChild;

int runChild (const std::vector<std::string>& args)
{
    std::string cmd = "\"" + sldt::selfExe + "\" --child";
    for (auto& a : args) cmd += " \"" + a + "\"";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    return std::system (cmd.c_str());
}
} // namespace

TEST (Scan, TL09_KillAtEveryPointResumesToTheUninterruptedState)
{
    // reference: one uninterrupted scan; count its test points
    const auto refBase = fsys::path (sldt::tempDir ("scan-tl09-ref"));
    makeCorpus (refBase / "Src", 6);
    int points = 0; std::string ref;
    {
        World W ("unused", refBase);
        FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        scan::ScanOptions o { 2, 2 }; o.testPoint = [&] (const char*) { ++points; };
        CHECK (sc.scanRoot ("src", o).completed);
        ref = scan::stateDigest (W.idx, "src", false);
    }
    sldt::note ("test_points_in_one_scan", std::to_string (points));
    CHECK (points >= 100);
    int mismatches = 0, reached = 0, integrityFailures = 0, fsMismatches = 0;
    std::string firstMismatch;
    for (int k = 1; k <= points; ++k)
    {
        const auto base = fsys::path (sldt::tempDir ("scan-tl09-k" + std::to_string (k)));
        fsys::copy (refBase / "Src", base / "Src", fsys::copy_options::recursive);
        fsys::create_directories (base / "Data");
        const int rc = runChild ({ "scan-kill-at", s8 (base), std::to_string (k) });
        if (rc == 0) ++reached;
        World W ("unused", base);
        FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        // resume = finish the open generation; a kill after completion left nothing to resume (a new scan would start
        // generation 2, which is not the state being compared)
        const bool open = W.idx.db().scalarInt ("SELECT count(*) FROM generations WHERE root_id='src' AND completed_at IS NULL").value_or (0) > 0
                          || W.idx.db().scalarInt ("SELECT count(*) FROM generations WHERE root_id='src'").value_or (0) == 0;
        scan::ScanReport r; r.completed = true;
        if (open) r = sc.scanRoot ("src", { 2, 2 });
        if (! r.completed) { ++mismatches; if (firstMismatch.empty()) firstMismatch = "k=" + std::to_string (k) + " not completed: " + r.error; continue; }
        if (scan::stateDigest (W.idx, "src", false) != ref) { ++mismatches; if (firstMismatch.empty()) firstMismatch = "k=" + std::to_string (k); }
        // and every row's filesystem identity is that of the actual file now (the copy's own identities)
        std::vector<store::Row> rows; W.idx.db().query ("SELECT rel_path, fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns FROM files WHERE root_id='src'", {}, rows);
        for (auto& row : rows)
        {
            const auto st = plat::statNoFollow (s8 (base / "Src" / fsys::path (std::get<std::string> (row[0]))));
            if (! st.ok || (std::uint64_t) std::get<std::int64_t> (row[1]) != st.volume || (std::uint64_t) std::get<std::int64_t> (row[2]) != st.idHigh
                || (std::uint64_t) std::get<std::int64_t> (row[3]) != st.idLow || (std::uint64_t) std::get<std::int64_t> (row[4]) != st.size || std::get<std::int64_t> (row[5]) != st.mtimeNs)
            { ++fsMismatches; break; }
        }
        // N20 R2-11: the last-verified ids that move pairing uses are those of the file actually there
        if (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE state = 'present' AND NOT (lv_vol = fs_volume AND lv_hi = fs_id_hi AND lv_lo = fs_id_lo)").value_or (-1) != 0) ++fsMismatches;
        std::vector<store::Row> ic; W.idx.db().query ("PRAGMA integrity_check", {}, ic);
        if (ic.size() != 1 || ! std::holds_alternative<std::string> (ic[0][0]) || std::get<std::string> (ic[0][0]) != "ok") ++integrityFailures;
    }
    sldt::note ("kill_points_exercised", std::to_string (points) + " (child killed at the point: " + std::to_string (reached) + ")");
    sldt::note ("mismatches", std::to_string (mismatches) + (firstMismatch.empty() ? "" : " first: " + firstMismatch));
    CHECK_EQ (reached, points);
    CHECK_EQ (mismatches, 0);
    CHECK_EQ (integrityFailures, 0);
    CHECK_EQ (fsMismatches, 0);
}

// N20 R1-18: T-L09 for a SECOND generation - after a complete first scan, files are deleted, moved, replaced and added;
// the second scan is killed at every test point and resumed; the result equals the uninterrupted second scan
// (rows, move candidates, last-verified identities, every index event, quarantine).
namespace
{
void mutateForGen2 (const fsys::path& src)
{
    std::vector<fsys::path> files;
    for (auto& e : fsys::recursive_directory_iterator (src)) if (e.is_regular_file()) files.push_back (e.path());
    std::sort (files.begin(), files.end());
    fsys::remove (files[0]);                                                              // deleted
    fsys::create_directories (src / "Moved"); fsys::rename (files[1], src / "Moved" / files[1].filename());   // moved
    writeFile (files[2], "REPLACED CONTENT " + s8 (files[2].filename()));                 // replaced in place (other bytes)
    writeFile (src / "New" / "added.wav", "RIFF added");                                  // added
}
}

TEST (Scan, TL09_SecondGenerationKillAtEveryPoint)
{
    auto gen1 = [] (const fsys::path& base)
    {
        World W ("unused", base); FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        CHECK (sc.scanRoot ("src", { 2, 2 }).completed);
    };
    const auto refBase = fsys::path (sldt::tempDir ("scan-tl09g2-ref"));
    makeCorpus (refBase / "Src", 4);
    const auto pristine = fsys::path (sldt::tempDir ("scan-tl09g2-src")); fsys::copy (refBase / "Src", pristine / "Src", fsys::copy_options::recursive);
    gen1 (refBase); mutateForGen2 (refBase / "Src");
    int points = 0; std::string ref;
    {
        World W ("unused", refBase); FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        scan::ScanOptions o { 2, 2 }; o.testPoint = [&] (const char*) { ++points; };
        const auto r = sc.scanRoot ("src", o);
        CHECK (r.completed); CHECK (r.moved == 1);
        ref = scan::stateDigest (W.idx, "src", false);
        sldt::note ("reference_events", std::to_string (W.idx.db().scalarInt ("SELECT count(*) FROM index_events").value_or (-1)));
    }
    sldt::note ("test_points_in_second_scan", std::to_string (points));
    CHECK (points >= 50);
    int mismatches = 0, reached = 0; std::string firstMismatch;
    for (int k = 1; k <= points; ++k)
    {
        const auto base = fsys::path (sldt::tempDir ("scan-tl09g2-k" + std::to_string (k)));
        fsys::copy (pristine / "Src", base / "Src", fsys::copy_options::recursive);
        fsys::create_directories (base / "Data");
        gen1 (base); mutateForGen2 (base / "Src");
        if (runChild ({ "scan-kill-at", s8 (base), std::to_string (k) }) == 0) ++reached;
        World W ("unused", base); FakeIdentifier id; scan::Scanner sc (W.idx, W.reg, id);
        const bool open = W.idx.db().scalarInt ("SELECT count(*) FROM generations WHERE root_id='src' AND completed_at IS NULL").value_or (0) > 0
                          || W.idx.db().scalarInt ("SELECT count(*) FROM generations WHERE root_id='src'").value_or (0) < 2;
        scan::ScanReport r; r.completed = true;
        if (open) r = sc.scanRoot ("src", { 2, 2 });
        if (! r.completed || scan::stateDigest (W.idx, "src", false) != ref) { ++mismatches; if (firstMismatch.empty()) firstMismatch = "k=" + std::to_string (k); }
        // N20 R2-11: last-verified ids of present rows are the actual files' ids
        if (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE state = 'present' AND NOT (lv_vol = fs_volume AND lv_hi = fs_id_hi AND lv_lo = fs_id_lo)").value_or (-1) != 0)
        { ++mismatches; if (firstMismatch.empty()) firstMismatch = "k=" + std::to_string (k) + " lv ids"; }
    }
    sldt::note ("mismatches", std::to_string (mismatches) + (firstMismatch.empty() ? "" : " first: " + firstMismatch));
    CHECK_EQ (reached, points);
    CHECK_EQ (mismatches, 0);
}

// N20 R1-12: cancel acts per file inside a chunk (not every 256 files), loses nothing, and resume completes
TEST (Scan, R1_12_CancelActsPerFileAndResumeCompletes)
{
    World W ("scan-cancel-file");
    for (int i = 0; i < 300; ++i) writeFile (W.base / "Src" / "One" / ("f" + std::to_string (i) + ".wav"), "RIFF" + std::to_string (i));
    FakeIdentifier id; id.beforeRead = [] (const scan::IdentifyRequest&) { std::this_thread::sleep_for (std::chrono::milliseconds (3)); };
    scan::Scanner sc (W.idx, W.reg, id);
    std::atomic<bool> stop { false };
    scan::ScanOptions o; o.threads = 1; o.batchSize = 256; o.externalCancel = &stop;
    std::thread t ([&] { std::this_thread::sleep_for (std::chrono::milliseconds (60)); stop = true; });
    const auto r = sc.scanRoot ("src", o);
    t.join();
    sldt::note ("first", "cancelled=" + std::to_string (r.cancelled) + " identified=" + std::to_string (r.identified));
    CHECK (r.cancelled); CHECK (r.identified < 256);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE state <> 'present'").value_or (-1), (std::int64_t) 0);   // nothing half-written
    stop = false;
    const auto r2 = sc.scanRoot ("src", o);
    CHECK (r2.completed); CHECK_EQ (r.identified + r2.identified, (std::int64_t) 300);
}
