// Sample Library Dudu - filesystem boundary (N01 §4, SLD-G0b-002, G0-ter correction 3).
// Every byte the library writes goes through this module. Source and protected roots can never be written:
//  - writable roots (data, assets, export) must be disjoint from every source/protected root (checked by identity,
//    not by path text, at registration and again before each write);
//  - writes walk the path component by component relative to an OPEN root handle, refusing symlinks, junctions,
//    mount points, alternate data streams, '..', device names and 8.3-style aliases;
//  - new files are created exclusively and published without replace; an existing target is never overwritten;
//  - only the data root may replace its own files (settings/DB backups), and never a file with more than one link.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <map>
#include <mutex>
#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

namespace sld::fs
{
enum class RootKind { Source, Protected, Data, Assets, Export };
const char* toString (RootKind);
inline bool isWritable (RootKind k) { return k == RootKind::Data || k == RootKind::Assets || k == RootKind::Export; }

// Stable identity of a directory or file: volume + file id (Windows: volume serial + 128-bit file id; POSIX: dev+ino).
struct FileIdentity
{
    std::uint64_t volume = 0, idHigh = 0, idLow = 0;
    bool operator== (const FileIdentity& o) const { return volume == o.volume && idHigh == o.idHigh && idLow == o.idLow; }
    bool operator!= (const FileIdentity& o) const { return ! (*this == o); }
};

struct Root
{
    std::string id;            // stable id chosen by the library (never written into the root)
    std::string path;          // as registered (UTF-8)
    RootKind kind = RootKind::Source;
    FileIdentity identity;     // captured at registration; a swapped root (different identity) is refused
    std::string volumeGuid;    // N20 R1-08 (Windows): \\?\Volume{...}\ of the volume holding the root; "" elsewhere/unknown
    // N20 R15-01 (offline roots only): a protected root REPLACED BY A LINK - the folder the link leads to is protected
    // as resolved NOW, at every check (a target that appears later, e.g. a drive connected after start, is covered)
    bool followLink = false;
};
// N20 R1-08: the volume GUID path of the volume holding `path` (Windows); "" when unknown or on POSIX. A sector clone
// keeps the volume serial number and file ids but is mounted under another volume GUID.
std::string volumeGuidOf (const std::string& path);

struct Status
{
    bool ok = true;
    std::string error;                      // stable code, e.g. "not_disjoint", "reparse_point", "exists"
    std::string detail;
    static Status good() { return {}; }
    static Status fail (std::string code, std::string d = {}) { Status s; s.ok = false; s.error = std::move (code); s.detail = std::move (d); return s; }
};

// Validates a relative path ("a/b/c.wav"); returns the components or an error. Pure function, no I/O.
// N19 §6 D: a WRITABLE root (data, assets, export) must be on a supported local volume, checked before anything is
// created in it. Windows: NTFS only, with named streams, persistent ACLs, open-by-id and 128-bit file ids; network
// volumes, cloud-sync folders (OneDrive) and placeholder/offline/reparse ancestors are refused. POSIX (CI only): FAT,
// exFAT, NFS, SMB/CIFS and FUSE are refused. The path must exist. detail carries the file-system name.
Status checkWritableVolume (const std::string& path);
// test hook: when set, replaces the file-system name the check sees (lets CI prove the refusal happens first)
extern std::function<std::string (const std::string&)> testVolumeName;
// Strict UTF-8: no overlongs, no surrogates, nothing above U+10FFFF.
bool validUtf8 (const std::string& s);
Status splitRelativePath (const std::string& rel, std::vector<std::string>& outComponents);

struct Root;
// N20 R18-01: roots are handed out as COPIES the caller owns (never pointers into the registry's storage, which a root
// change on another thread may reallocate)
using RootPtr = std::shared_ptr<const Root>;
// Where a file really is: opened without following a final link, final path and identity taken from the HANDLE, and the
// registered roots among its ancestors found by identity (innermost first). A string-prefix check is never used.
struct Located
{
    Status status;
    RootPtr root;                           // innermost registered root containing the file (null: outside every root)
    std::vector<RootPtr> chain;             // every registered root containing it, innermost first
    std::string finalPath;                  // display path from the handle
    FileIdentity identity;
    std::uint64_t size = 0;
    std::uint32_t links = 0;
};

class RootRegistry
{
public:
    // N20 R17-02 / R17 (b): the registry is SHARED by the UI thread (root changes) and background threads (scan, worker
    // spawn: revalidate / isProtected / locate). Every public call holds one plain mutex for its (short) duration - not a
    // reader/writer lock, whose reader preference could starve the UI thread's root changes behind busy checks. Pointers
    // N20 R18-01: find() / roots() / offline() / locate() hand out COPIES, never pointers into the registry.
    RootRegistry() = default;
    RootRegistry (const RootRegistry& o) { std::lock_guard<std::mutex> l (o.mu_.m); roots_ = o.roots_; offline_ = o.offline_; seen_ = o.seen_; }
    RootRegistry& operator= (const RootRegistry& o)
    {
        if (this == &o) return *this;
        RootRegistry c (o);
        std::lock_guard<std::mutex> l (mu_.m); roots_ = std::move (c.roots_); offline_ = std::move (c.offline_); seen_ = c.seen_;
        return *this;
    }
    // Opens the directory (no-follow), captures its identity and checks disjointness against all roots of the opposite
    // class (writable vs source/protected). Fails if the path is a link/reparse point or not a directory.
    Status add (const std::string& id, const std::string& path, RootKind kind);
    RootPtr find (const std::string& id) const;                                   // a copy (N20 R18-01)
    std::vector<Root> roots() const { std::lock_guard<std::mutex> l (mu_.m); return roots_; }   // a copy (N20 R18-01)
    // Re-checks every root: identity unchanged and writable roots still disjoint (run at start and before writes).
    Status revalidate() const;
    Located locate (const std::string& filePath) const;
    // Removes a root again (e.g. its record could not be saved: N09 SLD-G1a-003).
    void remove (const std::string& id);
    // A saved SOURCE/PROTECTED root whose folder is not available now (offline drive). Its recorded identity still
    // protects it: no writable root may be registered inside it if it reappears under another path.
    // N11 SLD-G1a-017: the identity is ALWAYS kept (protection never lost); the call fails when an already registered
    // writable root lies inside it, and callers must then fail closed.
    Status addOffline (const std::string& id, const std::string& path, RootKind kind, const FileIdentity& identity);
    // N20 R15-01: a protected root whose saved path now holds a link: protects whatever the path leads to, re-resolved at
    // every check (and, by path text, everything at or below that path)
    Status addOfflineLink (const std::string& id, const std::string& path, RootKind kind);
    std::vector<Root> offline() const { std::lock_guard<std::mutex> l (mu_.m); return offline_; }   // a copy (N20 R18-01)
    // N20 R13-01/R14-04: a NEW source must not lie inside or around a registered export/assets root whose folder has gone
    // (path text). Not part of add(): saved roots are never refused for it.
    Status checkNewSource (const std::string& path) const;
    // L0b T-ID-4: an offline saved root has come back under ANOTHER path (relabelled drive: same identity). It is
    // registered again under its own id at the new path, only if the folder there has exactly the saved identity.
    Status promoteOffline (const std::string& id, const std::string& newPath);
    // N11 SLD-G1a-017: one authoritative protection set - every online source/protected root plus every offline or
    // replaced identity. SafeWriter refuses to enter (or create inside) a directory with a protected identity, wherever
    // it now sits, including the ancestors of a writable root.
    bool isProtected (const FileIdentity& id) const;

