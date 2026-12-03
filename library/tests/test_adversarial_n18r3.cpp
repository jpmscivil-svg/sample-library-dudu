// N18 independent adversarial review, round 3 (suite ADV18R3), written by a separate reviewing agent against 2c86974.
// A test that demonstrates a counterexample FAILS against 2c86974; scenarios that held pass (with notes).
#include "T.h"
#include "AppModel.h"
#include "fs/SafeWriter.h"
#include "sqlite3.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#if defined(__linux__)
 #include <sys/mount.h>
 #include <sys/stat.h>
 #include <unistd.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string bytesOf (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary | std::ios::trunc) << bytes; }
void appendFile (const fsys::path& p, const std::string& bytes) { std::ofstream (p, std::ios::binary | std::ios::app) << bytes; }
std::vector<std::uint8_t> vb (const std::string& s) { return std::vector<std::uint8_t> (s.begin(), s.end()); }
fs::FileIdentity idAt (fs::SafeWriter& w, const std::string& root, const std::string& rel) { fs::FileIdentity i; w.identityOf (root, rel, i); return i; }
std::string listing (const fsys::path& dir)
{
    std::string s; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (dir, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        s += s8 (fsys::relative (it->path(), dir)) + (it->is_directory() ? "/ " : " ");
    return s;
}
struct Env
{
    fsys::path base; fs::RootRegistry reg; std::unique_ptr<fs::SafeWriter> w;
    explicit Env (const std::string& tag, const fsys::path& dataAt = {})
    {
        base = fsys::path (sldt::tempDir (tag));
        const auto data = dataAt.empty() ? base / "Data" : dataAt;
        fsys::create_directories (data); fsys::create_directories (base / "Samples");
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
    }
};
} // namespace

// ================================================================================================= G6 (content check)
// held: legitimately absent ledger entries (content published earlier from the same staging - a sibling file and a
// file from INSIDE the folder published later) are not false failures; an empty file (sha of zero bytes) and a deep
// tree pass; the publication is byte-exact; cleanup of the staging folder then succeeds
TEST (ADV18R3, G6_SecondPublicationFromTheSameStagingHolds)
{
    Env E ("r3-second");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", vb ("AAAA")).status.ok);
    CHECK (E.w->createNew ("data", "stage/kit/sub/deep/b.bin", vb ("BBBB")).status.ok);
    CHECK (E.w->createNew ("data", "stage/kit/sub/deep/c.bin", vb ("CCCC")).status.ok);
    CHECK (E.w->createNew ("data", "stage/kit/empty.bin", {}).status.ok);
    CHECK (E.w->createNew ("data", "stage/solo.bin", vb ("SOLO")).status.ok);
    const auto p1 = E.w->publishOwned ("data", "stage/solo.bin", "OutSolo.bin", idAt (*E.w, "data", "stage/solo.bin"));
    const auto p2 = E.w->publishOwned ("data", "stage/kit/sub/deep/b.bin", "OutB.bin", idAt (*E.w, "data", "stage/kit/sub/deep/b.bin"));
    const auto p3 = E.w->publishOwned ("data", "stage/kit", "OutKit", idAt (*E.w, "data", "stage/kit"));
    sldt::note ("publish_solo", p1.ok ? "ok" : p1.error + " | " + p1.detail);
    sldt::note ("publish_file_from_inside_kit", p2.ok ? "ok" : p2.error + " | " + p2.detail);
    sldt::note ("publish_kit_afterwards", p3.ok ? "ok" : p3.error + " | " + p3.detail);
    CHECK (p1.ok); CHECK (p2.ok); CHECK (p3.ok);
    CHECK_EQ (bytesOf (E.base / "Data" / "OutKit" / "sub" / "deep" / "c.bin"), std::string ("CCCC"));
    CHECK (fsys::exists (E.base / "Data" / "OutKit" / "empty.bin"));
    CHECK (! fsys::exists (E.base / "Data" / "OutKit" / "sub" / "deep" / "b.bin"));
    const auto r = E.w->removeOwnedTree ("data", "stage", d.identity, d.token);
    sldt::note ("cleanup", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (r.ok); CHECK (! fsys::exists (E.base / "Data" / "stage"));
}

// held: a whole owned folder published (marker included in the content check) stays provably owned at its new name
// and is removable there by identity + token + creation instant
TEST (ADV18R3, G6_WholeFolderPublicationIsCheckedAndStaysRemovable)
{
    Env E ("r3-whole");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (d.status.ok); if (! d.status.ok) return;
    CHECK (E.w->createNew ("data", "stage/x/y.bin", vb ("Y")).status.ok);
    const auto p = E.w->publishOwned ("data", "stage", "Pub", d.identity);
    sldt::note ("publish_whole", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (p.ok);
    const auto r = E.w->removeOwnedTree ("data", "Pub", d.identity, d.token);
    sldt::note ("cleanup_at_new_name", r.ok ? "ok" : r.error + " | " + r.detail);
    CHECK (r.ok); CHECK (! fsys::exists (E.base / "Data" / "Pub"));
}

// N18 (developer adaptation after the ADV18R3-1 fix): "published" now fires while the publication sits under its
// private ".sld-pub-*" name in the destination folder (verified there before the export name is used), so the
// tests change the content THERE; their pass criteria are unchanged.
static fsys::path adv18r3Private (const fsys::path& dir)
{
    for (auto& e : fsys::directory_iterator (dir)) if (e.path().filename().string().rfind (".sld-pub-", 0) == 0) return e.path();
    return dir / "(no private publication name)";
}

// held: a same-size in-place change of a DEEP file after the rename (before the content check) is detected; the
// publication is moved back (and says so); nothing remains at the destination
TEST (ADV18R3, G6_DeepInPlaceChangeAfterTheRenameIsMovedBack)
{
    Env E ("r3-deep");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (E.w->createNew ("data", "stage/kit/a.bin", vb ("AAAA")).status.ok);
    CHECK (E.w->createNew ("data", "stage/kit/s/t/u.bin", vb ("UUUU")).status.ok);
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "published") return;
        std::fstream f (adv18r3Private (E.base / "Data") / "s" / "t" / "u.bin", std::ios::in | std::ios::out | std::ios::binary); f.seekp (1); f.put ('x');
    };
    const auto p = E.w->publishOwned ("data", "stage/kit", "Out", idAt (*E.w, "data", "stage/kit"));
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    CHECK (! p.ok); CHECK_EQ (p.error, std::string ("content_changed"));
    CHECK (p.detail.find ("moved back") != std::string::npos);
    CHECK (! fsys::exists (E.base / "Data" / "Out"));
    CHECK (fsys::exists (E.base / "Data" / "stage" / "kit" / "s" / "t" / "u.bin"));
}

