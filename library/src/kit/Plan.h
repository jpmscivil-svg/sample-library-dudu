// L0c C6: a grouping plan (organise::KitPlan) materialised into a Kit Builder draft, and MIDI profiles (RA1 RM-4).
//  * Materialise: every layer's file is re-identified by a worker (the C2 pad-assignment rule) and must still be the
//    audio the plan was made from; pads become draft pads (one undo step each), within the draft's limits. Anything not
//    placed is reported.
//  * Profiles: a profile binds ROLES to notes. The 12 built-in profiles come from the pinned core's built-in maps; the
//    .dudumap a profile produces for a kit is the core's own midiMapToJson output (byte-identical). Applying a profile
//    changes NOTES ONLY. Pitched-key pads are never re-noted by a role swap (reported). Two pads with one role are a
//    conflict for the owner (the first keeps the binding, the others are reported unchanged). ByPadName is only a
//    labelled fallback when a pad has no role.
#pragma once
#include "kit/Draft.h"
#include "kit/Export.h"
#include <atomic>
#include <set>
#include "organise/Group.h"
#include "worker/WorkerHost.h"
#include "sd/Presets.h"
#include <map>
#include <string>
#include <vector>

namespace sld::kit
{
struct MaterialiseReport { int pads = 0, layers = 0; std::vector<DraftIssue> issues; };
// items[i].rel is relative to root `rootId`. Pads go to draft pads 0.. in plan order (pitched pads keep their key as note).
MaterialiseReport materialise (Draft& d, const organise::KitPlan& plan, const std::vector<organise::GroupItem>& items, const std::string& rootId,
                               worker::WorkerPool& pool, const fs::RootRegistry& reg, int firstPad = 0);
// the same in two steps (B2-16): the worker re-identification off the message thread, then the draft edits on it
struct LayerIds { std::vector<std::vector<SampleIdentity>> perPad; bool cancelled = false; };
LayerIds identifyPlan (const organise::KitPlan& plan, const std::vector<organise::GroupItem>& items, const std::string& rootId,
                       worker::WorkerPool& pool, const fs::RootRegistry& reg, const std::atomic<bool>* cancel = nullptr);
MaterialiseReport applyPlan (Draft& d, const organise::KitPlan& plan, const std::vector<organise::GroupItem>& items, const std::string& rootId,
                             const fs::RootRegistry& reg, const LayerIds& ids, int firstPad = 0);

struct Profile
{
    std::string name, source;                                  // source: "builtin:<id>" or "user"
    std::map<std::string, std::vector<sd::NoteMap>> byRole;    // role -> notes
};
std::vector<std::string> builtinProfileIds();
bool builtinProfile (const std::string& id, Profile& out);
struct ProfileReport { std::vector<DraftIssue> unassigned, conflicts, pitchedKept, byNameFallback; };
// The pads' roles: from the draft's library entries (layer 0's role), else empty.
std::map<int, std::string> padRoles (const Draft& d);
// notes only; returns the .dudumap of the result (core midiMapToJson of the pads the profile bound)
sd::Kit applyProfile (const sd::Kit& kit, const Profile& p, const std::map<int, std::string>& roles, const std::set<int>& pitchedPads,
                      ProfileReport& report, std::string& dudumapJson);
// user data (profiles table): role bindings + the .dudumap it was made from
bool saveProfile (store::UserData& ud, const Profile& p, const std::string& dudumapJson, std::string& error);
bool loadProfile (store::UserData& ud, const std::string& name, Profile& out, std::string& error);
} // namespace sld::kit
