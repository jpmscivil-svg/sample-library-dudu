// L0c C3 (design D2 4.2/4.3): the role lexicon, Organise edits with per-item outcomes, archive hiding, two-phase rules
// over user data and the index, rule validation on every use, sticky label overrides. Synthetic data only.
#include "T.h"
#include "AppModel.h"
#include "organise/Roles.h"
#include "organise/Rule.h"
#include "store/Stores.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <fstream>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
#include "../../core/src/MidiMapsBuiltin.inc"
} // namespace

TEST (L0cOrganise, TheLexiconIsGenreNeutralDeterministicAndAbstains)
{
    struct C { const char* path; const char* family; const char* role; const char* art; };
    const C cases[] = {
        { "Drums/Kick/Kick 01.wav", "drums", "Kick", "" },
        { "Acoustic Kit/Snare/snare rimshot 3.wav", "drums", "Snare Rimshot", "" },
        { "Kit/Hats/Open Hat 2.wav", "drums", "Hi-Hat Open", "" },
        { "Strings/Violin/Violin pizz C4.wav", "strings", "Violin", "pizzicato" },
        { "Orchestral/Cello legato A2.wav", "strings", "Cello", "legato" },
        { "Keys/Grand/Piano C3 mf.wav", "keys", "Piano", "" },
        { "Brass/Trumpet stacc.wav", "brass", "Trumpet", "staccato" },
        { "Vox/Lead Vocal take 4.wav", "vocals", "Lead Vocal", "" },
        { "Choir/aah F3.wav", "vocals", "Choir", "aah" },
        { "FX/Riser up 8 bars.wav", "fx", "Riser", "" },
        { "World/Djembe slap.wav", "percussion", "Djembe", "" },
        { "Loops/Perc Loop 120.wav", "loops", "Loop", "" },
        { "Misc/Untitled 3.wav", "unknown", "", "" },
        { "Kick Piano layer.wav", "unknown", "", "" },                    // two families at one level: abstain
        { "Guitar/Bass Guitar DI.wav", "bass", "Bass", "" },               // the more specific rule wins
    };
    std::string bad;
    for (auto& c : cases)
    {
        const auto L = organise::labelFromPath (c.path);
        if (L.family != c.family || L.role != c.role || L.articulation != c.art) bad += std::string (c.path) + " -> " + L.family + "/" + L.role + "/" + L.articulation + " (" + L.evidence + "); ";
        CHECK (! L.evidence.empty());
    }
    sldt::note ("mismatches", bad.empty() ? "none" : bad);
    CHECK (bad.empty());
    // the drum roles are exactly the pinned core's kit-piece roles (RM-4 binding without translation)
    CHECK (organise::drumRoles().size() == 18);
    for (int i = 0; i < 18; ++i) CHECK (organise::drumRoles()[(size_t) i] == kMapRoles[i]);
    std::string e;
    CHECK (organise::validLabel ("strings", "Violin", "pizzicato", e));
    CHECK (! organise::validLabel ("drums", "Cowbell", "", e));         // not a kit-piece role
    CHECK (! organise::validLabel ("genre", "", "", e));
}

TEST (L0cOrganise, RulesAreValidatedOnEveryUse)
{
    organise::Term t; std::string e;
    CHECK (organise::parseRule (R"({"all":[{"f":"format","op":"=","v":"wav"},{"f":"rating","op":">=","v":4}]})", t, e));
    CHECK (! organise::parseRule (R"({"f":"genre","op":"=","v":"x"})", t, e)); sldt::note ("unknown_field", e);
    CHECK (! organise::parseRule (R"({"f":"format","op":"like","v":"x"})", t, e));
    CHECK (! organise::parseRule (R"({"f":"rating","op":">=","v":9})", t, e));
    CHECK (! organise::parseRule (R"({"all":[{"all":[{"all":[{"all":[{"f":"format","op":"=","v":"wav"}]}]}]}]})", t, e)); sldt::note ("depth", e);
    std::string many = "{\"any\":["; for (int i = 0; i < 33; ++i) many += std::string (i ? "," : "") + "{\"f\":\"format\",\"op\":\"=\",\"v\":\"wav\"}"; many += "]}";
    CHECK (! organise::parseRule (many, t, e)); sldt::note ("terms", e);
    CHECK (! organise::parseRule (R"({"f":"format","op":"=","v":"wav","x":1})", t, e));
    CHECK (! organise::parseRule (R"({"f":"text","op":"contains","v":"a\u0001b"})", t, e));
}

