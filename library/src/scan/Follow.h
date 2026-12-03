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
#include <string>
#include "store/Stores.h"

namespace sld::scan
{
struct FollowReport { int moved = 0, replaced = 0, offers = 0, conflicts = 0; std::string error; };   // error: N20 R20-01 (not applied; retried next time)
store::DbResult applyIndexEvents (store::UserData& ud, store::Index& idx, FollowReport& out);
// re-attachment: restore the offered data at its location (refused if the location now has its own data) or discard it
// N20 R8-03: the index is consulted so that an offer is applied only onto the file it was made for
store::DbResult reattach (store::UserData& ud, store::Index& idx, std::int64_t offerId, bool accept);
} // namespace sld::scan
