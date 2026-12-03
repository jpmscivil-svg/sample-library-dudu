// L0b WP3 (N01 §5.2): applies the index's identity events to the user-data AUTHORITY, exactly once.
//  * moved:    location-scoped user data ("<root>:<rel>" in location_user, collection_items, item_tags) follows the item
//              to its new Location. If the new Location already has location-scoped data of its own, nothing is
//              overwritten: the moving data becomes a re-attachment offer (reason move_conflict).
//  * replaced: the location-scoped data at that Location belongs to the OLD item. It is taken off the Location
//              (complete, as JSON) into a re-attachment offer; it is never applied to the new content silently.
//  * PcmId-scoped data (item_user, pcm-scope tags/collections) needs nothing: it follows the audio by definition.
// The last applied event id is stored in the SAME user-data transaction (settings 'index_events_applied'), so a crash
// between the two databases can neither lose nor repeat an event. If the index is rebuilt (a cache), its event ids
// restart: the counter is reset when the index identity changes (meta 'index_instance').
#pragma once
#include <functional>
#include <string>
#include "store/Stores.h"

namespace sld::scan
{
struct FollowReport
{
    int moved = 0, replaced = 0, offers = 0, conflicts = 0;
    std::string error;                                   // N20 R20-01 (not applied; retried next time)
    // N20 bounded saves (design v2 4.2)
    bool cancelled = false;                              // stopped between two batches (resumes where it stopped)
    std::int64_t applied = 0;                            // events applied by this call
    int batches = 0, replans = 0;
    std::string note;                                    // e.g. a progress record of a rebuilt index was dropped
};
// N20 bounded saves (design v2 4.2): the events are applied in BOUNDED BATCHES, each one user-data transaction (~targetMs
// of work). A scan's events are one unit (a maximal run of consecutive events of one scan); within it the phases are kept
// (replaced -> ambiguous -> moves) and moves are applied in CLOSED COMPONENTS (moves that share a location - swaps,
// chains - are never split). Every batch commits its durable cursor (settings 'index_events_progress') with its changes;
// the unit's last batch moves the exactly-once marker. An interruption at any point resumes from the last committed batch.
struct ApplyControl
{
    std::function<bool()> cancelled;                                   // checked between batches
    std::function<void (std::int64_t done, std::int64_t total)> progress;  // after each committed batch
    int targetMs = 25;                                                 // work per batch (the commit itself excluded; N20: 25 ms keeps a UI
                                                                       // edit's wait (work + commit) under ~100 ms at p95 on a loaded 2-core machine)
    int fixedBatch = 0;                                                // tests: a fixed batch size (events / moves)
    std::function<void (const char* point)> at;                        // tests: named points (kill / fault injection)
    std::function<void (char phase)> phase;                            // after each batch: 'R'/'A'/'M' of the unit in progress, 0 = none
};
store::DbResult applyIndexEvents (store::UserData& ud, store::Db& index, FollowReport& out, const ApplyControl& ctl);
// the synchronous form (tests, CLI, start-up): all batches until nothing is pending
store::DbResult applyIndexEvents (store::UserData& ud, store::Index& idx, FollowReport& out);
// the index's identity (meta 'index_instance'), created once per index database
store::DbResult ensureIndexInstance (store::Index& idx);
// N20 design v2 4.5: the unit in progress, if any ("" if none): "<applied> of <events in the unit>"
struct ApplyProgress { bool inProgress = false; std::int64_t lo = 0, hi = 0; std::string phase; std::int64_t pos = 0; };
store::DbResult applyProgress (store::UserData& ud, ApplyProgress& out);
// re-attachment: restore the offered data at its location (refused if the location now has its own data) or discard it
// N20 R8-03: the index is consulted so that an offer is applied only onto the file it was made for
store::DbResult reattach (store::UserData& ud, store::Index& idx, std::int64_t offerId, bool accept);
} // namespace sld::scan