// ADV18R3-1 (G6 / G1b). The content check runs AFTER the rename, so an unverified publication is visible at the export
// name until the check ends. If the content check fails and the move back is blocked (the original private name was
// taken meanwhile - same-user process), the changed (unverified) bytes stay under the export name; the call reports
// publish_rollback_failed. G6 says: not verified -> nothing is published or it is moved back.
TEST (ADV18R3, G6_UnverifiedBytesStayAtTheExportNameWhenTheMoveBackIsBlocked)
{
    Env E ("r3-rbblock");
    auto d = E.w->makePrivateDir ("data", "stage");
    CHECK (E.w->createNew ("data", "stage/kit.bin", vb ("VERIFIED BYTES")).status.ok);
    const auto id = idAt (*E.w, "data", "stage/kit.bin");
    bool appended = false;
    E.w->testHook = [&] (const std::string& at)
    {
        if (at != "published") return;
        { std::ofstream o (adv18r3Private (E.base / "Data"), std::ios::binary | std::ios::app); o << " + FOREIGN APPENDIX"; o.flush(); appended = o.good(); }   // the content check will fail
        writeFile (E.base / "Data" / "stage" / "kit.bin", "occupies the original name");  // the move back will fail
    };
    const auto p = E.w->publishOwned ("data", "stage/kit.bin", "Export.bin", id);
    E.w->testHook = nullptr;
    sldt::note ("publish", p.ok ? "ok" : p.error + " | " + p.detail);
    const bool there = fsys::exists (E.base / "Data" / "Export.bin");
    sldt::note ("export_name_holds", there ? bytesOf (E.base / "Data" / "Export.bin") : std::string ("(nothing)"));
    // N18 adaptation: on Windows the publication's own handle (DELETE access) makes an ordinary open for writing fail
    // with a sharing violation, so the foreign append may not happen at all - then publication may succeed
    sldt::note ("foreign_append", appended ? "written" : "denied (sharing violation)");
    if (appended) CHECK (! p.ok);
    CHECK (! there || bytesOf (E.base / "Data" / "Export.bin") == "VERIFIED BYTES");
}

// held/measurement: verification cost of a large single-file publication (the publication is visible, unverified,
// for this long)
TEST (ADV18R3, G6_LargeFileContentCheckDuration)
{
    Env E ("r3-large");
    auto d = E.w->makePrivateDir ("data", "stage");
    std::vector<std::uint8_t> big ((size_t) 64 << 20); for (size_t i = 0; i < big.size(); ++i) big[i] = (std::uint8_t) (i * 2654435761u >> 24);
    CHECK (E.w->createNew ("data", "stage/big.bin", big).status.ok);
    std::chrono::steady_clock::time_point t0;
    E.w->testHook = [&] (const std::string& at) { if (at == "published") t0 = std::chrono::steady_clock::now(); };
    const auto p = E.w->publishOwned ("data", "stage/big.bin", "Big.bin", idAt (*E.w, "data", "stage/big.bin"));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - t0).count();
    E.w->testHook = nullptr;
    CHECK (p.ok);
    sldt::note ("visible_before_verified_ms_for_64MiB", std::to_string (ms) + " (this build: sanitizers on)");
}

