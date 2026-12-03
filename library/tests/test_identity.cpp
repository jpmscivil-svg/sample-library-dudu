// L0b WP3 - identity rules (N01 §5.2), T-ID-1..3 and the user-data follow-up:
//  * rename / move (same FsInstanceId + ContentHash, new Location): location-scoped user data follows;
//  * replacement (same Location, new FsInstanceId or new ContentHash): a NEW item; the old location data becomes a
//    re-attachment offer and is never applied to the new content silently;
//  * same bytes in several places / roots: one PcmId, several Locations and FsInstanceIds;
//  * events are applied to the user-data authority exactly once (crash-safe marker in the same transaction).
#include "ScanFixtures.h"
#include "scan/Follow.h"

using namespace scanfx;
namespace fsys = std::filesystem;
using namespace sld;

namespace
{
struct IdWorld : World
{
    store::UserData ud;
    FakeIdentifier id;
    scan::Scanner sc { idx, reg, id };
    explicit IdWorld (const std::string& tag) : World (tag) { CHECK (ud.open (reg, "data").ok); }
    scan::ScanReport scan (const std::string& root = "src") { return sc.scanRoot (root, { 2, 4 }); }
    scan::FollowReport follow() { scan::FollowReport f; const auto r = scan::applyIndexEvents (ud, idx, f); CHECK (r.ok); if (! r.ok) sldt::note ("follow_error", r.message); return f; }
    void giveLocationData (const std::string& loc)
    {
        auto& u = ud.db();
        CHECK (u.run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES (?, 1, 1, 1)", { loc }).ok);
        CHECK (u.run ("INSERT OR IGNORE INTO collections (id, name, created_at) VALUES (1, 'Picks', 1)", {}).ok);
        CHECK (u.run ("INSERT OR IGNORE INTO tags (id, name) VALUES (1, 'bright')", {}).ok);
        CHECK (u.run ("INSERT INTO collection_items (collection_id, scope, key, added_at) VALUES (1, 'location', ?, 1)", { loc }).ok);
        CHECK (u.run ("INSERT INTO item_tags (tag_id, scope, key) VALUES (1, 'location', ?)", { loc }).ok);
    }
    std::int64_t locationRows (const std::string& loc)
    {
        auto& u = ud.db();
        return u.scalarInt ("SELECT count(*) FROM location_user WHERE location = ?", { loc }).value_or (-1)
             + u.scalarInt ("SELECT count(*) FROM collection_items WHERE scope = 'location' AND key = ?", { loc }).value_or (-1)
             + u.scalarInt ("SELECT count(*) FROM item_tags WHERE scope = 'location' AND key = ?", { loc }).value_or (-1);
    }
};
} // namespace

// T-ID-1: the same audio in three packs -> one PcmId, three Locations
TEST (Identity, TID1_SameAudioInThreePacksIsOnePcmId)
{
    IdWorld W ("id1");
    for (auto p : { "PackA", "PackB/Sub", "PackC" }) writeFile (W.base / "Src" / p / "hit.wav", "SAME-AUDIO-BYTES");
    writeFile (W.base / "Src" / "PackA" / "other.wav", "OTHER");
    CHECK (W.scan().completed);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(DISTINCT pcm_id) FROM files WHERE rel_path LIKE '%hit.wav'").value_or (-1), 1);
    const auto g = W.idx.exactGroups (true, 100);
    CHECK_EQ (g.size(), (size_t) 1);
    if (! g.empty()) CHECK_EQ (g[0].total, 3);
}

// rename/move inside a root: user data follows, once
TEST (Identity, MoveCarriesLocationDataExactlyOnce)
{
    IdWorld W ("id-move");
    writeFile (W.base / "Src" / "Old" / "snare.wav", "SNARE");
    writeFile (W.base / "Src" / "Old" / "keep.wav", "KEEP");
    CHECK (W.scan().completed);
    W.giveLocationData ("src:Old/snare.wav");
    fsys::create_directories (W.base / "Src" / "New");
    fsys::rename (W.base / "Src" / "Old" / "snare.wav", W.base / "Src" / "New" / "snare-renamed.wav");
    const auto r = W.scan();
    sldt::note ("rescan", "moved=" + std::to_string (r.moved) + " missing=" + std::to_string (r.missing));
    CHECK_EQ (r.moved, 1); CHECK_EQ (r.missing, 1);          // the old row is first missing, then recognised as moved
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM files WHERE rel_path = 'Old/snare.wav' AND state = 'moved'").value_or (-1), 1);
    const auto f = W.follow();
    CHECK_EQ (f.moved, 1); CHECK_EQ (f.offers, 0);
    CHECK_EQ (W.locationRows ("src:Old/snare.wav"), 0);
    CHECK_EQ (W.locationRows ("src:New/snare-renamed.wav"), 3);
    const auto f2 = W.follow();                                 // exactly once
    CHECK_EQ (f2.moved, 0);
    CHECK_EQ (W.locationRows ("src:New/snare-renamed.wav"), 3);
}

// a move ACROSS two source roots on the same volume, whichever root is scanned first
TEST (Identity, MoveAcrossRootsIsRecognisedWhenBothSidesAreKnown)
{
    for (int order = 0; order < 2; ++order)
    {
        IdWorld W ("id-move2-" + std::to_string (order));
        fsys::create_directories (W.base / "Src2");
        CHECK (W.reg.add ("src2", s8 (W.base / "Src2"), fs::RootKind::Source).ok);
        writeFile (W.base / "Src" / "pad.wav", "PAD");
        CHECK (W.scan ("src").completed); CHECK (W.scan ("src2").completed);
        W.giveLocationData ("src:pad.wav");
        fsys::rename (W.base / "Src" / "pad.wav", W.base / "Src2" / "pad.wav");
        const auto a = W.scan (order == 0 ? "src" : "src2");
        const auto b = W.scan (order == 0 ? "src2" : "src");
        sldt::note ("order" + std::to_string (order), "moved " + std::to_string (a.moved) + "+" + std::to_string (b.moved));
        CHECK_EQ (a.moved + b.moved, 1);
        const auto f = W.follow();
        CHECK_EQ (f.moved, 1);
        CHECK_EQ (W.locationRows ("src2:pad.wav"), 3);
        CHECK_EQ (W.locationRows ("src:pad.wav"), 0);
    }
}

// T-ID-2: replacement (new file under the same name) and in-place edit (same file, new bytes): new item, offer
TEST (Identity, TID2_ReplacementIsANewItemAndItsOldDataIsOfferedNotApplied)
{
    IdWorld W ("id2");
    writeFile (W.base / "Src" / "kick.wav", "KICK-V1");
    writeFile (W.base / "Src" / "tom.wav", "TOM-V1");
    CHECK (W.scan().completed);
    W.giveLocationData ("src:kick.wav");
    W.giveLocationData ("src:tom.wav");
    writeFile (W.base / "tmp.bin", "KICK-V2-NEW-RECORDING");          // replaced by a new file (new FsInstanceId)
    fsys::rename (W.base / "tmp.bin", W.base / "Src" / "kick.wav");
    { std::fstream f (W.base / "Src" / "tom.wav", std::ios::in | std::ios::out | std::ios::binary); f.seekp (0); f << "TOM-V2"; }   // edited in place
    const auto r = W.scan();
    CHECK (r.completed);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM index_events WHERE kind = 'replaced'").value_or (-1), 2);
    const auto f = W.follow();
    CHECK_EQ (f.replaced, 2); CHECK_EQ (f.offers, 2);
    CHECK_EQ (W.locationRows ("src:kick.wav"), 0);                     // nothing silently applied to the new content
    CHECK_EQ (W.locationRows ("src:tom.wav"), 0);
    std::vector<store::Row> offers; W.ud.db().query ("SELECT id, location, reason, old_content_hash IS NOT NULL FROM reattach_offers ORDER BY location", {}, offers);
    CHECK_EQ (offers.size(), (size_t) 2);
    // the owner re-attaches one and discards the other
    if (offers.size() == 2)
    {
        CHECK (scan::reattach (W.ud, W.idx, std::get<std::int64_t> (offers[0][0]), true).ok);
        CHECK (scan::reattach (W.ud, W.idx, std::get<std::int64_t> (offers[1][0]), false).ok);
        CHECK_EQ (W.locationRows (std::get<std::string> (offers[0][1])), 3);
        CHECK_EQ (W.locationRows (std::get<std::string> (offers[1][1])), 0);
        CHECK_EQ (W.ud.db().scalarInt ("SELECT count(*) FROM reattach_offers").value_or (-1), 0);
    }
}

TEST (Identity, MoveOntoALocationWithItsOwnDataNeverOverwrites)
{
    IdWorld W ("id-conflict");
    writeFile (W.base / "Src" / "a" / "x.wav", "XXX");
    CHECK (W.scan().completed);
    W.giveLocationData ("src:a/x.wav");
    CHECK (W.ud.db().run ("INSERT INTO location_user (location, favourite, protected, updated_at) VALUES ('src:b/x.wav', 0, 1, 2)", {}).ok);   // the owner already marked the target location
    fsys::create_directories (W.base / "Src" / "b");
    fsys::rename (W.base / "Src" / "a" / "x.wav", W.base / "Src" / "b" / "x.wav");
    CHECK_EQ (W.scan().moved, 1);
    const auto f = W.follow();
    CHECK_EQ (f.conflicts, 1); CHECK_EQ (f.offers, 1);
    CHECK_EQ (W.ud.db().scalarInt ("SELECT favourite FROM location_user WHERE location = 'src:b/x.wav'").value_or (-1), 0);   // untouched
    CHECK_EQ (W.locationRows ("src:a/x.wav"), 0);
    CHECK_EQ (W.ud.db().scalarInt ("SELECT count(*) FROM reattach_offers WHERE reason LIKE 'move_conflict%'").value_or (-1), 1);
}

// T-ID-3 (CI form): the same bytes in two roots -> one PcmId, two FsInstanceIds, two Locations. CI has one volume, so
// "cross-volume" is represented by two roots; the volume field itself is part of FsInstanceId (disclosed).
TEST (Identity, TID3_SameBytesInTwoRootsAreTwoLocationsOnePcmId)
{
    IdWorld W ("id3");
    fsys::create_directories (W.base / "Src2");
    CHECK (W.reg.add ("src2", s8 (W.base / "Src2"), fs::RootKind::Source).ok);
    writeFile (W.base / "Src" / "loop.wav", "LOOP-BYTES");
    writeFile (W.base / "Src2" / "loop copy.wav", "LOOP-BYTES");
    CHECK (W.scan ("src").completed); CHECK (W.scan ("src2").completed);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(DISTINCT pcm_id) FROM files").value_or (-1), 1);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(DISTINCT fs_id_lo || ':' || fs_id_hi || ':' || fs_volume) FROM files").value_or (-1), 2);
    CHECK_EQ (W.idx.db().scalarInt ("SELECT count(*) FROM index_events").value_or (-1), 0);   // copies are not moves
}