namespace
{
struct World
{
    fsys::path base; app::AppModel m; std::string src;
    std::vector<app::AppModel::DiscoverRow> rows;
    explicit World (const char* tag)
    {
        base = fsys::path (sldt::tempDir (tag));
        std::error_code ec; fsys::create_directories (base / "Samples", ec);
        std::string err;
        if (! m.open (s8 (base / "Data"), kExe, err)) return;
        m.addSource (s8 (base / "Samples"));
        for (auto& r : m.roots()) if (r.kind == "source") src = r.id;
        // index rows as a completed scan would leave them (this test is about user data, not scanning)
        fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
        store::Index ix; ix.open (reg, "data");
        const char* paths[] = { "Drums/Kick/Kick 01.wav", "Drums/Snare/Snare 02.wav", "Strings/Violin pizz C4.wav", "Vox/Choir aah.wav", "Misc/Untitled.wav", "Misc/copy of kick.wav" };
        const char* pcms[] = { "p1", "p2", "p3", "p4", "p5", "p1" };
        for (int i = 0; i < 6; ++i)
            ix.db().run ("INSERT INTO files (root_id, rel_path, size, content_hash, pcm_id, generation, state, format, dir_rel, born_gen) VALUES (?,?,?,?,?,1,'present','wav',?,1)",
                         { src, std::string (paths[i]), (std::int64_t) 100, "c" + std::to_string (i), std::string (pcms[i]), fsys::path (paths[i]).parent_path().generic_string() });
        ix.db().close();
        while (m.relabel (1000) > 0) {}
        rows = m.discoverPage ({}, 0, 100);
    }
    const app::AppModel::DiscoverRow* row (const std::string& rel) const { for (auto& r : rows) if (r.rel == rel) return &r; return nullptr; }
    std::vector<std::string> rels (const app::AppModel::DiscoverFilter& f) { std::vector<std::string> out; std::string e; for (auto& r : m.discoverPage (f, 0, 100, &e)) out.push_back (r.rel); return out; }
};
} // namespace

TEST (L0cOrganise, EditsHaveAnOutcomePerItemAndArchiveIsHiddenByDefault)
{
    World w ("l0c-org1");
    CHECK (w.rows.size() == 6);
    auto kick = *w.row ("Drums/Kick/Kick 01.wav"), snare = *w.row ("Drums/Snare/Snare 02.wav"), vio = *w.row ("Strings/Violin pizz C4.wav");
    auto stale = vio; stale.pcmId = "pOLD";                                   // the owner saw other audio here
    auto gone = vio; gone.id = 999999;
    auto r = w.m.setItemField ({ kick, snare, stale, gone }, app::AppModel::ItemField::Rating, 5);
    CHECK (r.error.empty()); CHECK (r.ok == 2); CHECK (r.skipped.size() == 2);
    std::string outcomes; for (auto& s : r.skipped) outcomes += s.result + " ";
    sldt::note ("skipped", outcomes);
    CHECK (outcomes.find ("changed") != std::string::npos && outcomes.find ("not_current") != std::string::npos);
    // protect excludes from archiving and from edits of several items, not from a single edit
    CHECK (w.m.setItemField ({ snare }, app::AppModel::ItemField::Protected, 1).ok == 1);
    r = w.m.setItemField ({ kick, snare }, app::AppModel::ItemField::Archived, 1);
    CHECK (r.ok == 1); CHECK (r.skipped.size() == 1 && r.skipped[0].result == "protected");
    CHECK (w.m.tagItems ({ snare }, "tight", true).ok == 1);                  // single item: allowed
    CHECK (w.m.tagItems ({ kick, snare }, "dry", true).skipped.size() == 1);  // several: the protected one is reported
    // the archived audio (p1) is hidden - both copies - and counted
    const auto shown = w.rels ({});
    CHECK (std::find (shown.begin(), shown.end(), "Drums/Kick/Kick 01.wav") == shown.end());
    CHECK (std::find (shown.begin(), shown.end(), "Misc/copy of kick.wav") == shown.end());
    CHECK (w.m.archivedHidden ({}) == 2);
    app::AppModel::DiscoverFilter all; all.showArchived = true;
    CHECK (w.rels (all).size() == 6);
    CHECK (w.m.close());
}