// ================================================================================================= G1 (residue)
#if defined(__linux__)
// ADV18R3-2 (G1 "residue reported"). makePrivateDir now refuses a volume without creation times - but only AFTER it
// created the folder: the empty private folder is left in the root, its ledger is not opened, the caller gets no
// identity/token (Export's Staging and the WorkerPool do not clean a failed creation) and the refusal does not say a
// folder was left. Each export attempt adds one. (POSIX only: here an ext4 volume with 128-byte inodes - no btime.
// Windows: bornOf()==0 practically never happens; the same order exists for label_failed / marker_failed.)
TEST (ADV18R3, G1_RefusedPrivateFolderIsLeftBehindUnreported)
{
    const auto base = fsys::path (sldt::tempDir ("r3-nobtime"));
    const auto img = base / "vol.img", mnt = base / "mnt";
    fsys::create_directories (mnt);
    const std::string mk = "truncate -s 16M '" + s8 (img) + "' && mke2fs -q -t ext4 -I 128 -F '" + s8 (img) + "' >/dev/null 2>&1 && mount -o loop '" + s8 (img) + "' '" + s8 (mnt) + "' >/dev/null 2>&1";
    if (std::system (mk.c_str()) != 0) { sldt::skip ("cannot create/mount a volume without creation times here (needs root + loop)"); return; }
    struct Unmount { fsys::path m; ~Unmount() { ::umount2 (s8 (m).c_str(), MNT_DETACH); } } um { mnt };
    {   // N20 R9-01 (disclosed): a data root on a loop-mounted image is now refused at registration (its writes would land in
        // an image file that may sit inside a source) - this test's only way to get a volume without creation times
        fs::RootRegistry probe; fsys::create_directories (mnt / "Data");
        if (auto a = probe.add ("data", s8 (mnt / "Data"), fs::RootKind::Data); ! a.ok && a.error == "location_not_provable")
        { sldt::skip ("data roots on loop-mounted images are refused (N20 R9-01); no other volume without creation times here"); return; }
    }
    {
        fsys::create_directories (mnt / "Data");
        Env E ("r3-nobtime-env", mnt / "Data");
        const auto before = listing (mnt / "Data");
        auto d = E.w->makePrivateDir ("data", ".sld-staging-1");
        sldt::note ("make_private_dir", d.status.ok ? "ok" : d.status.error + " | " + d.status.detail);
        sldt::note ("root_before", before.empty() ? "(empty)" : before);
        sldt::note ("root_after", listing (mnt / "Data"));
        CHECK (! d.status.ok);
        CHECK_EQ (d.status.error, std::string ("creation_time_unavailable"));
        CHECK (! fsys::exists (mnt / "Data" / ".sld-staging-1"));       // fails: the refused folder is left behind
    }
}
#endif

// ================================================================================================= G3 (bootstrap)
// held: every identity column is counted by the record cap (fs_id_lo / fs_id_hi oversized, as TEXT and BLOB)
TEST (ADV18R3, G3_EachIdentityColumnIsCounted)
{
    for (const std::string col : { "fs_id_hi", "fs_id_lo" })
        for (const std::string val : { "zeroblob (12 * 1024 * 1024)", "'x' || hex (zeroblob (6 * 1024 * 1024))" })
        {
            const auto base = fsys::path (sldt::tempDir ("r3-cap"));
            writeFile (base / "Samples" / "kick.wav", "USER SAMPLE");
            {
                app::AppModel m; std::string err;
                CHECK (m.open (s8 (base / "Data"), kExe, err));
                CHECK (m.addSource (s8 (base / "Samples")).ok);
            }
            sqlite3* db = nullptr;
            CHECK (sqlite3_open_v2 (s8 (base / "Data" / "userdata.sqlite").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
            char* e = nullptr;
            CHECK (sqlite3_exec (db, ("UPDATE roots SET " + col + " = " + val + " WHERE kind = 'source'").c_str(), nullptr, nullptr, &e) == SQLITE_OK);
            if (e) { sldt::note ("sql", e); sqlite3_free (e); }
            sqlite3_close (db);
            app::AppModel m; std::string err; bool ok = false, threw = false;
            try { ok = m.open (s8 (base / "Data"), kExe, err); } catch (...) { threw = true; }
            sldt::note (col + "_" + val.substr (0, 12), ok ? "opened" : "refused " + err.substr (0, 160));
            CHECK (! threw); CHECK (! ok);
            CHECK (err.find ("exceed_bootstrap_limit") != std::string::npos);
        }
}