    // N20 R16-03: identities followLink entries resolved to this session (own lock: recorded during shared-locked checks)
    struct Seen
    {
        mutable std::mutex m; std::vector<FileIdentity> v;
        Seen() = default;
        Seen (const Seen& o) : v (o.copy()) {}
        Seen& operator= (const Seen& o) { if (this != &o) { auto c = o.copy(); std::lock_guard<std::mutex> g (m); v = std::move (c); } return *this; }
        std::vector<FileIdentity> copy() const { std::lock_guard<std::mutex> g (m); return v; }
        void add (const FileIdentity& id) { std::lock_guard<std::mutex> g (m); if (std::find (v.begin(), v.end(), id) == v.end()) v.push_back (id); }
        bool has (const FileIdentity& id) const { std::lock_guard<std::mutex> g (m); return std::find (v.begin(), v.end(), id) != v.end(); }
    };

private:
    Status addUnlocked (const std::string& id, const std::string& path, RootKind kind);
    struct Lock { mutable std::mutex m; Lock() = default; Lock (const Lock&) {} Lock& operator= (const Lock&) { return *this; } };
    std::vector<Root> roots_;
    std::vector<Root> offline_;
    mutable Seen seen_;
    Lock mu_;
};

// Supplies the bytes of a new file: fills buf (capacity cap) and returns the count, 0 at the end, -1 on a read error.
using Producer = std::function<long long (std::uint8_t* buf, size_t cap)>;
Producer vectorProducer (const std::vector<std::uint8_t>& bytes);

struct WriteResult
{
    Status status;
    std::string finalRelPath;
    FileIdentity identity;
    std::uint64_t bytes = 0;
    std::string sha256Hex;      // hash of the bytes read back from disk after fsync
    std::int64_t born = 0;      // creation instant read from the created file's own handle (0 = unavailable)
};

// Holds a directory under a writable root for as long as it lives (N09 SLD-G1a-003, used for the stores).
// Windows: the directory, the path to it and the root's ancestors are open WITHOUT FILE_SHARE_DELETE, so none of them
// can be moved or renamed. POSIX: cannot lock; stillValid() re-proves the location (real parent chain to the root and
// the path still naming the same directory) and callers check it after every write phase.
class DirLock
{
public:
    ~DirLock();
    Status status;
    FileIdentity identity;
    std::string absPath;
    bool stillValid() const;
private:
    friend class SafeWriter;
    DirLock() = default;
    FileIdentity rootId_;
    std::vector<void*> handles_;   // Windows HANDLEs
    int fd_ = -1;                  // POSIX directory fd
};

class SafeWriter
{
public:
    explicit SafeWriter (const RootRegistry& reg) : reg_ (reg) {}