TEST (L0cOrganise, SmartRulesCombineUserDataAndIndexTermsAndAnInvalidStoredRuleSaysSo)
{
    World w ("l0c-org2");
    auto kick = *w.row ("Drums/Kick/Kick 01.wav"), snare = *w.row ("Drums/Snare/Snare 02.wav"), vio = *w.row ("Strings/Violin pizz C4.wav");
    CHECK (w.m.setItemField ({ kick, vio }, app::AppModel::ItemField::Rating, 4).ok == 2);
    CHECK (w.m.tagItems ({ snare, vio }, "favourite take", true).ok == 2);
    std::string e;
    // rating >= 4 AND drums: the kick (and its copy, same audio)
    CHECK (w.m.saveSmartCollection ("Good drums", R"({"all":[{"f":"rating","op":">=","v":4},{"f":"family","op":"=","v":"drums"}]})", e));
    app::AppModel::DiscoverFilter f; f.rule = w.m.smartCollections()[0].rule;
    auto got = w.rels (f);
    CHECK (got.size() == 2);
    // tag OR strings, NOT drums
    f.rule = R"({"all":[{"any":[{"f":"tag","op":"has","v":"favourite take"},{"f":"family","op":"=","v":"strings"}]},{"not":{"f":"family","op":"=","v":"drums"}}]})";
    got = w.rels (f);
    CHECK (got.size() == 1 && got[0] == "Strings/Violin pizz C4.wav");
    // a label override wins over the path label: the violin is relabelled as a choir, so it leaves "strings"
    CHECK (w.m.setLabel ({ vio }, "vocals", "Choir", "").ok == 1);
    f.rule = R"({"f":"family","op":"=","v":"strings"})";
    CHECK (w.rels (f).empty());
    f.rule = R"({"f":"family","op":"=","v":"vocals"})";
    CHECK (w.rels (f).size() == 2);
    CHECK (w.m.labelOf (vio).overridden);
    // a rule stored in user data (e.g. restored from an untrusted backup) is validated again when used
    CHECK (w.m.userData().db().run ("INSERT INTO collections (name, smart_rule, created_at) VALUES ('Broken', '{\"f\":\"genre\",\"op\":\"=\",\"v\":\"x\"}', 1)", {}).ok);
    std::string broken; for (auto& c : w.m.smartCollections()) if (c.name == "Broken") broken = c.rule;
    f.rule = broken; std::string err;
    CHECK (w.m.discoverPage (f, 0, 10, &err).empty());
    sldt::note ("stored_invalid_rule", err);
    CHECK (err.find ("rule_invalid") == 0);
    // a static collection cannot be filled into a smart one, and smart collections are not nested
    CHECK (! w.m.collectItems ({ kick }, "Good drums", true).error.empty());
    f.rule = R"({"f":"collection","op":"in","v":["Good drums"]})";
    CHECK (w.m.discoverPage (f, 0, 10, &err).empty()); CHECK (err.find ("not nested") != std::string::npos);
    CHECK (w.m.close());
}

TEST (L0cOrganise, ALabelOverrideIsStickyAcrossAnIndexRebuild)
{
    World w ("l0c-org3");
    auto un = *w.row ("Misc/Untitled.wav");
    CHECK (w.m.labelOf (un).family == "unknown");
    CHECK (w.m.setLabel ({ un }, "fx", "Impact", "").ok == 1);
    const auto dataDir = w.base / "Data";
    CHECK (w.m.close());
    // the index is a cache: deleted and rebuilt (same audio, new row ids)
    std::error_code ec;
    for (auto n : { "index.sqlite", "index.sqlite-wal", "index.sqlite-shm" }) fsys::remove (dataDir / n, ec);
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (dataDir), kExe, err));
    std::string src; for (auto& r : m.roots()) if (r.kind == "source") src = r.id;
    {
        fs::RootRegistry reg; reg.add ("data", s8 (dataDir), fs::RootKind::Data);
        store::Index ix; ix.open (reg, "data");
        ix.db().run ("INSERT INTO files (root_id, rel_path, size, content_hash, pcm_id, generation, state, format, dir_rel, born_gen) VALUES (?, 'Misc/Untitled.wav', 100, 'c4', 'p5', 1, 'present', 'wav', 'Misc', 1)", { src });
    }
    while (m.relabel (1000) > 0) {}
    const auto rows = m.discoverPage ({}, 0, 10);
    CHECK (rows.size() == 1);
    const auto L = m.labelOf (rows[0]);
    CHECK (L.overridden && L.family == "fx" && L.role == "Impact");
    CHECK (m.close());
}

