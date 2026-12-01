#include "SafeWriter.h"
#include <cstring>
#include <memory>
#include "sd/Sha256.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <random>

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <winternl.h>
#else
 #include <cerrno>
 #include <climits>
 #include <cstdio>
 #include <fcntl.h>
 #include <sys/stat.h>
 #include <unistd.h>
 #if defined(__linux__)
  #include <sys/syscall.h>
 #endif
#endif

namespace sld::fs
{
Producer vectorProducer (const std::vector<std::uint8_t>& bytes)
{
    auto off = std::make_shared<size_t> (0);
    return [&bytes, off] (std::uint8_t* buf, size_t cap) -> long long
    {
        const size_t n = std::min (cap, bytes.size() - *off);
        if (n) std::memcpy (buf, bytes.data() + *off, n);
        *off += n; return (long long) n;
    };
}

const char* toString (RootKind k)
{
    switch (k)
    {
        case RootKind::Source: return "source";
        case RootKind::Protected: return "protected";
        case RootKind::Data: return "data";
        case RootKind::Assets: return "assets";
        case RootKind::Export: return "export";
    }
    return "?";
}

std::string sha256Hex (const std::vector<std::uint8_t>& data)
{
    sd::Sha256 h; h.update (data.data(), data.size()); return h.finishHex();
}

// ---------------------------------------------------------------- path rules (platform independent, conservative)
static bool isReservedDeviceName (std::string n)
{
    const auto dot = n.find ('.');
    if (dot != std::string::npos) n = n.substr (0, dot);
    std::transform (n.begin(), n.end(), n.begin(), [] (unsigned char c) { return (char) std::toupper (c); });
    static const char* names[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    for (auto* r : names) if (n == r) return true;
    if (n.size() == 4 && (n.rfind ("COM", 0) == 0 || n.rfind ("LPT", 0) == 0) && std::isdigit ((unsigned char) n[3])) return true;
    return false;
}

static bool looksLike83Alias (const std::string& n)
{
    // e.g. "PROGRA~1", "SAMPLE~2.WAV": refuse, because an 8.3 alias can name a different long-named entry
    const auto tilde = n.find ('~');
    if (tilde == std::string::npos || tilde == 0 || tilde > 6) return false;
    size_t i = tilde + 1; bool digit = false;
    while (i < n.size() && std::isdigit ((unsigned char) n[i])) { ++i; digit = true; }
    return digit && (i == n.size() || n[i] == '.');
}

Status splitRelativePath (const std::string& rel, std::vector<std::string>& out)
{
    out.clear();
    if (rel.empty()) return Status::fail ("bad_path", "empty");
    if (rel[0] == '/' || rel[0] == '\\' || (rel.size() > 1 && rel[1] == ':')) return Status::fail ("bad_path", "absolute: " + rel);
    std::string cur;
    auto flush = [&] () -> Status {
        if (cur.empty()) return Status::fail ("bad_path", "empty component in " + rel);
        if (cur == "." || cur == "..") return Status::fail ("bad_path", "dot component in " + rel);
        if (cur.find (':') != std::string::npos) return Status::fail ("bad_path", "stream/drive syntax in " + rel);
        for (unsigned char c : cur)
            if (c < 0x20 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') return Status::fail ("bad_path", "invalid char in " + rel);
        if (cur.back() == '.' || cur.back() == ' ') return Status::fail ("bad_path", "trailing dot/space in " + rel);
        if (isReservedDeviceName (cur)) return Status::fail ("bad_path", "device name " + cur);
        if (looksLike83Alias (cur)) return Status::fail ("bad_path", "8.3 alias " + cur);
        if (cur.size() > 255) return Status::fail ("bad_path", "component too long");
        out.push_back (cur); cur.clear(); return Status::good();
    };
    for (char c : rel)
    {
        if (c == '/' || c == '\\') { auto s = flush(); if (! s.ok) return s; }
        else cur += c;
    }
    auto s = flush(); if (! s.ok) return s;
    if (out.size() > 64) return Status::fail ("bad_path", "too deep");
    return Status::good();
}

static std::string randomToken()
{
    static std::atomic<std::uint64_t> counter { 0 };
    std::random_device rd;
    const std::uint64_t v = ((std::uint64_t) rd() << 32) ^ rd() ^ (counter.fetch_add (1) * 0x9E3779B97F4A7C15ull);
    char buf[17]; std::snprintf (buf, sizeof buf, "%016llx", (unsigned long long) v); return buf;
}

#if defined(_WIN32)
// ================================================================ Windows implementation (handle-relative NT calls)
namespace
{
std::string narrowW (const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte (CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string out ((size_t) (n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte (CP_UTF8, 0, w.data(), (int) w.size(), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring widen (const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar (CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w ((size_t) std::max (n, 0), L'\0');
    if (n > 0) MultiByteToWideChar (CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), w.data(), n);
    return w;
}

struct Handle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle (HANDLE x) : h (x) {}
    Handle (const Handle&) = delete;
    Handle& operator= (const Handle&) = delete;
    Handle (Handle&& o) noexcept : h (o.h) { o.h = INVALID_HANDLE_VALUE; }
    Handle& operator= (Handle&& o) noexcept { if (this != &o) { reset(); h = o.h; o.h = INVALID_HANDLE_VALUE; } return *this; }
    ~Handle() { reset(); }
    void reset() { if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle (h); h = INVALID_HANDLE_VALUE; }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

using NtCreateFile_t = LONG (NTAPI*) (PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
NtCreateFile_t ntCreateFile()
{
    static auto fn = (NtCreateFile_t) (void*) GetProcAddress (GetModuleHandleW (L"ntdll.dll"), "NtCreateFile");
    return fn;
}
constexpr ULONG kFILE_OPEN = 1, kFILE_CREATE = 2, kFILE_OPEN_IF = 3;
constexpr ULONG kFILE_DIRECTORY_FILE = 0x1, kFILE_NON_DIRECTORY_FILE = 0x40, kFILE_SYNCHRONOUS_IO_NONALERT = 0x20, kFILE_OPEN_REPARSE_POINT = 0x200000;
constexpr ULONG kOBJ_CASE_INSENSITIVE = 0x40;

bool identityOf (HANDLE h, FileIdentity& id, DWORD* attrs = nullptr, DWORD* links = nullptr)
{
    FILE_ID_INFO fi {};
    BY_HANDLE_FILE_INFORMATION bi {};
    if (! GetFileInformationByHandle (h, &bi)) return false;
    if (attrs) *attrs = bi.dwFileAttributes;
    if (links) *links = bi.nNumberOfLinks;
    if (GetFileInformationByHandleEx (h, FileIdInfo, &fi, sizeof fi))
    {
        id.volume = fi.VolumeSerialNumber;
        std::uint64_t lo = 0, hi = 0; std::memcpy (&lo, fi.FileId.Identifier, 8); std::memcpy (&hi, fi.FileId.Identifier + 8, 8);
        id.idLow = lo; id.idHigh = hi;
    }
    else
    {
        id.volume = bi.dwVolumeSerialNumber; id.idHigh = 0; id.idLow = ((std::uint64_t) bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
    }
    return true;
}

// open `name` relative to `parent` (or an absolute NT path when parent is null), never following reparse points
Handle openRel (HANDLE parent, const std::wstring& name, ACCESS_MASK access, ULONG disposition, ULONG options, ULONG share, LONG* ntStatus = nullptr)
{
    auto fn = ntCreateFile();
    if (! fn) return {};
    UNICODE_STRING us; us.Buffer = const_cast<PWSTR> (name.c_str()); us.Length = (USHORT) (name.size() * sizeof (wchar_t)); us.MaximumLength = us.Length;
    OBJECT_ATTRIBUTES oa; InitializeObjectAttributes (&oa, &us, kOBJ_CASE_INSENSITIVE, parent, nullptr);
    IO_STATUS_BLOCK io {}; HANDLE h = nullptr;
    const LONG st = fn (&h, access | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, share, disposition,
                        options | kFILE_SYNCHRONOUS_IO_NONALERT | kFILE_OPEN_REPARSE_POINT, nullptr, 0);
    if (ntStatus) *ntStatus = st;
    if (st < 0) return {};
    return Handle (h);
}

Handle openRootDir (const std::string& path)
{
    const auto w = widen (path);
    HANDLE h = CreateFileW (w.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    return Handle (h);
}

std::wstring finalPath (HANDLE h)
{
    wchar_t buf[32768]; const DWORD n = GetFinalPathNameByHandleW (h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768) return {};
    std::wstring s (buf, n); std::transform (s.begin(), s.end(), s.begin(), ::towlower); return s;
}

bool isAncestorOrSame (const std::wstring& a, const std::wstring& b)   // a contains b
{
    if (a.empty() || b.empty()) return false;
    if (b.size() < a.size()) return false;
    if (b.compare (0, a.size(), a) != 0) return false;
    return b.size() == a.size() || b[a.size()] == L'\\' || a.back() == L'\\';
}

// identities of the directory and all its ancestors, following the FINAL (link-resolved, \\?\Volume{GUID}\...)
// path of the open handle, so that junctions, symlinks and subst drives resolve to the real location
std::vector<FileIdentity> ancestorIdentities (const std::string& path)
{
    std::vector<FileIdentity> out;
    Handle h = openRootDir (path);
    if (! h.valid()) return out;
    wchar_t buf[32768]; const DWORD n = GetFinalPathNameByHandleW (h.h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768) return out;
    std::wstring p (buf, n);
    for (int depth = 0; depth < 256 && ! p.empty(); ++depth)
    {
        HANDLE a = CreateFileW (p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (a == INVALID_HANDLE_VALUE) break;
        Handle ah (a); FileIdentity id; if (identityOf (ah.h, id)) out.push_back (id);
        if (p.size() <= 49) break;                                  // just processed the volume root "\\?\Volume{GUID}\"
        const auto cut = p.find_last_of (L'\\', p.back() == L'\\' ? p.size() - 2 : std::wstring::npos);
        if (cut == std::wstring::npos || cut < 48) break;
        p = p.substr (0, cut == 48 ? 49 : cut);                     // keep the trailing backslash for the volume root
    }
    return out;
}
} // namespace

Status RootRegistry::add (const std::string& id, const std::string& path, RootKind kind)
{
    if (find (id)) return Status::fail ("duplicate_id", id);
    Handle h = openRootDir (path);
    if (! h.valid()) return Status::fail ("open_failed", path);
    DWORD attrs = 0; FileIdentity ident;
    if (! identityOf (h.h, ident, &attrs)) return Status::fail ("identity_failed", path);
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return Status::fail ("reparse_point", path);
    if (! (attrs & FILE_ATTRIBUTE_DIRECTORY)) return Status::fail ("not_directory", path);
    Root r { id, path, kind, ident };
    // disjointness: compare by identity along the ancestor chains (catches junction/symlink/subst aliases) and by
    // final normalised path (catches different spellings of the same location)
    const auto mine = ancestorIdentities (path);
    const auto myFinal = finalPath (h.h);
    for (const auto& o : roots_)
    {
        if (isWritable (o.kind) == isWritable (kind)) continue;
        const auto theirs = ancestorIdentities (o.path);
        Handle oh = openRootDir (o.path);
        const auto theirFinal = oh.valid() ? finalPath (oh.h) : std::wstring();
        const bool mineInsideTheirs = std::find (mine.begin(), mine.end(), o.identity) != mine.end();
        const bool theirsInsideMine = std::find (theirs.begin(), theirs.end(), ident) != theirs.end();
        if (mineInsideTheirs || theirsInsideMine || isAncestorOrSame (myFinal, theirFinal) || isAncestorOrSame (theirFinal, myFinal))
            return Status::fail ("not_disjoint", path + " overlaps " + toString (o.kind) + " root " + o.path);
    }
    roots_.push_back (r);
    return Status::good();
}

Located RootRegistry::locate (const std::string& filePath) const
{
    Located L;
    HANDLE fh = CreateFileW (widen (filePath).c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (fh == INVALID_HANDLE_VALUE) { L.status = Status::fail (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? "missing" : "open_failed", filePath); return L; }
    Handle f (fh);
    DWORD attrs = 0, links = 0;
    if (! identityOf (f.h, L.identity, &attrs, &links)) { L.status = Status::fail ("identity_failed", filePath); return L; }
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) { L.status = Status::fail ("reparse_point", filePath); return L; }
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) { L.status = Status::fail ("not_regular", filePath); return L; }
    L.links = links;
    FILE_STANDARD_INFO si {}; if (GetFileInformationByHandleEx (f.h, FileStandardInfo, &si, sizeof si)) L.size = (std::uint64_t) si.EndOfFile.QuadPart;
    wchar_t buf[32768];
    DWORD n = GetFinalPathNameByHandleW (f.h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n > 0 && n < 32768) L.finalPath = narrowW (std::wstring (buf, n));
    n = GetFinalPathNameByHandleW (f.h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768) { L.status = Status::fail ("final_path_failed", filePath); return L; }
    std::wstring guidPath (buf, n);
    const auto cut = guidPath.find_last_of (L'\\');
    if (cut == std::wstring::npos) { L.status = Status::fail ("final_path_failed", filePath); return L; }
    const auto chain = ancestorIdentities (narrowW (guidPath.substr (0, cut < 49 ? 49 : cut)));
    for (const auto& id : chain)
    {
        for (const auto& r : roots_) if (r.identity == id) { if (! L.root) L.root = &r; L.chain.push_back (&r); }
    }
    L.status = Status::good();
    return L;
}

Status RootRegistry::revalidate() const
{
    RootRegistry fresh;
    for (const auto& r : roots_)
    {
        Handle h = openRootDir (r.path);
        FileIdentity id; DWORD attrs = 0;
        if (! h.valid() || ! identityOf (h.h, id, &attrs)) return Status::fail ("root_unavailable", r.path);
        if (id != r.identity || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("root_swapped", r.path);
        auto s = fresh.add (r.id, r.path, r.kind); if (! s.ok) return s;
    }
    return Status::good();
}

namespace
{
struct OpenedParent { Handle dir; std::wstring leaf; };

Status openParentChain (const Root& root, const std::vector<std::string>& comps, bool create, OpenedParent& out)
{
    Handle cur = openRootDir (root.path);
    FileIdentity id; DWORD attrs = 0;
    if (! cur.valid() || ! identityOf (cur.h, id, &attrs)) return Status::fail ("root_unavailable", root.path);
    if (id != root.identity || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("root_swapped", root.path);
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        LONG st = 0;
        Handle next = openRel (cur.h, widen (comps[i]), FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES,
                               create ? kFILE_OPEN_IF : kFILE_OPEN, kFILE_DIRECTORY_FILE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &st);
        if (! next.valid()) return Status::fail ("open_failed", comps[i]);
        DWORD a = 0; FileIdentity nid;
        if (! identityOf (next.h, nid, &a)) return Status::fail ("identity_failed", comps[i]);
        if (a & FILE_ATTRIBUTE_REPARSE_POINT) return Status::fail ("reparse_point", comps[i]);
        cur = std::move (next);
    }
    out.dir = std::move (cur); out.leaf = widen (comps.back());
    return Status::good();
}

// rename the open file to `newName` inside the open directory `dir` via NtSetInformationFile(FileRenameInformation),
// which honours RootDirectory (the Win32 wrapper does not reliably). Returns the NTSTATUS.
using NtSetInformationFile_t = LONG (NTAPI*) (HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
LONG renameRelative (HANDLE file, HANDLE dir, const std::wstring& newName, bool replaceIfExists)
{
    static auto fn = (NtSetInformationFile_t) (void*) GetProcAddress (GetModuleHandleW (L"ntdll.dll"), "NtSetInformationFile");
    if (! fn) return (LONG) 0xC0000002;   // STATUS_NOT_IMPLEMENTED
    struct RenameInfo { BOOLEAN ReplaceIfExists; HANDLE RootDirectory; ULONG FileNameLength; WCHAR FileName[1]; };
    const size_t bytes = offsetof (RenameInfo, FileName) + newName.size() * sizeof (wchar_t);
    std::vector<std::uint8_t> buf (bytes + sizeof (wchar_t), 0);
    auto* ri = reinterpret_cast<RenameInfo*> (buf.data());
    ri->ReplaceIfExists = replaceIfExists ? TRUE : FALSE; ri->RootDirectory = dir; ri->FileNameLength = (ULONG) (newName.size() * sizeof (wchar_t));
    std::memcpy (ri->FileName, newName.data(), newName.size() * sizeof (wchar_t));
    IO_STATUS_BLOCK io {};
    return fn (file, &io, ri, (ULONG) bytes, 10 /* FileRenameInformation */);
}
constexpr LONG kSTATUS_OBJECT_NAME_COLLISION = (LONG) 0xC0000035;

bool deleteByHandle (HANDLE file)
{
    FILE_DISPOSITION_INFO di { TRUE };
    return SetFileInformationByHandle (file, FileDispositionInfo, &di, sizeof di) != 0;
}

WriteResult writeImpl (const RootRegistry& reg, const std::string& rootId, const std::string& rel, const Producer& produce, const std::string& expectSha,
                       bool replace, const std::function<void (const std::string&)>& hook)
{
    WriteResult r;
    const Root* root = reg.find (rootId);
    if (! root) { r.status = Status::fail ("unknown_root", rootId); return r; }
    if (! isWritable (root->kind)) { r.status = Status::fail ("root_not_writable", rootId); return r; }
    if (replace && root->kind != RootKind::Data) { r.status = Status::fail ("replace_not_allowed", rootId); return r; }
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { r.status = s; return r; }
    if (auto s = reg.revalidate(); ! s.ok) { r.status = s; return r; }
    OpenedParent parent;
    if (auto s = openParentChain (*root, comps, true, parent); ! s.ok) { r.status = s; return r; }

    // existing target check (never overwrite in createNew; for replace, refuse links/reparse/multi-link targets)
    {
        LONG st = 0;
        Handle existing = openRel (parent.dir.h, parent.leaf, FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_NON_DIRECTORY_FILE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &st);
        if (existing.valid())
        {
            if (! replace) { r.status = Status::fail ("exists", rel); return r; }
            DWORD a = 0, links = 0; FileIdentity eid;
            identityOf (existing.h, eid, &a, &links);
            if (a & FILE_ATTRIBUTE_REPARSE_POINT) { r.status = Status::fail ("reparse_point", rel); return r; }
            if (links > 1) { r.status = Status::fail ("hard_link", rel); return r; }
        }
    }
    const std::wstring tmpName = L".sld-" + widen (randomToken()) + L".part";
    LONG st = 0;
    Handle tmp = openRel (parent.dir.h, tmpName, GENERIC_READ | GENERIC_WRITE | DELETE, kFILE_CREATE, kFILE_NON_DIRECTORY_FILE, 0, &st);
    if (! tmp.valid()) { r.status = Status::fail ("create_failed", "temp"); return r; }
    auto abortTmp = [&] (Status s) { deleteByHandle (tmp.h); r.status = std::move (s); return r; };
    sd::Sha256 wh; std::uint64_t written = 0; std::vector<std::uint8_t> chunk (1 << 20);
    for (;;)
    {
        const long long n = produce (chunk.data(), chunk.size());
        if (n < 0) return abortTmp (Status::fail ("source_read_failed"));
        if (n == 0) break;
        wh.update (chunk.data(), (size_t) n);
        size_t off = 0;
        while (off < (size_t) n)
        {
            DWORD wrote = 0;
            if (! WriteFile (tmp.h, chunk.data() + off, (DWORD) ((size_t) n - off), &wrote, nullptr) || wrote == 0) return abortTmp (Status::fail ("write_failed", "disk full or I/O error"));
            off += wrote;
        }
        written += (std::uint64_t) n;
    }
    const std::string writtenSha = wh.finishHex();
    if (! FlushFileBuffers (tmp.h)) return abortTmp (Status::fail ("flush_failed"));
    // read back through the same handle and hash what is actually on disk
    {
        LARGE_INTEGER z {}; SetFilePointerEx (tmp.h, z, nullptr, FILE_BEGIN);
        sd::Sha256 h; std::vector<std::uint8_t> buf (1 << 20); std::uint64_t total = 0;
        for (;;)
        {
            DWORD got = 0; if (! ReadFile (tmp.h, buf.data(), (DWORD) buf.size(), &got, nullptr)) return abortTmp (Status::fail ("readback_failed"));
            if (got == 0) break;
            h.update (buf.data(), got); total += got;
        }
        r.sha256Hex = h.finishHex(); r.bytes = total;
        if (total != written || r.sha256Hex != writtenSha) return abortTmp (Status::fail ("verify_failed"));
        if (! expectSha.empty() && writtenSha != expectSha) return abortTmp (Status::fail ("content_mismatch", "source bytes differ from the recorded hash"));
    }
    if (hook) hook ("before_publish");
    const LONG rs = renameRelative (tmp.h, parent.dir.h, parent.leaf, replace);
    if (rs < 0)
    {
        char code[16]; std::snprintf (code, sizeof code, "0x%08lX", (unsigned long) rs);
        return abortTmp (Status::fail (rs == kSTATUS_OBJECT_NAME_COLLISION ? "exists" : "publish_failed", rel + " ntstatus " + code));
    }
    DWORD links = 0, a = 0; identityOf (tmp.h, r.identity, &a, &links);
    r.finalRelPath = rel; r.status = Status::good();
    return r;
}
} // namespace

WriteResult SafeWriter::createNew (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ return writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, false, testHook); }
WriteResult SafeWriter::createNewStream (const std::string& rootId, const std::string& rel, const Producer& p, const std::string& expectSha) const
{ return writeImpl (reg_, rootId, rel, p, expectSha, false, testHook); }
WriteResult SafeWriter::replaceOwn (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ return writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, true, testHook); }

#else
// ================================================================ POSIX implementation (openat/O_NOFOLLOW)
namespace
{
struct Fd
{
    int fd = -1;
    Fd() = default;
    explicit Fd (int f) : fd (f) {}
    Fd (const Fd&) = delete;
    Fd& operator= (const Fd&) = delete;
    Fd (Fd&& o) noexcept : fd (o.fd) { o.fd = -1; }
    Fd& operator= (Fd&& o) noexcept { if (this != &o) { reset(); fd = o.fd; o.fd = -1; } return *this; }
    ~Fd() { reset(); }
    void reset() { if (fd >= 0) ::close (fd); fd = -1; }
    bool valid() const { return fd >= 0; }
};
FileIdentity identityOf (const struct stat& st) { FileIdentity id; id.volume = (std::uint64_t) st.st_dev; id.idLow = (std::uint64_t) st.st_ino; return id; }

Fd openRootDir (const std::string& path)
{
    return Fd (::open (path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
}

std::vector<FileIdentity> ancestorIdentities (const std::string& path)
{
    std::vector<FileIdentity> out;
    Fd cur = openRootDir (path);
    for (int depth = 0; cur.valid() && depth < 256; ++depth)
    {
        struct stat st {}; if (::fstat (cur.fd, &st) != 0) break;
        const auto id = identityOf (st);
        if (! out.empty() && out.back() == id) break;      // reached "/"
        out.push_back (id);
        Fd up (::openat (cur.fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (! up.valid()) break;
        cur = std::move (up);
    }
    return out;
}

bool renameNoReplace (int dirfd, const char* from, const char* to)
{
#if defined(__linux__) && defined(SYS_renameat2)
    if (::syscall (SYS_renameat2, dirfd, from, dirfd, to, 1u /* RENAME_NOREPLACE */) == 0) return true;
    if (errno != ENOSYS && errno != EINVAL) return false;
#endif
    if (::linkat (dirfd, from, dirfd, to, 0) != 0) return false;   // fails with EEXIST, never replaces
    ::unlinkat (dirfd, from, 0);
    return true;
}
} // namespace

Status RootRegistry::add (const std::string& id, const std::string& path, RootKind kind)
{
    if (find (id)) return Status::fail ("duplicate_id", id);
    struct stat lst {};
    if (::lstat (path.c_str(), &lst) != 0) return Status::fail ("open_failed", path);
    if (S_ISLNK (lst.st_mode)) return Status::fail ("reparse_point", path);
    Fd h = openRootDir (path);
    if (! h.valid()) return Status::fail (errno == ENOTDIR ? "not_directory" : "open_failed", path);
    struct stat st {}; ::fstat (h.fd, &st);
    const Root r { id, path, kind, identityOf (st) };
    const auto mine = ancestorIdentities (path);
    for (const auto& o : roots_)
    {
        if (isWritable (o.kind) == isWritable (kind)) continue;
        const auto theirs = ancestorIdentities (o.path);
        const bool mineInsideTheirs = std::find (mine.begin(), mine.end(), o.identity) != mine.end();
        const bool theirsInsideMine = std::find (theirs.begin(), theirs.end(), r.identity) != theirs.end();
        if (mineInsideTheirs || theirsInsideMine)
            return Status::fail ("not_disjoint", path + " overlaps " + toString (o.kind) + " root " + o.path);
    }
    roots_.push_back (r);
    return Status::good();
}

Located RootRegistry::locate (const std::string& filePath) const
{
    Located L;
    Fd f (::open (filePath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
    if (! f.valid()) { L.status = Status::fail (errno == ENOENT ? "missing" : errno == ELOOP ? "reparse_point" : "open_failed", filePath); return L; }
    struct stat st {}; if (::fstat (f.fd, &st) != 0 || ! S_ISREG (st.st_mode)) { L.status = Status::fail ("not_regular", filePath); return L; }
    L.identity = identityOf (st); L.size = (std::uint64_t) st.st_size; L.links = (std::uint32_t) st.st_nlink;
    char buf[4096]; const std::string self = "/proc/self/fd/" + std::to_string (f.fd);
    const ssize_t n = ::readlink (self.c_str(), buf, sizeof buf - 1);
    if (n <= 0) { L.status = Status::fail ("final_path_failed", filePath); return L; }
    L.finalPath.assign (buf, (size_t) n);
    const auto slash = L.finalPath.find_last_of ('/');
    const std::string parent = slash == 0 ? "/" : L.finalPath.substr (0, slash);
    // the parent must still contain this very file (no swap between the two opens)
    Fd pd (::open (parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat again {};
    if (! pd.valid() || ::fstatat (pd.fd, L.finalPath.c_str() + slash + 1, &again, AT_SYMLINK_NOFOLLOW) != 0 || identityOf (again) != L.identity)
    { L.status = Status::fail ("unstable_location", filePath); return L; }
    const auto chain = ancestorIdentities (parent);
    for (const auto& id : chain)
        for (const auto& r : roots_) if (r.identity == id) { if (! L.root) L.root = &r; L.chain.push_back (&r); }
    L.status = Status::good();
    return L;
}

Status RootRegistry::revalidate() const
{
    RootRegistry fresh;
    for (const auto& r : roots_)
    {
        struct stat lst {};
        if (::lstat (r.path.c_str(), &lst) != 0) return Status::fail ("root_unavailable", r.path);
        if (S_ISLNK (lst.st_mode)) return Status::fail ("root_swapped", r.path);
        Fd h = openRootDir (r.path);
        struct stat st {};
        if (! h.valid() || ::fstat (h.fd, &st) != 0) return Status::fail ("root_unavailable", r.path);
        if (identityOf (st) != r.identity) return Status::fail ("root_swapped", r.path);
        auto s = fresh.add (r.id, r.path, r.kind); if (! s.ok) return s;
    }
    return Status::good();
}

namespace
{
WriteResult writeImpl (const RootRegistry& reg, const std::string& rootId, const std::string& rel, const Producer& produce, const std::string& expectSha,
                       bool replace, const std::function<void (const std::string&)>& hook)
{
    WriteResult r;
    const Root* root = reg.find (rootId);
    if (! root) { r.status = Status::fail ("unknown_root", rootId); return r; }
    if (! isWritable (root->kind)) { r.status = Status::fail ("root_not_writable", rootId); return r; }
    if (replace && root->kind != RootKind::Data) { r.status = Status::fail ("replace_not_allowed", rootId); return r; }
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { r.status = s; return r; }
    if (auto s = reg.revalidate(); ! s.ok) { r.status = s; return r; }

    Fd cur = openRootDir (root->path);
    struct stat st {};
    if (! cur.valid() || ::fstat (cur.fd, &st) != 0 || identityOf (st) != root->identity) { r.status = Status::fail ("root_swapped", root->path); return r; }
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        Fd next (::openat (cur.fd, comps[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (! next.valid() && errno == ENOENT)
        {
            if (::mkdirat (cur.fd, comps[i].c_str(), 0755) != 0 && errno != EEXIST) { r.status = Status::fail ("mkdir_failed", comps[i]); return r; }
            next = Fd (::openat (cur.fd, comps[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        }
        if (! next.valid()) { r.status = Status::fail (errno == ELOOP || errno == ENOTDIR ? "reparse_point" : "open_failed", comps[i]); return r; }
        cur = std::move (next);
    }
    const std::string& leaf = comps.back();
    struct stat ex {};
    if (::fstatat (cur.fd, leaf.c_str(), &ex, AT_SYMLINK_NOFOLLOW) == 0)
    {
        if (! replace) { r.status = Status::fail ("exists", rel); return r; }
        if (S_ISLNK (ex.st_mode)) { r.status = Status::fail ("reparse_point", rel); return r; }
        if (! S_ISREG (ex.st_mode)) { r.status = Status::fail ("not_regular", rel); return r; }
        if (ex.st_nlink > 1) { r.status = Status::fail ("hard_link", rel); return r; }
    }
    const std::string tmpName = ".sld-" + randomToken() + ".part";
    Fd tmp (::openat (cur.fd, tmpName.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644));
    if (! tmp.valid()) { r.status = Status::fail ("create_failed", "temp"); return r; }
    auto abortTmp = [&] (Status s) { ::unlinkat (cur.fd, tmpName.c_str(), 0); r.status = std::move (s); return r; };
    sd::Sha256 wh; std::uint64_t written = 0; std::vector<std::uint8_t> chunk (1 << 20);
    for (;;)
    {
        const long long n = produce (chunk.data(), chunk.size());
        if (n < 0) return abortTmp (Status::fail ("source_read_failed"));
        if (n == 0) break;
        wh.update (chunk.data(), (size_t) n);
        size_t off = 0;
        while (off < (size_t) n)
        {
            const ssize_t w = ::write (tmp.fd, chunk.data() + off, (size_t) n - off);
            if (w <= 0) { if (w < 0 && errno == EINTR) continue; return abortTmp (Status::fail ("write_failed", errno == ENOSPC ? "disk full" : "I/O error")); }
            off += (size_t) w;
        }
        written += (std::uint64_t) n;
    }
    const std::string writtenSha = wh.finishHex();
    if (::fsync (tmp.fd) != 0) return abortTmp (Status::fail ("flush_failed"));
    {
        ::lseek (tmp.fd, 0, SEEK_SET);
        sd::Sha256 h; std::vector<std::uint8_t> buf (1 << 20); std::uint64_t total = 0;
        for (;;)
        {
            const ssize_t got = ::read (tmp.fd, buf.data(), buf.size());
            if (got < 0) { if (errno == EINTR) continue; return abortTmp (Status::fail ("readback_failed")); }
            if (got == 0) break;
            h.update (buf.data(), (size_t) got); total += (std::uint64_t) got;
        }
        r.sha256Hex = h.finishHex(); r.bytes = total;
        if (total != written || r.sha256Hex != writtenSha) return abortTmp (Status::fail ("verify_failed"));
        if (! expectSha.empty() && writtenSha != expectSha) return abortTmp (Status::fail ("content_mismatch", "source bytes differ from the recorded hash"));
    }
    if (hook) hook ("before_publish");
    if (replace)
    {
        if (::renameat (cur.fd, tmpName.c_str(), cur.fd, leaf.c_str()) != 0) return abortTmp (Status::fail ("publish_failed", rel));
    }
    else if (! renameNoReplace (cur.fd, tmpName.c_str(), leaf.c_str()))
        return abortTmp (Status::fail (errno == EEXIST ? "exists" : "publish_failed", rel));
    ::fsync (cur.fd);
    struct stat fin {}; ::fstat (tmp.fd, &fin); r.identity = identityOf (fin);
    r.finalRelPath = rel; r.status = Status::good();
    return r;
}
} // namespace

WriteResult SafeWriter::createNew (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ return writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, false, testHook); }
WriteResult SafeWriter::createNewStream (const std::string& rootId, const std::string& rel, const Producer& p, const std::string& expectSha) const
{ return writeImpl (reg_, rootId, rel, p, expectSha, false, testHook); }
WriteResult SafeWriter::replaceOwn (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ return writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, true, testHook); }
#endif

bool insideByIdentity (const std::string& path, const std::string& container)
{
    const auto chain = ancestorIdentities (path);
    const auto c = ancestorIdentities (container);
    if (chain.empty() || c.empty()) return false;
    return std::find (chain.begin(), chain.end(), c.front()) != chain.end();
}

const Root* RootRegistry::find (const std::string& id) const
{
    for (const auto& r : roots_) if (r.id == id) return &r;
    return nullptr;
}
} // namespace sld::fs
