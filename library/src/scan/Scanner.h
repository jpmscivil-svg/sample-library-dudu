// Sample Library Dudu - L0b scanner (N01 §5): generations, stable identity, bounded pipeline.
//
//  * Source roots are only READ: directories are listed beneath the registered root by handles (fs::listBeneath), links
//    and other non-regular objects are counted and never followed, files are identified by an Identifier (in the
//    product: the scan worker, one deny-write open per file). Nothing in this module can write to a source.
//  * Completion is per DIRECTORY (N01 §5.4). A generation is a pass over one root; every directory of the root gets a
//    scan_dirs row in it (pending -> done | unreadable | gone). A file is "missing" only when its directory was fully
//    enumerated in that generation and the file was absent; an unreadable directory keeps every previous row; an
//    offline root is not touched at all.
//  * Bounded: files are identified in chunks of at most batchSize (by at most `threads` concurrent identifications) and
//    each chunk is committed in ONE transaction. A killed or cancelled scan resumes the open generation: a directory
//    stays pending until all its files are committed, and files already committed in the open generation with the same
//    metadata are not identified again.
//  * Validity (N11/N12 G1b entry constraint): an identification result is committed as verified only if it is bound to
//    exactly the file the scanner asked for (same FsInstanceId, size, LastWrite as listed) and the reader reports it
//    stable. Anything else is recorded as unverified (state unstable/busy/unsupported/failed) with no content identity.
#pragma once
#include "fs/SafeWriter.h"
#include "store/Stores.h"
#include <atomic>
#include <functional>
#include <set>

namespace sld::scan
{
struct IdentifyRequest
{
    std::string rootId, rootPath, rel;
    fs::FileIdentity rootIdentity;
    fs::DirEntry listed;            // what the directory listing reported (the binding the result must match)
};

struct IdentifyResult
{
    enum Status { Ok, Unstable, Busy, Unsupported, Failed, Quarantined, Missing } status = Failed;
    std::string contentHash, pcmId, format, factsJson, detail;
    fs::FileIdentity id;            // as read through the handle that produced the hashes
    std::uint64_t size = 0;
    std::int64_t mtimeNs = 0, ctimeNs = 0;   // ctimeNs: 0 when the identifier does not report it
    std::uint64_t links = 1;        // hard links (names) of the file; > 1: another name of a file, never a move target
    bool stable = false;
};

// Must be safe to call from several threads at once.
class Identifier
{
public:
    virtual ~Identifier() = default;
    virtual IdentifyResult identify (const IdentifyRequest& req) = 0;
};

struct ScanOptions
{
    int threads = 2;                                    // concurrent identifications (product: the scan worker count)
    std::size_t batchSize = 256;                        // files per committed transaction
    bool verify = false;                                // re-identify files whose metadata did not change (verify scan)
    std::set<std::string> extensions { ".wav", ".wave", ".aif", ".aiff", ".aifc", ".flac" };   // lower case
    std::size_t maxEntriesPerDir = 1000000;
    // test-only: called at named points of the scan (T-L09 kill harness); never set in the product
    std::function<void (const char* point)> testPoint;
    const std::atomic<bool>* externalCancel = nullptr;   // N20 R1-12: a cancel that outlives one root (set by the caller)
};

struct ScanReport
{
    bool completed = false, offline = false, cancelled = false;
    std::string error;                                  // store failure (the scan stops; nothing uncommitted is claimed)
    std::int64_t generation = 0;
    std::int64_t dirs = 0, unreadableDirs = 0, goneDirs = 0;
    std::int64_t files = 0, identified = 0, unchanged = 0, missing = 0, moved = 0;
    std::int64_t unstable = 0, busy = 0, unsupported = 0, failed = 0, quarantined = 0;
    std::int64_t links = 0, others = 0, skippedNames = 0;
};

struct Progress { std::int64_t dirsDone = 0, dirsPending = 0, filesDone = 0; std::string currentDir; };

class Scanner
{
public:
    Scanner (store::Index& index, const fs::RootRegistry& reg, Identifier& identifier) : idx_ (index), reg_ (reg), id_ (identifier) {}
    ScanReport scanRoot (const std::string& rootId, const ScanOptions& opt = {});
    void cancel() { cancel_.store (true); }             // signalled at once; the scan stops after the current chunk
    std::function<void (const Progress&)> onProgress;   // called from the scanning thread

private:
    store::Index& idx_;
    const fs::RootRegistry& reg_;
    Identifier& id_;
    std::atomic<bool> cancel_ { false };
};

// a deterministic canonical text of the scan state of one root (tests: resume == uninterrupted, T-GEN-1). Without
// fsMeta the FsInstanceId / LastWrite / ChangeTime columns are left out (a copied tree has other identities).
std::string stateDigest (store::Index& index, const std::string& rootId, bool fsMeta = true);
} // namespace sld::scan
