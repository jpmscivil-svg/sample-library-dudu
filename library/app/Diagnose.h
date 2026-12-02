// N19 §6 E - startup availability: a READ-ONLY diagnostic of a data folder, and a recovery that restores a verified
// backup into a NEW data folder. Neither writes anything into the folder it examines.
//   SampleLibraryDudu --diagnose <data folder>                 -> JSON report + plain advice (exit 0 healthy, 1 not)
//   SampleLibraryDudu --recover <backup.json> <new data folder> -> restores user data; the index is rebuilt by indexing
// The diagnostic reads the stores through the bootstrap snapshot (no SQLite file is opened for writing, no -shm or
// -journal is created), lists leftovers without touching them, and verifies the newest backups by restoring each into
// a throw-away folder under the system temp directory (never inside the data folder).
// Recovery never grants authority by itself: restored roots are re-registered on first open only if their saved
// identities match; anything else stays offline/unavailable as usual.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sld::app
{
struct Diagnosis
{
    bool healthy = false;                  // both stores readable, consistent and in WAL mode; nothing ambiguous
    bool inUse = false;                    // a running session holds the stores (Windows sharing): nothing was judged
    std::string json;                      // full report
    std::vector<std::string> advice;       // plain instructions for the owner, in order
};
Diagnosis diagnose (const std::string& dataDir, int verifyBackups = 3);

struct RecoverResult { bool ok = false; std::string error, detail; std::int64_t rows = 0; };
RecoverResult recoverInto (const std::string& backupFile, const std::string& newDataDir);
} // namespace sld::app