// a rebuilt index (it is a cache) never replays or skips events against the authority
TEST (Identity, RebuiltIndexStartsAFreshEventSequence)
{
    IdWorld W ("id-rebuild");
    writeFile (W.base / "Src" / "a.wav", "A");
    CHECK (W.scan().completed);
    W.giveLocationData ("src:a.wav");
    fsys::create_directories (W.base / "Src" / "m");
    fsys::rename (W.base / "Src" / "a.wav", W.base / "Src" / "m" / "a.wav");
    CHECK_EQ (W.scan().moved, 1);
    CHECK_EQ (W.follow().moved, 1);
    // rebuild: a fresh index database
    W.idx.db().close();
    fsys::remove (W.base / "Data" / "index.sqlite");
    for (auto ext : { "-wal", "-shm" }) fsys::remove (W.base / "Data" / (std::string ("index.sqlite") + ext));
    store::Index fresh; CHECK (fresh.open (W.reg, "data").ok);
    scan::Scanner sc2 (fresh, W.reg, W.id);
    CHECK (sc2.scanRoot ("src").completed);
    scan::FollowReport f; CHECK (scan::applyIndexEvents (W.ud, fresh, f).ok);
    CHECK_EQ (f.moved + f.replaced, 0);
    CHECK_EQ (W.locationRows ("src:m/a.wav"), 3);
}
