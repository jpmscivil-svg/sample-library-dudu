#pragma once
// N20 R14: ONE registration of the saved roots, shared by a session start (AppModel::open) and --diagnose (on a scratch
// registry), so the diagnostic can never call "healthy" a library the app refuses to open.
#include "AppModel.h"
#include "fs/SafeWriter.h"
#include "store/Db.h"
#include <string>
#include <vector>

namespace sld::app
{
fs::RootKind rootKindFrom (const std::string& kindName);
// rows: id, path, kind, fs_volume, fs_id_hi, fs_id_lo (identity columns NULL when not recorded). Protected kinds are
// registered first. Returns false (with `error`) only where protection cannot be established - the session must not
// start. Roots that are not used this session are listed in `notUsed` with their state. Reads only.
bool registerSavedRoots (fs::RootRegistry& reg, std::vector<store::Row> rows, std::vector<RootRow>& notUsed, std::string& error);
} // namespace sld::app