    // Create a NEW file under a writable root. Missing directories are created (also handle-relative).
    // The content is written to an exclusive temp file, flushed, read back and hashed, then published WITHOUT replace.
    // If the target exists -> Status "exists" and nothing is changed.
    WriteResult createNew (const std::string& rootId, const std::string& relPath, const std::vector<std::uint8_t>& bytes) const;

    // Streaming variant (exports, assets): the bytes come from `p`. If expectSha is set, the written content must have
    // that SHA-256 (e.g. the ContentHash recorded for a sample) or nothing is published ("content_mismatch").
    WriteResult createNewStream (const std::string& rootId, const std::string& relPath, const Producer& p, const std::string& expectSha = {}) const;
    // Replace a library-owned file inside the DATA root only (settings, backups). Refuses targets with link count > 1
    // or that are links/reparse points. Atomic replace.
    WriteResult replaceOwn (const std::string& rootId, const std::string& relPath, const std::vector<std::uint8_t>& bytes) const;
    WriteResult replaceOwnStream (const std::string& rootId, const std::string& relPath, const Producer& p) const;   // L0c C9: same, streamed

    // ---- owned directories (N09 SLD-G1a-002 / -011)
    // Creates a NEW directory (it must not exist) under a writable root, handle-relative, refusing links on the way.
    // lowIntegrityLabel (Windows): the Low mandatory label is applied through the verified handle, never by name.
    // A private directory also holds an ownership marker (".sld-owned", random token): identities alone can be reused
    // after deletion on POSIX file systems (same inode number), so removal requires identity AND token.
    struct DirResult { Status status; std::string absPath; FileIdentity identity; std::string token; };
    DirResult makePrivateDir (const std::string& rootId, const std::string& relPath, bool lowIntegrityLabel = false) const;
    // Deletes what WE created in an owned directory (identity `expected` + marker token): only ledger entries whose
    // identity still matches are removed; unknown content is retained and reported (foreign_residue_retained).
    Status removeOwnedTree (const std::string& rootId, const std::string& relPath, const FileIdentity& expected, const std::string& token) const;
    // Renames an owned file or directory inside one writable root, never replacing: used to publish a fully verified
    // staging folder or file in one step. `expected` must be the identity of `fromRel`.
    Status publishOwned (const std::string& rootId, const std::string& fromRel, const std::string& toRel, const FileIdentity& expected) const;
    // Locks (Windows) / pins (POSIX) a directory under a writable root; relDir "" = the root itself.
    std::unique_ptr<DirLock> lockDirectory (const std::string& rootId, const std::string& relDir) const;
    // Identity of an existing entry under a root (no links followed).
    Status identityOf (const std::string& rootId, const std::string& relPath, FileIdentity& out) const;