// remove a source: metadata only - not indexed, not in Discover, index rows dropped, user data kept, folder untouched
TEST (L0cOrganise, RemovingASourceIsMetadataOnlyAndRestorable)
{
    World w ("l0c-org4");
    auto kick = *w.row ("Drums/Kick/Kick 01.wav");
    CHECK (w.m.setItemField ({ kick }, app::AppModel::ItemField::Rating, 3).ok == 1);
    std::error_code ec; fsys::create_directories (w.base / "Samples" / "Drums", ec);
    { std::ofstream (w.base / "Samples" / "Drums" / "keep.txt") << "owner file"; }
    CHECK (w.m.removeSource (w.src).ok);
    std::string state; for (auto& r : w.m.roots()) if (r.id == w.src) state = r.state;
    CHECK (state == "removed");
    CHECK (w.m.discoverCount ({}) == 0);
    CHECK (w.m.scanSource (w.src).error == "removed");
    CHECK (w.m.userData().db().scalarInt ("SELECT rating FROM item_user WHERE pcm_id = 'p1'").value_or (-1) == 3);   // kept
    CHECK (fsys::exists (w.base / "Samples" / "Drums" / "keep.txt"));
    CHECK (w.m.restoreSource (w.src).ok);
    for (auto& r : w.m.roots()) if (r.id == w.src) state = r.state;
    CHECK (state == "ok");
    CHECK (w.m.close());
}

// B5-04/05: a removal stopped between batches (Cancel / a quit) leaves rows only of a root already marked removed; they
// are hidden, and the next indexing run finishes the removal before it scans anything
TEST (L0cOrganise, AnInterruptedRemovalIsFinishedByTheNextIndexingRun)
{
    World w ("l0c-org5");
    CHECK (w.m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5000)"
                                 " INSERT INTO files (root_id, rel_path, generation, state) SELECT ?, 'syn/' || x || '.wav', 1, 'present' FROM c", { w.src }).ok);
    CHECK (w.m.userData().db().run ("UPDATE roots SET removed_at = 1 WHERE id = ?", { w.src }).ok);   // what an interrupted removal leaves
    CHECK (w.m.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { w.src }).value_or (0) > 0);
    CHECK (w.m.discoverCount ({}) == 0);                                      // hidden meanwhile
    // a second source, indexed: the run first finishes the removal
    std::error_code ec; fsys::create_directories (w.base / "Other", ec);
    CHECK (w.m.addSource (s8 (w.base / "Other")).ok);
    std::string other; for (auto& r : w.m.roots()) if (r.kind == "source" && r.id != w.src) other = r.id;
    std::atomic<bool> done { false };
    CHECK (w.m.startScan ({ other }, {}, [&] (const std::string&) { done.store (true); }));
    for (int i = 0; i < 2000 && ! done.load(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    CHECK (done.load());
    CHECK (w.m.index().db().scalarInt ("SELECT count(*) FROM files WHERE root_id = ?", { w.src }).value_or (-1) == 0);
    CHECK (w.m.close());
}

// L-P2 caches (key sets and counts per state of the data) never serve a stale answer: an edit of the user data on this
// connection, a commit to the index by another connection, and a different filter each give the current count
TEST (L0cOrganise, CachedCountsAndKeySetsFollowEveryChange)
{
    World w ("l0c-org6");
    app::AppModel::DiscoverFilter tagged; tagged.rule = R"({"f":"tag","op":"has","v":"t1"})";
    CHECK (w.m.discoverCount (tagged) == 0);
    CHECK (w.m.discoverCount (tagged) == 0);                                 // the cached answer
    auto kick = *w.row ("Drums/Kick/Kick 01.wav");
    CHECK (w.m.tagItems ({ kick }, "t1", true).ok == 1);                     // user data changed (this connection)
    CHECK (w.m.discoverCount (tagged) == 2);                                 // p1: Kick 01 and its copy
    CHECK (w.m.tagItems ({ kick }, "t1", false).ok == 1);
    CHECK (w.m.discoverCount (tagged) == 0);
    app::AppModel::DiscoverFilter all;
    const auto before = w.m.discoverCount (all);
    CHECK (w.m.index().db().run ("UPDATE files SET state = 'missing' WHERE id = ?", { kick.id }).ok);   // the index changed (another connection)
    CHECK (w.m.discoverCount (all) == before - 1);
    CHECK (w.m.close());
}