    // N15 SLD-G1a-021 / N17 SLD-G1a-023: positive ownership. Cleanup and publication act ONLY on objects in the
    // ownership ledger of the owned directory: objects this SafeWriter created EXCLUSIVELY inside it (files, and
    // directories this very call created), recorded at creation with the identity and creation instant read through the
    // creating handle. There is NO other way into the ledger (the former post-hoc claim of named outputs is removed:
    // a known name is not a known creating event). Anything else - whatever its name, size or timestamps - is unknown:
    // retained, never descended into, and reported. A record without a creation instant never matches (identity reuse
    // cannot be excluded). The ledger lives in memory for the session; an owned directory without a ledger (e.g. after
    // a crash) is never cleaned automatically.

    // Test hook: called between temp creation and publish, to inject races (e.g. a concurrent creator); also
    // "publish_validated" after a publication was validated and before it is renamed, and "published" right after the
    // rename, before the destination is re-validated. Not for production use.
    std::function<void (const std::string& stage)> testHook;

    // an ownership record is the object's identity PLUS its creation instant, both read through the handle of the object
    // the app created: a later object that reuses the same identity number (POSIX inode reuse) never matches it
    // N18: a file record also holds the SHA-256 of the bytes the app wrote (read back after fsync); publication
    // re-hashes every published file at its destination and moves the publication back if any differs
    struct OwnedEntry { FileIdentity id; bool dir = false; std::int64_t born = 0; std::string sha; };
    // N18 (ADV18-1): the owned folder's own creation instant is part of its record too
    struct Ledger { std::string rootId, rel; FileIdentity owned; std::int64_t ownedBorn = 0; std::map<std::string, OwnedEntry> entries; };
    struct CreatedDir { std::string rel; FileIdentity id; std::int64_t born = 0; };

private:
    const RootRegistry& reg_;
    mutable std::mutex ledgerMu_;
    mutable std::vector<Ledger> ledgers_;
    void openLedger (const std::string& rootId, const std::string& rel, const FileIdentity& owned, std::int64_t ownedBorn) const;
    void recordCreated (const std::string& rootId, const std::string& rel, const FileIdentity& id, bool dir, std::int64_t born, const std::string& sha = {}) const;
    void recordWrite (const std::string& rootId, const WriteResult& r, const std::vector<CreatedDir>& dirs) const;
    // copy of the ledger of `rel` (whole owned dir) or of the ledger containing it; prefix = rel inside the owned dir
    bool findLedger (const std::string& rootId, const std::string& rel, Ledger& out, std::string& inside) const;
    void ledgerMoved (const std::string& rootId, const std::string& fromRel, const std::string& toRel, const Ledger& l, const std::string& inside) const;
    void dropLedger (const std::string& rootId, const FileIdentity& owned) const;
};

std::string sha256Hex (const std::vector<std::uint8_t>& data);

// N09 SLD-G1a-008: read-only open of rootPath/rel BENEATH a root, by handles: the root must have `rootId`; every
// component is opened relative to its parent without following links (a link anywhere fails); the file is opened
// deny-write (Windows: FILE_SHARE_READ only). error: "busy" | "missing" | "link" | "not_regular" | "root_swapped" | ...
struct ReadHandle
{
    Status status;
    std::intptr_t native = -1;     // Windows HANDLE / POSIX fd; close with closeReadHandle
    FileIdentity identity;
};
// L0b (N01 §5): a READ-ONLY listing of one directory beneath a registered root, walked by handles (no component may be a
// link/reparse point; the root must still have its registered identity). Entries are reported as found, links and other
// non-regular objects included (kind Link/Other: never followed). Nothing is opened for writing. relDir "" = the root.
struct DirEntry
{
    enum Kind { File, Dir, Link, Other } kind = Other;
    std::string name;
    bool badName = false;          // the on-disk name has no exact UTF-8 form (Windows: unpaired surrogate; POSIX: invalid
                                   // UTF-8). Such an entry is never addressed by a substituted name: callers skip it.
    FileIdentity id;               // Windows: volume serial + 128-bit file id (weakId: 64-bit fallback); POSIX: dev + ino
    bool weakId = false;
    std::uint64_t size = 0;
    std::int64_t mtimeNs = 0, ctimeNs = 0;   // ns since the Unix epoch (LastWrite / ChangeTime; POSIX mtime / ctime)
};
struct DirListing
{
    Status status;                 // "missing", "link", "root_unavailable", "root_swapped", "too_many_entries", "list_failed"
    FileIdentity dirId;
    std::vector<DirEntry> entries;
};
DirListing listBeneath (const std::string& rootPath, const FileIdentity& rootId, const std::string& relDir, std::size_t maxEntries = 1000000);

// allowRename (Windows): FILE_SHARE_DELETE is added so the app can rename the file it holds (publication) while
// writes stay denied; never used for source roots.
ReadHandle openReadBeneath (const std::string& rootPath, const FileIdentity& rootId, const std::string& rel, bool allowRename = false);
void closeReadHandle (ReadHandle& h);

// True if directory `path` is `container` or lies inside it, decided by IDENTITY along the real ancestor chain (links,
// junctions and subst drives resolve to the real location). Used e.g. to keep the assets root out of the app folder.
bool insideByIdentity (const std::string& path, const std::string& container);
// N20 R2-03: is `path` (or a folder above it) the folder with this identity - wherever that folder is now
bool insideIdentity (const std::string& path, const FileIdentity& container);
// N20 R3-07 / R4-02: true only if directory `path` is not reached through a final link (symlink, junction, directory
// link) and its WHOLE ancestor chain up to the volume root could be opened. Callers that must PROVE a location (recover:
// "not inside a saved root") fail closed on false.
bool identityChainProven (const std::string& path, bool parentOfNewFolder = false);   // N20 R12-04
// N20 R14-02: the identity of the folder `path` leads to, FOLLOWING a final link/junction (protection only - never used
// to register or write)
bool resolvedIdentity (const std::string& path, FileIdentity& out);
// N20 R15-02: true if `path` itself (its final component) is a link/junction; `target` = where it leads ("" if dangling)
bool linkTarget (const std::string& path, std::string& target);
// N20 R17-01: where `path` leads AS TEXT through every link on it, a dangling one included; true if a link was followed
bool linkTextResolution (const std::string& path, std::string& out);
} // namespace sld::fs
