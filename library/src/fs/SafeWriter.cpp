#include "SafeWriter.h"
#include "util/Platform.h"
#include <sstream>
#include <functional>
#include <map>
#include <fstream>
#include <cstring>
#include <filesystem>
#include <memory>
#include "sd/Sha256.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <random>
#include <ctime>

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <winioctl.h>
 #include <winternl.h>
 #include <aclapi.h>
 #include <sddl.h>
#else
 #include <cerrno>
 #include <climits>
 #include <cstdio>
 #include <fcntl.h>
 #include <sys/stat.h>
 #include <unistd.h>
 #include <dirent.h>
#include <sys/statfs.h>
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

namespace { std::vector<FileIdentity> ancestorIdentities (const std::string& path); bool resolvedIdentityImpl (const std::string& path, FileIdentity& out); }   // per platform, below (same unnamed namespace)
namespace
{
std::string normPathText (std::string x)
{
    for (auto& c : x) { if (c == '\\') c = '/';
#ifdef _WIN32
                        c = (char) std::tolower ((unsigned char) c);
#endif
                      }
    while (x.size() > 1 && x.back() == '/') x.pop_back();
    return x;
}
bool atOrBelowText (const std::string& me, const std::string& them)
{
    return me == them || (me.size() > them.size() && me.compare (0, them.size(), them) == 0 && (them == "/" || me[them.size()] == '/'));
}
// N20 R15-01: the identity an offline root protects NOW (a followLink one: whatever its saved path leads to at this
// moment, through a link at ANY level of the path - R16-02). N20 R16-03: every identity a followLink entry has resolved
// to stays protected for the session (`seen`), so removing or re-pointing the link mid-session releases nothing.
bool offlineIdentityNow (const Root& o, FileIdentity& out, RootRegistry::Seen* seen = nullptr)
{
    if (! o.followLink) { out = o.identity; return true; }
    if (! resolvedIdentityImpl (o.path, out)) return false;
    if (seen) seen->add (out);
    return true;
}
// N20 R15-01: a WRITABLE root may not lie inside an offline protected root - by identity (re-resolved for link-replaced
// roots) or by path text (at or below its saved path: a write through the old path would land in whatever is there now)
Status writableClearOfOffline (const std::vector<FileIdentity>& mine, const std::string& path, const std::vector<Root>& offline,
                               RootRegistry::Seen& seen)
{
    const auto me = normPathText (path);
    for (const auto& o : offline)
    {
        FileIdentity id;
        const bool byId = offlineIdentityNow (o, id, &seen) && std::find (mine.begin(), mine.end(), id) != mine.end();
        if (byId || atOrBelowText (me, normPathText (o.path)))
            return Status::fail ("not_disjoint", path + " is inside offline " + std::string (toString (o.kind)) + " root " + o.path);
    }
    for (const auto& t : seen.copy())                                         // N20 R16-03
        if (std::find (mine.begin(), mine.end(), t) != mine.end())
            return Status::fail ("not_disjoint", path + " is inside a folder an offline root's link led to this session");
    return Status::good();
}
} // namespace
// N20 R11-05: a source may not be added inside (or around) a WRITABLE root that is currently offline/unavailable
Status disjointFromOfflineWritable (const std::vector<FileIdentity>& mine, const FileIdentity& self, const std::string& path, const std::vector<Root>& offline)
{
    auto norm = [] (std::string x)
    {
        for (auto& c : x) { if (c == '\\') c = '/';
#ifdef _WIN32
                            c = (char) std::tolower ((unsigned char) c);
#endif
                          }
        while (x.size() > 1 && x.back() == '/') x.pop_back();
        return x;
    };
    const auto me = norm (path);
    for (const auto& o : offline)
    {
        const auto them = norm (o.path);
        const bool inside = std::find (mine.begin(), mine.end(), o.identity) != mine.end()
                            || me == them || (me.size() > them.size() && me.compare (0, them.size(), them) == 0 && me[them.size()] == '/');
        bool around = them.size() > me.size() && them.compare (0, me.size(), me) == 0 && them[me.size()] == '/';
        // N20 R12-05: by identity too, where the folder is still there (an alias - link, junction, subst, 8.3 name - of
        // an ancestor must not pass); the path text is the fallback for a folder that is absent
        if (! around) { const auto theirs = ancestorIdentities (o.path); around = std::find (theirs.begin(), theirs.end(), self) != theirs.end(); }
        if (inside || around) return Status::fail ("not_disjoint", path + " overlaps " + std::string (toString (o.kind)) + " root " + o.path);
    }
    return Status::good();
}

bool ownerTokenMatches (const RootRegistry& reg, const std::string& rootId, const std::string& rel, const std::string& token);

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

std::function<std::string (const std::string&)> testVolumeName;

bool validUtf8 (const std::string& s)
{
    const auto* p = reinterpret_cast<const unsigned char*> (s.data()); const size_t n = s.size();
    for (size_t i = 0; i < n;)
    {
        const unsigned c = p[i];
        if (c < 0x80) { ++i; continue; }
        int len; unsigned cp;
        if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + (size_t) len > n) return false;
        for (int k = 1; k < len; ++k) { if ((p[i + (size_t) k] & 0xC0) != 0x80) return false; cp = (cp << 6) | (p[i + (size_t) k] & 0x3F); }
        if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += (size_t) len;
    }
    return true;
}

Status splitRelativePath (const std::string& rel, std::vector<std::string>& out)
{
    out.clear();
    if (rel.empty()) return Status::fail ("bad_path", "empty");
    if (! validUtf8 (rel)) return Status::fail ("bad_path", "not UTF-8");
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
    for (int depth = 0; depth < 4096 && ! p.empty(); ++depth)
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
// N20 R4-02: the folder is not reached through a link (the no-follow open and the following open are the same folder,
// and it is not itself a reparse point), and EVERY ancestor up to the volume root could be opened
bool linkTextResolutionImpl (const std::string& path, std::string& out)
{   // N20 R17-01: where `path` leads AS TEXT, following every symbolic link / junction on it - also a DANGLING one (its
    // reparse data still names the target). True if at least one link was followed.
    struct RDB { ULONG Tag; USHORT Len; USHORT Res; USHORT SubOff, SubLen, PrintOff, PrintLen; ULONG Flags; WCHAR Buf[1]; };   // symlink layout
    std::wstring cur = widen (path); for (auto& c : cur) if (c == L'/') c = L'\\';
    bool changed = false;
    for (int hop = 0; hop < 32; ++hop)
    {
        bool followed = false;
        size_t pos = cur.size() >= 3 && cur[1] == L':' ? 3 : (cur.rfind (L"\\\\", 0) == 0 ? cur.find (L'\\', cur.find (L'\\', 2) + 1) + 1 : 0);
        if (pos == 0 || pos > cur.size()) break;
        while (pos <= cur.size())
        {
            size_t end = cur.find (L'\\', pos); if (end == std::wstring::npos) end = cur.size();
            const std::wstring prefix = cur.substr (0, end);
            const DWORD a = GetFileAttributesW (prefix.c_str());
            if (a == INVALID_FILE_ATTRIBUTES) break;                                // nothing below can be a link
            if (a & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                HANDLE h = CreateFileW (prefix.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (h == INVALID_HANDLE_VALUE) break;
                Handle hh (h); std::vector<std::uint8_t> buf (16 * 1024 + 64); DWORD got = 0;
                if (! DeviceIoControl (hh.h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(), (DWORD) buf.size(), &got, nullptr) || got < 20) break;
                const auto* r = reinterpret_cast<const RDB*> (buf.data());
                const bool sym = r->Tag == IO_REPARSE_TAG_SYMLINK, mp = r->Tag == IO_REPARSE_TAG_MOUNT_POINT;
                if (! sym && ! mp) break;
                const size_t head = sym ? 20 : 16;
                const auto* names = reinterpret_cast<const std::uint8_t*> (buf.data()) + head;
                // N20 R18 (concern 1): every name must lie inside what the call returned
                auto fits = [&] (USHORT off, USHORT len) { return (size_t) off + len <= (size_t) got - std::min<size_t> (got, head) && (len % sizeof (wchar_t)) == 0; };
                if (! fits (r->PrintOff, r->PrintLen) || ! fits (r->SubOff, r->SubLen)) break;
                auto name = [&] (USHORT off, USHORT len) { std::wstring w (len / sizeof (wchar_t), L'\0'); std::memcpy (w.data(), names + off, len); return w; };
                std::wstring t = r->PrintLen ? name (r->PrintOff, r->PrintLen) : name (r->SubOff, r->SubLen);
                if (t.rfind (L"\\??\\", 0) == 0 || t.rfind (L"\\\\?\\", 0) == 0) t = t.substr (4);
                if (t.rfind (L"UNC\\", 0) == 0) t = L"\\" + t.substr (3);
                if (t.empty() || t.rfind (L"Volume{", 0) == 0) break;                // a volume mount point: not a path
                if (sym && (r->Flags & 1)) { const auto cut = prefix.find_last_of (L'\\'); t = prefix.substr (0, cut + 1) + t; }   // relative
                cur = t + cur.substr (end); changed = followed = true;
                break;
            }
            if (end == cur.size()) break;
            pos = end + 1;
        }
        if (! followed) break;
    }
    {   // N20 R18 (concern 1): lexical form - no "\\.\\", "\\..\\" or doubled separators (the path-text rule compares text)
        const bool unc = cur.rfind (L"\\\\", 0) == 0;
        std::vector<std::wstring> parts; size_t i = unc ? 2 : 0;
        while (i <= cur.size())
        {
            size_t j = cur.find (L'\\', i); if (j == std::wstring::npos) j = cur.size();
            const std::wstring c = cur.substr (i, j - i);
            if (c == L"..") { if (parts.size() > (unc ? 2u : 1u)) parts.pop_back(); }   // never above \\server\share or the drive
            else if (! c.empty() && c != L".") parts.push_back (c);
            i = j + 1;
        }
        std::wstring r = unc ? L"\\\\" : L"";
        for (size_t k = 0; k < parts.size(); ++k) { if (k) r += L'\\'; r += parts[k]; }
        if (! unc && parts.size() == 1 && r.size() == 2 && r[1] == L':') r += L'\\';
        cur = r;
    }
    out = narrowW (cur);
    return changed;
}
bool linkTargetImpl (const std::string& path, std::string& target)
{   // N20 R15-02: is the FINAL component a link/junction; if so, the folder it leads to (DOS path). N20 R16 (reviewer
    // concern a): only a symbolic link or a junction counts - a cloud placeholder (OneDrive) or another reparse kind is
    // left to the volume checks and their copy advice; a volume mount point (no DOS name) is not a "link" either
    const DWORD a = GetFileAttributesW (widen (path).c_str());
    if (a == INVALID_FILE_ATTRIBUTES || ! (a & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    WIN32_FIND_DATAW fd {};
    std::wstring wp = widen (path); while (wp.size() > 3 && (wp.back() == L'\\' || wp.back() == L'/')) wp.pop_back();
    HANDLE ff = FindFirstFileW (wp.c_str(), &fd);
    if (ff == INVALID_HANDLE_VALUE) return false;
    FindClose (ff);
    if (fd.dwReserved0 != IO_REPARSE_TAG_SYMLINK && fd.dwReserved0 != IO_REPARSE_TAG_MOUNT_POINT) return false;
    HANDLE h = CreateFileW (wp.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    target.clear();
    if (h == INVALID_HANDLE_VALUE) return true;                              // a link whose folder is not reachable now
    Handle hh (h); wchar_t buf[32768];
    const DWORD n = GetFinalPathNameByHandleW (hh.h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= 32768) return false;                                  // reachable but no DOS name: a volume mount point
    std::wstring w (buf, n);
    if (w.rfind (L"\\\\?\\UNC\\", 0) == 0) w = L"\\\\" + w.substr (8); else if (w.rfind (L"\\\\?\\", 0) == 0) w = w.substr (4);
    target = narrowW (w);
    if (normPathText (target) == normPathText (path)) { target.clear(); return false; }   // leads to itself: not a link
    return true;
}
bool resolvedIdentityImpl (const std::string& path, FileIdentity& out)
{   // N20 R14-02: FOLLOWS a final link/junction (the folder a link left in a root's place leads to)
    HANDLE h = CreateFileW (widen (path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    Handle hh (h); return identityOf (hh.h, out);
}
bool identityChainProvenImpl (const std::string& path, bool parentOfNewFolder)
{
    (void) parentOfNewFolder;   // Windows: the volume-level proof has no "mounted below" rule
    Handle nf = openRootDir (path);
    if (! nf.valid()) return false;
    HANDLE fh = CreateFileW (widen (path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    Handle f (fh);
    FileIdentity a, b; DWORD attrs = 0;
    if (! identityOf (nf.h, a, &attrs) || ! identityOf (f.h, b) || ! (a == b) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    wchar_t buf[32768]; const DWORD n = GetFinalPathNameByHandleW (f.h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768) return false;
    std::wstring p (buf, n);
    {   // N20 R8-02: a volume on a FILE-BACKED virtual disk (VHD/VHDX attached as a drive or folder) may live inside a
        // source: never provable. The disk's bus type is asked through the volume; if it cannot be read: not provable.
        if (p.size() < 48) return false;
        HANDLE v = CreateFileW (p.substr (0, 48).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (v == INVALID_HANDLE_VALUE) return false;
        Handle vh (v);
        STORAGE_PROPERTY_QUERY q {}; q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
        alignas (8) unsigned char out[1024] {}; DWORD got = 0;
        if (! DeviceIoControl (vh.h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, out, sizeof out, &got, nullptr) || got < sizeof (STORAGE_DEVICE_DESCRIPTOR)) return false;
        const auto* dd = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*> (out);
        // N20 R9-03: also virtual-bus (ImDisk-style drivers), iSCSI (may loop back to a VHDX) and unknown bus types. Volumes
        // that present as ordinary disks while backed by a file (e.g. encrypted file containers) cannot be told apart
        // here - disclosed as the boundary of what the app can observe.
        // N20 R10-08: an ALLOW-list of physical bus types (any other or unrecognised value is not provable)
        switch (dd->BusType)
        {
            case BusTypeScsi: case BusTypeAtapi: case BusTypeAta: case BusType1394: case BusTypeSsa: case BusTypeFibre:
            case BusTypeUsb: case BusTypeRAID: case BusTypeSas: case BusTypeSata: case BusTypeSd: case BusTypeMmc:
            case BusTypeNvme: case BusTypeSpaces: case BusTypeUfs: break;
            default: return false;
        }
    }
    for (int depth = 0; depth < 4096 && ! p.empty(); ++depth)
    {
        HANDLE x = CreateFileW (p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (x == INVALID_HANDLE_VALUE) return false;
        Handle xh (x); FileIdentity id; if (! identityOf (xh.h, id)) return false;
        if (p.size() <= 49) return true;                            // the volume root was reached and opened
        const auto cut = p.find_last_of (L'\\', p.back() == L'\\' ? p.size() - 2 : std::wstring::npos);
        if (cut == std::wstring::npos || cut < 48) return false;
        p = p.substr (0, cut == 48 ? 49 : cut);
    }
    return false;
}
} // namespace

std::string volumeGuidOf (const std::string& path)
{
    wchar_t mount[MAX_PATH + 1] {}, guid[64] {};
    if (! GetVolumePathNameW (widen (path).c_str(), mount, MAX_PATH + 1)) return {};
    if (! GetVolumeNameForVolumeMountPointW (mount, guid, 64)) return {};
    return narrowW (guid);
}

Status checkWritableVolume (const std::string& path)
{
    Handle h = openRootDir (path);
    if (! h.valid()) return Status::fail ("open_failed", path);
    wchar_t fsName[MAX_PATH + 1] {}; DWORD flags = 0;
    if (! GetVolumeInformationByHandleW (h.h, nullptr, 0, nullptr, nullptr, &flags, fsName, MAX_PATH + 1)) return Status::fail ("volume_unknown", path);
    std::string name = narrowW (fsName);
    if (testVolumeName) name = testVolumeName (path);
    if (name != "NTFS") return Status::fail ("unsupported_filesystem", name + " (writable roots need NTFS): " + path);
    if (! (flags & FILE_NAMED_STREAMS) || ! (flags & FILE_PERSISTENT_ACLS) || ! (flags & FILE_SUPPORTS_OPEN_BY_FILE_ID))
        return Status::fail ("unsupported_volume_features", "flags " + std::to_string (flags) + ": " + path);
    FILE_ID_INFO fid {};
    if (! GetFileInformationByHandleEx (h.h, FileIdInfo, &fid, sizeof fid)) return Status::fail ("no_stable_file_ids", path);
    FILE_REMOTE_PROTOCOL_INFO rp {};
    if (GetFileInformationByHandleEx (h.h, FileRemoteProtocolInfo, &rp, sizeof rp)) return Status::fail ("network_volume_unsupported", path);
    // the folder and its ancestors: no cloud placeholders, offline storage or reparse points (OneDrive / Files On-Demand)
    wchar_t buf[32768];
    const DWORD n = GetFinalPathNameByHandleW (h.h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= 32768) return Status::fail ("path_unresolved", path);
    std::filesystem::path p (std::wstring (buf, n));
    for (auto cur = p; ; cur = cur.parent_path())
    {
        const DWORD a = GetFileAttributesW (cur.wstring().c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & (0x00400000 /*RECALL_ON_DATA_ACCESS*/ | 0x00040000 /*RECALL_ON_OPEN*/ | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_REPARSE_POINT)))
            return Status::fail ("cloud_or_placeholder_folder_unsupported", narrowW (cur.wstring()));
        if (cur == cur.parent_path() || cur.parent_path() == cur.root_path()) break;
    }
    for (const wchar_t* var : { L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial" })
    {
        wchar_t od[32768]; const DWORD k = GetEnvironmentVariableW (var, od, 32768);
        if (k > 0 && k < 32768 && insideByIdentity (path, narrowW (std::wstring (od, k)))) return Status::fail ("cloud_sync_folder_unsupported", path);
    }
    Status ok = Status::good(); ok.detail = name; return ok;
}


Status RootRegistry::addUnlocked (const std::string& id, const std::string& path, RootKind kind)
{
    if (std::any_of (roots_.begin(), roots_.end(), [&] (const Root& r) { return r.id == id; })) return Status::fail ("duplicate_id", id);   // (lock held)
    Handle h = openRootDir (path);
    if (! h.valid()) return Status::fail ("open_failed", path);
    DWORD attrs = 0; FileIdentity ident;
    if (! identityOf (h.h, ident, &attrs)) return Status::fail ("identity_failed", path);
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return Status::fail ("reparse_point", path);
    if (! (attrs & FILE_ATTRIBUTE_DIRECTORY)) return Status::fail ("not_directory", path);
    if (isWritable (kind) && kind != RootKind::Data)                 // N19 §6 D (registration modifies nothing)
        if (auto v = checkWritableVolume (path); ! v.ok) return v;
    // N20 R9-01: a WRITABLE root must lie where its location can be proven (the same proof as a recover target: no final
    // link, whole ancestor chain, and - Linux - every mount crossed is a whole local filesystem on a real device;
    // Windows - not a file-backed/virtual/iSCSI disk). A writable root reached through a bind mount, a loop/VHD image
    // or similar could otherwise lie inside a source while its ancestor walk never passes the source root.
    if (isWritable (kind) && ! identityChainProvenImpl (path, false)) return Status::fail ("location_not_provable", path);
    Root r { id, path, kind, ident, volumeGuidOf (path) };
    // disjointness: compare by identity along the ancestor chains (catches junction/symlink/subst aliases) and by
    // final normalised path (catches different spellings of the same location)
    const auto mine = ancestorIdentities (path);
    if (isWritable (kind))
        if (auto c = writableClearOfOffline (mine, path, offline_, seen_); ! c.ok) return c;   // N20 R15-01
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
    std::lock_guard<std::mutex> lk (mu_.m);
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
        for (const auto& r : roots_) if (r.identity == id) { auto c = std::make_shared<const Root> (r); if (! L.root) L.root = c; L.chain.push_back (c); }
    }
    L.status = Status::good();
    return L;
}

Status RootRegistry::revalidate() const
{
    std::lock_guard<std::mutex> lk (mu_.m);
    RootRegistry fresh;
    fresh.offline_ = offline_;                                               // N11 SLD-G1a-017: offline identities too
    fresh.seen_ = seen_;                                                     // N20 R16-03
    // N20 R19-03: whatever the scratch registry learned (identities a saved path led to during this check) is kept in
    // the REAL session set, on every way out
    struct MergeSeen { const Seen& from; Seen& to; ~MergeSeen() { for (const auto& t : from.copy()) to.add (t); } } mergeSeen { fresh.seen_, seen_ };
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
// N09 SLD-G1a-001: for the whole operation the root, every ancestor of the root and every directory below it on the
// way to the target are held open WITHOUT FILE_SHARE_DELETE. Renaming or moving a directory needs DELETE access, which
// these handles deny, so no directory on the path can be relocated (e.g. into a source root) while we write. If any of
// them is already open for delete/rename elsewhere, our open fails and the write fails closed.
constexpr DWORD kLockShare = FILE_SHARE_READ | FILE_SHARE_WRITE;
struct OpenedParent { Handle dir; std::wstring leaf; std::vector<Handle> locks; };

Handle openRootDirLocked (const std::string& path)
{
    HANDLE h = CreateFileW (widen (path).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kLockShare, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    return Handle (h);
}

Status lockRootAncestors (const RootRegistry& reg, HANDLE root, std::vector<Handle>& locks)
{
    wchar_t buf[32768];
    DWORD n = GetFinalPathNameByHandleW (root, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768) return Status::fail ("final_path_failed", "root");
    const std::wstring before (buf, n);
    std::wstring p = before;
    for (int depth = 0; depth < 4096; ++depth)
    {
        if (p.size() <= 49) break;                                                  // volume root reached
        const auto cut = p.find_last_of (L'\\', p.back() == L'\\' ? p.size() - 2 : std::wstring::npos);
        if (cut == std::wstring::npos || cut < 48) break;
        p = p.substr (0, cut == 48 ? 49 : cut);
        HANDLE a = CreateFileW (p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kLockShare, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (a == INVALID_HANDLE_VALUE) return Status::fail ("ancestor_busy", narrowW (p));
        locks.emplace_back (a);
        FileIdentity aid;                                                    // N11 SLD-G1a-017: never under a protected identity
        if (! identityOf (locks.back().h, aid)) return Status::fail ("identity_failed", narrowW (p));
        if (reg.isProtected (aid)) return Status::fail ("protected_identity", "ancestor " + narrowW (p));
    }
    // nothing moved while we were locking: the root's location is unchanged
    n = GetFinalPathNameByHandleW (root, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768 || std::wstring (buf, n) != before) return Status::fail ("containment_changed", "root moved");
    return Status::good();
}

std::int64_t bornOf (HANDLE h)
{
    BY_HANDLE_FILE_INFORMATION bi {};
    if (! GetFileInformationByHandle (h, &bi)) return 0;
    return (std::int64_t) ((std::uint64_t) bi.ftCreationTime.dwHighDateTime << 32 | bi.ftCreationTime.dwLowDateTime);
}
Status openParentChain (const RootRegistry& reg, const Root& root, const std::vector<std::string>& comps, bool create, OpenedParent& out,
                        std::vector<SafeWriter::CreatedDir>* created = nullptr)
{
    Handle cur = openRootDirLocked (root.path);
    if (! cur.valid()) return Status::fail (GetLastError() == ERROR_SHARING_VIOLATION ? "root_busy" : "root_unavailable", root.path);
    FileIdentity id; DWORD attrs = 0;
    if (! cur.valid() || ! identityOf (cur.h, id, &attrs)) return Status::fail ("root_unavailable", root.path);
    if (id != root.identity || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("root_swapped", root.path);
    if (reg.isProtected (id)) return Status::fail ("protected_identity", root.path);
    if (auto s = lockRootAncestors (reg, cur.h, out.locks); ! s.ok) return s;
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        LONG st = 0;
        constexpr ACCESS_MASK acc = FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES;
        // N15 SLD-G1a-021: an intermediate directory is created EXCLUSIVELY, so the caller knows exactly which ones it made
        bool made = false;
        Handle next;
        if (create) { next = openRel (cur.h, widen (comps[i]), acc, kFILE_CREATE, kFILE_DIRECTORY_FILE, kLockShare, &st); made = next.valid(); }
        if (! next.valid() && (! create || st == (LONG) 0xC0000035 /* STATUS_OBJECT_NAME_COLLISION */))
            next = openRel (cur.h, widen (comps[i]), acc, kFILE_OPEN, kFILE_DIRECTORY_FILE, kLockShare, &st);
        if (! next.valid()) return Status::fail (st == (LONG) 0xC0000043 /* STATUS_SHARING_VIOLATION */ ? "busy" : "open_failed", comps[i]);
        DWORD a = 0; FileIdentity nid;
        if (! identityOf (next.h, nid, &a)) return Status::fail ("identity_failed", comps[i]);
        if (a & FILE_ATTRIBUTE_REPARSE_POINT) return Status::fail ("reparse_point", comps[i]);
        if (reg.isProtected (nid)) return Status::fail ("protected_identity", comps[i]);   // checked BEFORE anything is created inside
        if (made && created)
        {
            std::string relSoFar; for (size_t k = 0; k <= i; ++k) relSoFar += (k ? "/" : "") + comps[k];
            created->push_back ({ relSoFar, nid, bornOf (next.h) });
        }
        out.locks.push_back (std::move (cur));                                       // keep every level locked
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

bool containedWin (HANDLE dir, const FileIdentity& rootId)
{
    wchar_t buf[32768];
    const DWORD n = GetFinalPathNameByHandleW (dir, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (n == 0 || n >= 32768) return false;
    const auto chain = ancestorIdentities (narrowW (std::wstring (buf, n)));
    return std::find (chain.begin(), chain.end(), rootId) != chain.end();
}

// N19 §6 D: true if the object carries any named data stream, or if that cannot be determined (then it is kept)
bool hasNamedStreams (HANDLE h)
{
    std::vector<std::uint8_t> buf (64 * 1024);
    if (! GetFileInformationByHandleEx (h, FileStreamInfo, buf.data(), (DWORD) buf.size())) return GetLastError() != ERROR_HANDLE_EOF;   // EOF: no streams (a folder)
    for (auto* e = reinterpret_cast<FILE_STREAM_INFO*> (buf.data());; e = reinterpret_cast<FILE_STREAM_INFO*> (reinterpret_cast<std::uint8_t*> (e) + e->NextEntryOffset))
    {
        const std::wstring n (e->StreamName, e->StreamNameLength / sizeof (wchar_t));
        if (n != L"::$DATA") return true;
        if (e->NextEntryOffset == 0) break;
    }
    return false;
}

bool deleteByHandle (HANDLE file)
{
    FILE_DISPOSITION_INFO di { TRUE };
    return SetFileInformationByHandle (file, FileDispositionInfo, &di, sizeof di) != 0;
}

WriteResult writeImpl (const RootRegistry& reg, const std::string& rootId, const std::string& rel, const Producer& produce, const std::string& expectSha,
                       bool replace, const std::function<void (const std::string&)>& hook, std::vector<SafeWriter::CreatedDir>* created = nullptr)
{
    WriteResult r;
    const RootPtr root = reg.find (rootId);
    if (! root) { r.status = Status::fail ("unknown_root", rootId); return r; }
    if (! isWritable (root->kind)) { r.status = Status::fail ("root_not_writable", rootId); return r; }
    if (replace && root->kind != RootKind::Data) { r.status = Status::fail ("replace_not_allowed", rootId); return r; }
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { r.status = s; return r; }
    if (auto s = reg.revalidate(); ! s.ok) { r.status = s; return r; }
    OpenedParent parent;
    if (auto s = openParentChain (reg, *root, comps, true, parent, created); ! s.ok) { r.status = s; return r; }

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
        if (written == 0 && hook) hook ("after_first_chunk");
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
    if (! containedWin (parent.dir.h, root->identity)) return abortTmp (Status::fail ("containment_changed", rel));
    if (auto s = reg.revalidate(); ! s.ok) return abortTmp (s);
    const LONG rs = renameRelative (tmp.h, parent.dir.h, parent.leaf, replace);
    if (rs < 0)
    {
        char code[16]; std::snprintf (code, sizeof code, "0x%08lX", (unsigned long) rs);
        return abortTmp (Status::fail (rs == kSTATUS_OBJECT_NAME_COLLISION ? "exists" : "publish_failed", rel + " ntstatus " + code));
    }
    if (! containedWin (parent.dir.h, root->identity))
    {   // defence in depth: cannot happen while the locks hold; never report success for a file outside the root
        deleteByHandle (tmp.h);
        r.status = Status::fail ("containment_changed", rel + " (after publish; removed)");
        return r;
    }
    DWORD links = 0, a = 0; identityOf (tmp.h, r.identity, &a, &links);
    r.born = bornOf (tmp.h);
    r.finalRelPath = rel; r.status = Status::good();
    return r;
}
} // namespace

// ================================================================ owned directories (Windows)
namespace
{
std::string joinWin (const std::string& rootPath, const std::string& rel)
{
    std::string r = rel; for (auto& c : r) if (c == '/') c = '\\';
    std::string b = rootPath; while (! b.empty() && (b.back() == '\\' || b.back() == '/')) b.pop_back();
    return b + "\\" + r;
}
RootPtr writableRoot (const RootRegistry& reg, const std::string& rootId, Status& st)
{
    const RootPtr root = reg.find (rootId);
    if (! root) { st = Status::fail ("unknown_root", rootId); return nullptr; }
    if (! isWritable (root->kind)) { st = Status::fail ("root_not_writable", rootId); return nullptr; }
    if (auto s = reg.revalidate(); ! s.ok) { st = s; return nullptr; }
    return root;
}
// N15 SLD-G1a-021: owned-tree cleanup and publication act ONLY on entries of the ownership ledger whose identity and
// type still match what the app created (positive evidence recorded at exclusive creation). Unknown entries -
// whatever their timestamps - are retained, never descended into, and reported. Every entry is checked and removed
// through one handle opened WITHOUT delete sharing, so it cannot be moved, renamed or deleted by anyone else between
// the check and the removal.
struct OwnedWalk { const RootRegistry& reg; const std::map<std::string, SafeWriter::OwnedEntry>& ledger; bool remove; std::vector<std::string> foreign; };
void keepForeign (OwnedWalk& w, const std::string& rel, const char* why) { w.foreign.push_back (rel + " (" + why + ")"); }
bool walkOwnedWin (OwnedWalk& w, HANDLE dir, const std::string& key, const std::string& shown, int depth, const std::wstring& skip = {})
{
    if (depth > 64) { keepForeign (w, shown, "too deep"); return false; }
    std::vector<std::wstring> names;
    std::vector<std::uint8_t> buf (64 * 1024);
    for (bool first = true;; first = false)
    {
        if (! GetFileInformationByHandleEx (dir, first ? FileFullDirectoryRestartInfo : FileFullDirectoryInfo, buf.data(), (DWORD) buf.size()))
        {
            if (GetLastError() == ERROR_NO_MORE_FILES) break;
            keepForeign (w, shown, "enumeration failed"); return false;
        }
        for (auto* e = reinterpret_cast<FILE_FULL_DIR_INFO*> (buf.data());; e = reinterpret_cast<FILE_FULL_DIR_INFO*> (reinterpret_cast<std::uint8_t*> (e) + e->NextEntryOffset))
        {
            std::wstring n (e->FileName, e->FileNameLength / sizeof (wchar_t));
            if (n != L"." && n != L".." && n != skip) names.push_back (n);
            if (e->NextEntryOffset == 0) break;
        }
    }
    bool clean = true;
    for (auto& n : names)
    {
        const std::string name = narrowW (n), k = key + name, rel = shown + name;
        Handle h = openRel (dir, n, DELETE | FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, kFILE_OPEN, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
        if (! h.valid()) { keepForeign (w, rel, "busy or unreadable"); clean = false; continue; }
        DWORD a = 0, links = 0; FileIdentity id;
        if (! identityOf (h.h, id, &a, &links)) { keepForeign (w, rel, "identity unavailable"); clean = false; continue; }
        const bool isDir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (a & FILE_ATTRIBUTE_REPARSE_POINT) { keepForeign (w, rel, "link"); clean = false; continue; }
        if (isDir && w.reg.isProtected (id)) { keepForeign (w, rel, "protected identity"); clean = false; continue; }
        const auto it = w.ledger.find (k);
        if (it == w.ledger.end()) { keepForeign (w, rel, "unknown: no ownership record"); clean = false; continue; }
        if (it->second.id != id || it->second.dir != isDir || (it->second.born == 0 || it->second.born != bornOf (h.h)))
        { keepForeign (w, rel, "identity differs from the ownership record"); clean = false; continue; }
        if (! isDir && links != 1) { keepForeign (w, rel, "multiple links"); clean = false; continue; }
        if (hasNamedStreams (h.h)) { keepForeign (w, rel, "named data stream (not written by this app; not discarded)"); clean = false; continue; }   // N19 §6 D
        if (isDir && ! walkOwnedWin (w, h.h, k + "/", rel + "/", depth + 1)) { clean = false; continue; }
        if (w.remove && ! deleteByHandle (h.h)) { keepForeign (w, rel, "delete failed"); clean = false; }
    }
    return clean;
}
std::string residueText (const std::vector<std::string>& f)
{
    std::string d; for (size_t i = 0; i < f.size() && i < 20; ++i) d += (i ? "; " : "") + f[i];
    if (f.size() > 20) d += "; +" + std::to_string (f.size() - 20) + " more";
    return d;
}
} // namespace

ReadHandle openReadBeneath (const std::string& rootPath, const FileIdentity& rootId, const std::string& rel, bool allowRename)
{
    ReadHandle r;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { r.status = s; return r; }
    HANDLE rh = CreateFileW (widen (rootPath).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Handle cur (rh);
    FileIdentity id; DWORD a = 0;
    if (! cur.valid() || ! sld::fs::identityOf (cur.h, id, &a)) { r.status = Status::fail ("root_unavailable", rootPath); return r; }
    if (id != rootId || (a & FILE_ATTRIBUTE_REPARSE_POINT)) { r.status = Status::fail ("root_swapped", rootPath); return r; }
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        LONG st = 0;
        Handle next = openRel (cur.h, widen (comps[i]), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_DIRECTORY_FILE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &st);
        if (! next.valid()) { r.status = Status::fail (st == (LONG) 0xC0000034 || st == (LONG) 0xC000003A ? "missing" : "open_failed", comps[i]); return r; }
        DWORD na = 0; FileIdentity nid;
        if (! sld::fs::identityOf (next.h, nid, &na) || (na & FILE_ATTRIBUTE_REPARSE_POINT)) { r.status = Status::fail ("link", comps[i]); return r; }
        cur = std::move (next);
    }
    LONG st = 0;
    Handle f = openRel (cur.h, widen (comps.back()), FILE_READ_DATA | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_NON_DIRECTORY_FILE, FILE_SHARE_READ | (allowRename ? FILE_SHARE_DELETE : 0), &st);
    if (! f.valid())
    {
        r.status = Status::fail (st == (LONG) 0xC0000043 ? "busy" : (st == (LONG) 0xC0000034 || st == (LONG) 0xC000003A) ? "missing"
                                 : st == (LONG) 0xC00000BA ? "not_regular" : "open_failed", rel);
        return r;
    }
    DWORD fa = 0;
    if (! sld::fs::identityOf (f.h, r.identity, &fa)) { r.status = Status::fail ("identity_failed", rel); return r; }
    if (fa & FILE_ATTRIBUTE_REPARSE_POINT) { r.status = Status::fail ("link", rel); return r; }
    if (fa & FILE_ATTRIBUTE_DIRECTORY) { r.status = Status::fail ("not_regular", rel); return r; }
    r.native = (std::intptr_t) f.h; f.h = INVALID_HANDLE_VALUE;
    r.status = Status::good();
    return r;
}

void closeReadHandle (ReadHandle& h) { if (h.native != -1 && h.native != 0) CloseHandle ((HANDLE) h.native); h.native = -1; }

// ================================================================ read-only directory listing (Windows, L0b)
DirListing listBeneath (const std::string& rootPath, const FileIdentity& rootId, const std::string& relDir, std::size_t maxEntries)
{
    DirListing r;
    std::vector<std::string> comps;
    if (! relDir.empty()) { if (auto s = splitRelativePath (relDir, comps); ! s.ok) { r.status = s; return r; } }
    HANDLE rh = CreateFileW (widen (rootPath).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Handle cur (rh);
    FileIdentity id; DWORD a = 0;
    if (! cur.valid() || ! sld::fs::identityOf (cur.h, id, &a)) { r.status = Status::fail ("root_unavailable", rootPath); return r; }
    if (id != rootId || (a & FILE_ATTRIBUTE_REPARSE_POINT)) { r.status = Status::fail ("root_swapped", rootPath); return r; }
    for (const auto& c : comps)
    {
        LONG st = 0;
        Handle next = openRel (cur.h, widen (c), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_DIRECTORY_FILE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &st);
        if (! next.valid()) { r.status = Status::fail (st == (LONG) 0xC0000034 || st == (LONG) 0xC000003A ? "missing" : st == (LONG) 0xC0000103 ? "not_a_directory" : "open_failed", c); return r; }
        DWORD na = 0; FileIdentity nid;
        if (! sld::fs::identityOf (next.h, nid, &na) || (na & FILE_ATTRIBUTE_REPARSE_POINT)) { r.status = Status::fail ("link", c); return r; }
        cur = std::move (next);
    }
    if (! sld::fs::identityOf (cur.h, r.dirId)) { r.status = Status::fail ("list_failed", relDir); return r; }
    const auto toNs = [] (LARGE_INTEGER t) { return plat::fileTimeToUnixNs (t.QuadPart); };
    std::vector<std::uint8_t> buf (64 * 1024);
    bool extd = true, first = true;
    for (;;)
    {
        const auto cls = extd ? (first ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo) : (first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo);
        if (! GetFileInformationByHandleEx (cur.h, cls, buf.data(), (DWORD) buf.size()))
        {
            const DWORD e = GetLastError();
            if (e == ERROR_NO_MORE_FILES) break;
            if (extd && first && (e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_FUNCTION)) { extd = false; continue; }   // e.g. FAT
            r.status = Status::fail ("list_failed", relDir + " (" + std::to_string (e) + ")"); return r;
        }
        first = false;
        for (size_t off = 0;;)
        {
            DirEntry e; DWORD attrs = 0, next = 0; LARGE_INTEGER lw {}, ch {}, eof {}; std::wstring name;
            if (extd)
            {
                const auto* d = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*> (buf.data() + off);
                attrs = d->FileAttributes; lw = d->LastWriteTime; ch = d->ChangeTime; eof = d->EndOfFile; next = d->NextEntryOffset;
                name.assign (d->FileName, d->FileNameLength / sizeof (WCHAR));
                std::uint64_t lo = 0, hi = 0; std::memcpy (&lo, d->FileId.Identifier, 8); std::memcpy (&hi, d->FileId.Identifier + 8, 8);
                e.id = { r.dirId.volume, hi, lo };
            }
            else
            {
                const auto* d = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*> (buf.data() + off);
                attrs = d->FileAttributes; lw = d->LastWriteTime; ch = d->ChangeTime; eof = d->EndOfFile; next = d->NextEntryOffset;
                name.assign (d->FileName, d->FileNameLength / sizeof (WCHAR));
                e.id = { r.dirId.volume, 0, (std::uint64_t) d->FileId.QuadPart }; e.weakId = true;
            }
            if (name != L"." && name != L"..")
            {
                e.name = narrowW (name);
                if (! name.empty() && WideCharToMultiByte (CP_UTF8, WC_ERR_INVALID_CHARS, name.data(), (int) name.size(), nullptr, 0, nullptr, nullptr) <= 0)
                    e.badName = true;                                              // unpaired surrogate: no exact UTF-8 name
                e.kind = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) ? DirEntry::Link : (attrs & FILE_ATTRIBUTE_DIRECTORY) ? DirEntry::Dir
                       : (attrs & FILE_ATTRIBUTE_DEVICE) ? DirEntry::Other : DirEntry::File;
                e.size = (std::uint64_t) eof.QuadPart; e.mtimeNs = toNs (lw); e.ctimeNs = toNs (ch);
                if (r.entries.size() >= maxEntries) { r.status = Status::fail ("too_many_entries", relDir); r.entries.clear(); return r; }
                r.entries.push_back (std::move (e));
            }
            if (next == 0) break;
            off += next;
        }
    }
    r.status = Status::good();
    return r;
}

// ================================================================ directory locks (Windows)
DirLock::~DirLock() { for (auto* h : handles_) if (h && h != INVALID_HANDLE_VALUE) CloseHandle ((HANDLE) h); }

bool DirLock::stillValid() const
{
    if (! status.ok || handles_.empty()) return false;
    HANDLE dir = (HANDLE) handles_.back();
    FileIdentity id; DWORD a = 0;
    if (! sld::fs::identityOf (dir, id, &a) || id != identity) return false;
    return containedWin (dir, rootId_);
}

std::unique_ptr<DirLock> SafeWriter::lockDirectory (const std::string& rootId, const std::string& relDir) const
{
    std::unique_ptr<DirLock> L (new DirLock());
    const RootPtr root = writableRoot (reg_, rootId, L->status); if (! root) return L;
    L->rootId_ = root->identity;
    std::vector<std::string> comps;
    if (! relDir.empty()) { if (auto s = splitRelativePath (relDir, comps); ! s.ok) { L->status = s; return L; } }
    comps.push_back ("x");                                       // openParentChain stops at the parent of the last component
    OpenedParent parent;
    if (auto s = openParentChain (reg_, *root, comps, true, parent); ! s.ok) { L->status = s; return L; }
    for (auto& h : parent.locks) { L->handles_.push_back (h.h); h.h = INVALID_HANDLE_VALUE; }
    DWORD a = 0; sld::fs::identityOf (parent.dir.h, L->identity, &a);
    L->handles_.push_back (parent.dir.h); parent.dir.h = INVALID_HANDLE_VALUE;
    L->absPath = relDir.empty() ? root->path : joinWin (root->path, relDir);
    L->status = Status::good();
    return L;
}

SafeWriter::DirResult SafeWriter::makePrivateDir (const std::string& rootId, const std::string& rel, bool lowLabel) const
{
    DirResult d;
    const RootPtr root = writableRoot (reg_, rootId, d.status); if (! root) return d;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { d.status = s; return d; }
    OpenedParent parent;
    if (auto s = openParentChain (reg_, *root, comps, true, parent); ! s.ok) { d.status = s; return d; }
    {   // N18 (ADV18-11): ownership needs stable file identities. FAT/exFAT derive file ids from directory-entry
        // positions (reused at once) and tunnel creation times, so a foreign object could match a record there:
        // private (staging / scratch) folders are refused on volumes without persistent file ids.
        DWORD fsFlags = 0;
        if (! GetVolumeInformationByHandleW (parent.dir.h, nullptr, 0, nullptr, nullptr, &fsFlags, nullptr, 0) || ! (fsFlags & FILE_SUPPORTS_OPEN_BY_FILE_ID))
        { d.status = Status::fail ("unstable_file_identities", rel + " (this file system has no persistent file ids, e.g. FAT/exFAT)"); return d; }
    }
    LONG st = 0;
    Handle h = openRel (parent.dir.h, parent.leaf, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_OWNER | WRITE_DAC,
                        kFILE_CREATE, kFILE_DIRECTORY_FILE, kLockShare, &st);
    if (! h.valid()) { d.status = Status::fail (st == kSTATUS_OBJECT_NAME_COLLISION ? "exists" : "create_failed", rel); return d; }
    // N18 (ADV18R3-2): a refusal after the folder was created removes it through the creating handle (it can only hold
    // what this call created); if that fails the report says it was retained
    auto refuse = [&] (const std::string& code, const std::string& detail) -> DirResult
    {   // re-opened with DELETE (the creating handle shares no delete); removed only if it is still the new folder
        h = Handle();
        Handle del = openRel (parent.dir.h, parent.leaf, DELETE | FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, kFILE_OPEN, kFILE_DIRECTORY_FILE, kLockShare);
        FileIdentity now; DWORD na = 0;
        const bool removed = del.valid() && sld::fs::identityOf (del.h, now, &na) && now == d.identity && ! (na & FILE_ATTRIBUTE_REPARSE_POINT) && deleteByHandle (del.h);
        d.status = Status::fail (code, detail + (removed ? " (the new folder was removed)" : " (the new folder was retained: " + rel + ")"));
        return d;
    };
    DWORD a = 0; sld::fs::identityOf (h.h, d.identity, &a);
    if (lowLabel)
    {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (! ConvertStringSecurityDescriptorToSecurityDescriptorW (L"S:(ML;OICI;NW;;;LW)", SDDL_REVISION_1, &sd, nullptr)) return refuse ("sddl_failed", rel);
        PACL sacl = nullptr; BOOL present = FALSE, defaulted = FALSE;
        GetSecurityDescriptorSacl (sd, &present, &sacl, &defaulted);
        const DWORD rc = SetSecurityInfo (h.h, SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl);
        LocalFree (sd);
        if (rc != ERROR_SUCCESS) return refuse ("label_failed", std::to_string (rc));
    }
    if (! containedWin (parent.dir.h, root->identity)) return refuse ("containment_changed", rel);
    const std::int64_t born = bornOf (h.h);
    if (born == 0) return refuse ("creation_time_unavailable", rel);
    openLedger (rootId, rel, d.identity, born);
    d.token = randomToken() + randomToken();
    {
        const auto wr = createNew (rootId, rel + "/.sld-owned", std::vector<std::uint8_t> (d.token.begin(), d.token.end()));
        if (! wr.status.ok) { dropLedger (rootId, d.identity); return refuse ("marker_failed", wr.status.error); }
    }
    d.absPath = joinWin (root->path, rel); d.status = Status::good();
    return d;
}

Status SafeWriter::identityOf (const std::string& rootId, const std::string& rel, FileIdentity& out) const
{
    Status st; const RootPtr root = writableRoot (reg_, rootId, st); if (! root) return st;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) return s;
    OpenedParent parent;
    if (auto s = openParentChain (reg_, *root, comps, false, parent); ! s.ok) return s;
    Handle h = openRel (parent.dir.h, parent.leaf, FILE_READ_ATTRIBUTES, kFILE_OPEN, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    if (! h.valid()) return Status::fail ("missing", rel);
    DWORD a = 0; if (! sld::fs::identityOf (h.h, out, &a)) return Status::fail ("identity_failed", rel);
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) return Status::fail ("reparse_point", rel);
    return Status::good();
}

Status SafeWriter::removeOwnedTree (const std::string& rootId, const std::string& rel, const FileIdentity& expected, const std::string& token) const
{
    if (! ownerTokenMatches (reg_, rootId, rel, token)) return Status::fail ("not_owned", rel + " (marker)");
    Status st; const RootPtr root = writableRoot (reg_, rootId, st); if (! root) return st;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) return s;
    OpenedParent parent;
    if (auto s = openParentChain (reg_, *root, comps, false, parent); ! s.ok) return s;
    Handle h = openRel (parent.dir.h, parent.leaf, DELETE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_DIRECTORY_FILE, kLockShare);
    if (! h.valid()) return Status::fail ("missing", rel);
    DWORD a = 0; FileIdentity id;
    if (! sld::fs::identityOf (h.h, id, &a) || id != expected || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("not_owned", rel);
    if (reg_.isProtected (id)) return Status::fail ("protected_identity", rel);
    Ledger l; std::string inside;
    const bool haveLedger = findLedger (rootId, rel, l, inside) && inside.empty() && l.owned == expected;
    if (! haveLedger) l.entries.clear();                          // no ownership record: nothing is removed
    if (haveLedger && (l.ownedBorn == 0 || l.ownedBorn != bornOf (h.h))) return Status::fail ("not_owned", rel + " (identity differs from the ownership record)");
    OwnedWalk w { reg_, l.entries, true, {} };
    if (! walkOwnedWin (w, h.h, "", rel + "/", 0, widen (".sld-owned")))
        return Status::fail ("foreign_residue_retained", residueText (w.foreign));   // marker kept: ownership stays provable
    {   // N17 (ADV-2): the marker is deleted only if the object under that name IS the marker we created (ownership
        // record: identity + creation instant, one link), through the very handle that was checked (opened without
        // sharing, so it cannot be swapped). Its handle is CLOSED before the folder is deleted.
        LONG ms = 0;
        Handle m = openRel (h.h, widen (".sld-owned"), DELETE | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_NON_DIRECTORY_FILE, 0, &ms);
        if (m.valid())
        {
            DWORD ma = 0, ml = 0; FileIdentity mid; const auto it = l.entries.find (".sld-owned");
            if (! sld::fs::identityOf (m.h, mid, &ma, &ml) || (ma & FILE_ATTRIBUTE_REPARSE_POINT) || ml != 1 || it == l.entries.end() || it->second.dir
                || it->second.id != mid || it->second.born == 0 || it->second.born != bornOf (m.h))
                return Status::fail ("foreign_residue_retained", rel + "/.sld-owned: identity differs from the ownership record");
            if (! deleteByHandle (m.h)) return Status::fail ("delete_failed", rel + "/.sld-owned");
        }
        else if (ms != (LONG) 0xC0000034 /* STATUS_OBJECT_NAME_NOT_FOUND */) return Status::fail ("foreign_residue_retained", rel + "/.sld-owned: busy or unreadable");
    }
    if (! deleteByHandle (h.h)) return Status::fail ("foreign_residue_retained", rel + " (not empty)");
    dropLedger (rootId, expected);
    return Status::good();
}

// N18 (ADV18-6/8): a publication is exactly what the app wrote. After the rename every app-written file of the
// publication is re-opened at its destination (deny-write while it is read), must still be the recorded object, and
// must hash to the SHA-256 recorded when the app wrote it; otherwise the publication is moved back.
std::string hashHandleWin (HANDLE f)
{
    sd::Sha256 sha; std::vector<std::uint8_t> buf (1 << 20); LARGE_INTEGER zero {};
    if (! SetFilePointerEx (f, zero, nullptr, FILE_BEGIN)) return {};
    for (;;) { DWORD got = 0; if (! ReadFile (f, buf.data(), (DWORD) buf.size(), &got, nullptr)) return {}; if (got == 0) break; sha.update (buf.data(), got); }
    return sha.finishHex();
}
Status contentFileWin (HANDLE parent, const std::wstring& name, const SafeWriter::OwnedEntry& e, const std::string& shown, std::vector<Handle>* hold = nullptr)
{
    Handle f = openRel (parent, name, FILE_READ_DATA | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_NON_DIRECTORY_FILE, FILE_SHARE_READ | FILE_SHARE_DELETE);
    FileIdentity id; DWORD a = 0, l = 0;
    if (! f.valid() || ! identityOf (f.h, id, &a, &l) || id != e.id || l != 1 || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("content_changed", shown + " (missing, busy or replaced)");
    if (e.sha.empty() || hashHandleWin (f.h) != e.sha) return Status::fail ("content_changed", shown + " (bytes differ from what the app wrote and verified)");
    if (hold) hold->push_back (std::move (f));   // stays deny-write until the caller releases it
    return Status::good();
}
Status contentCheckWin (HANDLE dirRoot, HANDLE fileParent, const std::wstring& fileLeaf, bool isDir, const std::map<std::string, SafeWriter::OwnedEntry>& entries,
                        const std::string& inside, const std::string& shown, std::vector<Handle>* hold = nullptr)
{
    if (! isDir) return contentFileWin (fileParent, fileLeaf, entries.at (inside), shown, hold);
    const std::string prefix = inside.empty() ? std::string() : inside + "/";
    for (auto& [k, e] : entries)
    {
        if (e.dir || k.size() <= prefix.size() || k.compare (0, prefix.size(), prefix) != 0) continue;
        std::vector<std::string> parts; { std::string cur; for (char c : k.substr (prefix.size())) { if (c == '/') { parts.push_back (cur); cur.clear(); } else cur += c; } parts.push_back (cur); }
        std::vector<Handle> chain; HANDLE at = dirRoot;
        for (size_t i = 0; i + 1 < parts.size(); ++i)
        {
            Handle n = openRel (at, widen (parts[i]), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, kFILE_OPEN, kFILE_DIRECTORY_FILE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
            if (! n.valid()) return Status::fail ("content_changed", shown + "/" + k.substr (prefix.size()) + " (missing)");
            at = n.h; chain.push_back (std::move (n));
        }
        if (auto st = contentFileWin (at, widen (parts.back()), e, shown + "/" + k.substr (prefix.size()), hold); ! st.ok) return st;
    }
    return Status::good();
}

Status SafeWriter::publishOwned (const std::string& rootId, const std::string& fromRel, const std::string& toRel, const FileIdentity& expected) const
{
    Status st; const RootPtr root = writableRoot (reg_, rootId, st); if (! root) return st;
    std::vector<std::string> fc, tc;
    if (auto s = splitRelativePath (fromRel, fc); ! s.ok) return s;
    if (auto s = splitRelativePath (toRel, tc); ! s.ok) return s;
    Ledger l; std::string inside;
    if (! findLedger (rootId, fromRel, l, inside)) return Status::fail ("not_owned", fromRel + " (no ownership record)");
    if (inside.empty() ? l.owned != expected : (! l.entries.count (inside) || l.entries.at (inside).id != expected))
        return Status::fail ("not_owned", fromRel + " (identity differs from the ownership record)");
    OpenedParent from, to;
    if (auto s = openParentChain (reg_, *root, fc, false, from); ! s.ok) return s;
    if (auto s = openParentChain (reg_, *root, tc, true, to); ! s.ok) return s;
    Handle h = openRel (from.dir.h, from.leaf, DELETE | FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, kFILE_OPEN, 0, kLockShare);
    if (! h.valid()) return Status::fail ("missing", fromRel);
    DWORD a = 0, links = 0; FileIdentity id;
    if (! sld::fs::identityOf (h.h, id, &a, &links) || id != expected || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("not_owned", fromRel);
    if (reg_.isProtected (id)) return Status::fail ("protected_identity", fromRel);
    const bool isDir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (! inside.empty() && (l.entries.at (inside).dir != isDir || (l.entries.at (inside).born == 0 || l.entries.at (inside).born != bornOf (h.h))))
        return Status::fail ("not_owned", fromRel + " (identity differs from the ownership record)");
    if (inside.empty() && (! isDir || l.ownedBorn == 0 || l.ownedBorn != bornOf (h.h))) return Status::fail ("not_owned", fromRel + " (identity differs from the ownership record)");
    const std::string key = inside.empty() ? std::string() : inside + "/";
    auto validate = [&]() -> Status
    {   // N18 self-review: identity and link count are RE-READ through the handle each time (a link added after the
        // first validation must be seen at the destination)
        DWORD a2 = 0, l2 = 0; FileIdentity i2;
        if (! sld::fs::identityOf (h.h, i2, &a2, &l2) || i2 != expected || (a2 & FILE_ATTRIBUTE_REPARSE_POINT)) return Status::fail ("not_owned", fromRel);
        if (! isDir) return l2 == 1 ? Status::good() : Status::fail ("multiple_links", fromRel);
        OwnedWalk w { reg_, l.entries, false, {} };
        if (! walkOwnedWin (w, h.h, key, fromRel + "/", 0)) return Status::fail ("foreign_content", residueText (w.foreign));
        return Status::good();
    };
    if (auto s = validate(); ! s.ok) return s;
    if (testHook) testHook ("publish_validated");
    if (! containedWin (to.dir.h, root->identity)) return Status::fail ("containment_changed", toRel);
    // N18 (ADV18R3-1): the publication first moves (no-replace) to a PRIVATE name in the destination folder and is
    // re-validated and re-hashed THERE; the export name is used only by a final no-replace rename of content that was
    // verified at the destination and is held deny-write (Windows) until after that rename. A failed check moves it
    // back to the staging name; if that is blocked it stays under the private name and the report says so - the
    // export name never holds unverified content.
    const std::string privName = ".sld-pub-" + randomToken();
    const std::string privRel = (tc.size() > 1 ? toRel.substr (0, toRel.size() - tc.back().size()) : std::string()) + privName;
    const LONG rs = renameRelative (h.h, to.dir.h, widen (privName), false);
    if (rs < 0) return Status::fail ("publish_failed", toRel + " (not moved: it is still at " + fromRel + ")");
    if (testHook) testHook ("published");
    std::string where = privRel;
    std::vector<Handle> held;
    auto back = [&] (const std::string& code, const std::string& why) -> Status
    {
        held.clear();
        // N18 (ADV18R4-5): a folder cannot be renamed while another process has a file inside it open (e.g. an
        // indexer or a virus scanner); a short bounded retry covers such brief opens
        auto moveTo = [&] (HANDLE dir, const std::wstring& name) -> LONG
        {
            LONG r = 0;
            for (int i = 0; i < 20; ++i)
            {
                r = renameRelative (h.h, dir, name, false);
                if (r >= 0 || (r != (LONG) 0xC0000022 /* ACCESS_DENIED */ && r != (LONG) 0xC0000043 /* SHARING_VIOLATION */)) break;
                Sleep (50);
            }
            return r;
        };
        const LONG rb = moveTo (from.dir.h, from.leaf);
        if (rb >= 0) return Status::fail (code, why + " (moved back to " + fromRel + ")");
        if (where == toRel)
        {   // never left at the export name if it can be helped: a fresh private name in the destination folder
            std::string fresh; try { fresh = ".sld-pub-" + randomToken(); } catch (...) {}
            if (! fresh.empty() && moveTo (to.dir.h, widen (fresh)) >= 0)
                where = (tc.size() > 1 ? toRel.substr (0, toRel.size() - tc.back().size()) : std::string()) + fresh;
        }
        const bool atExport = where == toRel;
        return Status::fail ("publish_rollback_failed", code + ": " + why + "; NOT moved back (" + (rb == kSTATUS_OBJECT_NAME_COLLISION ? std::string ("the original name is now taken") : std::string ("move failed"))
                                                         + ") - " + (atExport ? "VERIFICATION FAILED and it could not be moved (files in it are open by another process): " + toRel + " is NOT a valid export"
                                                                              : "the publication is retained at " + where) + ", nothing was replaced or deleted");
    };
    if (! containedWin (to.dir.h, root->identity)) return back ("containment_changed", toRel + " (after publish)");
    if (auto s = validate(); ! s.ok) return back ("foreign_content", s.detail + " (inserted during publication)");
    // a single file stays open deny-write (rename allowed) from its hash until after the final rename; NTFS does not
    // rename a FOLDER while files inside it are open, so a folder's files are re-hashed once more after the rename
    if (auto s = contentCheckWin (h.h, to.dir.h, widen (privName), isDir, l.entries, inside, toRel, isDir ? nullptr : &held); ! s.ok) return back ("content_changed", s.detail);
    if (testHook) testHook ("publish_verified");
    const LONG rf = renameRelative (h.h, to.dir.h, to.leaf, false);
    if (rf < 0) return back (rf == kSTATUS_OBJECT_NAME_COLLISION ? "exists" : "publish_failed", toRel);
    where = toRel;
    if (! containedWin (to.dir.h, root->identity)) return back ("containment_changed", toRel + " (after publish)");
    if (auto s = validate(); ! s.ok) return back ("foreign_content", s.detail + " (inserted during publication)");
    if (isDir) { if (auto s = contentCheckWin (h.h, to.dir.h, to.leaf, true, l.entries, inside, toRel); ! s.ok) return back ("content_changed", s.detail); }
    held.clear();
    ledgerMoved (rootId, fromRel, toRel, l, inside);
    return Status::good();
}

WriteResult SafeWriter::createNew (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, false, testHook, &d); recordWrite (rootId, r, d); return r; }
WriteResult SafeWriter::createNewStream (const std::string& rootId, const std::string& rel, const Producer& p, const std::string& expectSha) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, p, expectSha, false, testHook, &d); recordWrite (rootId, r, d); return r; }
WriteResult SafeWriter::replaceOwn (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, true, testHook, &d); recordWrite (rootId, r, d); return r; }
WriteResult SafeWriter::replaceOwnStream (const std::string& rootId, const std::string& rel, const Producer& p) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, p, {}, true, testHook, &d); recordWrite (rootId, r, d); return r; }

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

// N20 R2-13: read-only directory opens beneath a root, without updating access times where permitted
Fd openDirNoAtime (int at, const char* name)
{
#ifdef O_NOATIME
    { Fd f (::openat (at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NOATIME)); if (f.valid() || errno != EPERM) return f; }
#endif
    return Fd (::openat (at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
}

Fd openRootDir (const std::string& path)
{
#ifdef O_NOATIME   // N20 R2-13: opening/listing a root never updates its access time where the kernel allows it
    { Fd f (::open (path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NOATIME)); if (f.valid() || errno != EPERM) return f; }
#endif
    return Fd (::open (path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
}

std::vector<FileIdentity> ancestorIdentities (const std::string& path)
{
    std::vector<FileIdentity> out;
    Fd cur = openRootDir (path);
    for (int depth = 0; cur.valid() && depth < 4096; ++depth)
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
// N20 R5-01: ".." walks the MOUNT tree. A bind mount of a folder from inside a source shows that folder elsewhere, and a
// walk from there never passes the source root. So a location is provable only if the mount that contains it mounts a
// whole filesystem (mountinfo root "/"); a bind of a sub-tree (root other than "/") - or no readable mountinfo - is not.
// (Fails closed also for e.g. btrfs sub-volume mounts: Linux is CI-only; the product target is Windows.)
bool mountRootIsWhole (const std::string& path, bool parentOfNewFolder)
{
#ifdef __linux__
    // N20 R6-03: EVERY mount the ".." walk crosses (the mount containing each ancestor of the location) must mount a
    // whole filesystem (root "/") that is mounted nowhere else (its device appears once in mountinfo). A filesystem that
    // is also mounted inside a source (bind or second mount) would otherwise be reachable from outside it.
    char real[PATH_MAX];
    if (! ::realpath (path.c_str(), real)) return false;
    const std::string target (real);
    std::ifstream mi ("/proc/self/mountinfo");
    if (! mi) return false;
    auto unescape = [] (const std::string& x)
    {   // mountinfo escapes space, tab, newline and backslash as \ooo
        std::string o;
        for (size_t i = 0; i < x.size(); ++i)
            if (x[i] == '\\' && i + 3 < x.size() && std::isdigit ((unsigned char) x[i + 1]))
            { o += (char) std::stoi (x.substr (i + 1, 3), nullptr, 8); i += 3; }
            else o += x[i];
        return o;
    };
    struct M { std::string dev, root, mnt, type, source; };
    std::vector<M> ms; std::map<std::string, int> devCount;
    std::string line;
    while (std::getline (mi, line))
    {
        std::istringstream ls (line); std::string id, parent; M m;
        if (! (ls >> id >> parent >> m.dev >> m.root >> m.mnt)) continue;
        if (const auto dash = line.find (" - "); dash != std::string::npos) { std::istringstream ts (line.substr (dash + 3)); ts >> m.type >> m.source; m.source = unescape (m.source); }
        m.root = unescape (m.root); m.mnt = unescape (m.mnt);
        ++devCount[m.dev]; ms.push_back (m);
    }
    if (ms.empty()) return false;
    auto containing = [&] (const std::string& p) -> const M*
    {
        const M* best = nullptr;
        for (auto& m : ms)
        {
            const bool c = m.mnt == "/" || p == m.mnt || (p.size() > m.mnt.size() && p.compare (0, m.mnt.size(), m.mnt) == 0 && p[m.mnt.size()] == '/');
            if (c && (! best || m.mnt.size() >= best->mnt.size())) best = &m;   // later lines win ties (over-mounts)
        }
        return best;
    };
    // N20 R7-02/R8-02: only local block filesystems on a real device are provable - an ALLOW-list (a deny-list missed
    // types), and never one backed by a file (loop) or a network block device: its writes would land in a file that may
    // itself sit inside a source (an image file mounted from a sample library).
    auto stacked = [&ms] (const std::string& t) { (void) ms; static const char* ok[] = { "ext2", "ext3", "ext4", "xfs", "f2fs", "jfs", "reiserfs", "tmpfs", "ramfs" };   // N20 R10-02: no btrfs (anonymous 0:N device: its backing cannot be traced)
                                                  for (auto* x : ok) if (t == x) return false; return true; };
    // N20 R9-02: judged by the DEVICE NUMBER (mountinfo field 3), not the source name: loop (major 7) and nbd (43)
    // directly, or anywhere below a device-mapper/md/partition stack (sysfs slaves / parent disk). Unknown: file-backed.
    std::function<bool (const std::string&, int)> backed = [&backed] (const std::string& majmin, int depth) -> bool
    {
        if (depth > 16) return true;
        const auto colon = majmin.find (':'); if (colon == std::string::npos) return true;
        const int major = std::atoi (majmin.substr (0, colon).c_str());
        if (major == 7 || major == 43) return true;
        if (major == 0) return true;                                    // N20 R10-02: anonymous device - backing unknown (tmpfs/ramfs are allowed by type below)
        const std::string dir = "/sys/dev/block/" + majmin;
        std::error_code ec;
        if (! std::filesystem::exists (dir, ec)) return true;
        auto devOf = [] (const std::filesystem::path& p) { std::ifstream f (p / "dev"); std::string d; f >> d; return d; };
        if (std::filesystem::exists (std::filesystem::path (dir) / "partition", ec))
        {   // a partition: judge the disk it belongs to
            const auto parent = std::filesystem::canonical (dir, ec).parent_path();
            const auto d = ec ? std::string() : devOf (parent);
            return d.empty() ? true : backed (d, depth + 1);
        }
        const auto slaves = std::filesystem::path (dir) / "slaves";
        if (std::filesystem::exists (slaves, ec))
            for (auto& e : std::filesystem::directory_iterator (slaves, ec))
            {
                const auto n = e.path().filename().string();
                if (n.rfind ("loop", 0) == 0 || n.rfind ("nbd", 0) == 0) return true;
                const auto d = devOf (std::filesystem::path ("/sys/class/block") / n);
                if (d.empty() || backed (d, depth + 1)) return true;
            }
        return false;
    };
    auto fileBacked = [&backed] (const M& m)
    {
        if (m.type == "tmpfs" || m.type == "ramfs") return false;     // memory, not a file
        return m.source.rfind ("/dev/loop", 0) == 0 || m.source.rfind ("/dev/nbd", 0) == 0 || backed (m.dev, 0);
    };
    if (const M* r = containing ("/"); ! r || r->root != "/" || devCount[r->dev] != 1 || stacked (r->type) || fileBacked (*r)) return false;
    // N20 R10-01: nothing may be mounted BELOW the location either - writes into a sub-folder would otherwise cross into
    // whatever is mounted there (a bind mount of a source folder, an image of a source). Re-checked on every write.
    // N20 R12-04: not for the PARENT of a folder about to be created - a mount in an unrelated sibling is not below the
    // new folder, which is then registered (and so proven, this rule included) by itself
    if (! parentOfNewFolder)
        for (auto& m : ms) if (m.mnt.size() > target.size() && m.mnt.compare (0, target.size(), target) == 0 && (target == "/" || m.mnt[target.size()] == '/')) return false;
    for (size_t at = 0;;)
    {   // "/" (above), then each longer prefix up to the location itself
        const auto cut = target.find ('/', at + 1);
        const std::string prefix = target.substr (0, cut == std::string::npos ? target.size() : std::max<size_t> (cut, 1));
        const M* m = containing (prefix);
        if (! m || m->root != "/" || devCount[m->dev] != 1 || stacked (m->type) || fileBacked (*m)) return false;
        if (cut == std::string::npos) break;
        at = cut;
    }
    return true;
#else
    (void) path; (void) parentOfNewFolder; return true;
#endif
}

// N20 R4-02: the folder is not reached through a final link (no-follow and following opens are the same folder), and
// EVERY ancestor up to "/" could be opened (a chain cut short by an unreadable folder or by depth proves nothing)
bool linkTextResolutionImpl (const std::string& path, std::string& out)
{   // N20 R17-01: where `path` leads AS TEXT, following every symbolic link on it - also a DANGLING one (readlink still
    // names its target). True if at least one link was followed.
    auto lexical = [] (const std::string& p)
    {
        std::vector<std::string> parts; size_t i = 0;
        while (i <= p.size())
        {
            size_t j = p.find ('/', i); if (j == std::string::npos) j = p.size();
            const std::string c = p.substr (i, j - i);
            if (c == "..") { if (! parts.empty()) parts.pop_back(); }
            else if (! c.empty() && c != ".") parts.push_back (c);
            i = j + 1;
        }
        std::string r; for (auto& c : parts) r += "/" + c;
        return r.empty() ? std::string ("/") : r;
    };
    std::string cur = lexical (path);
    bool changed = false;
    for (int hop = 0; hop < 40; ++hop)
    {
        bool followed = false;
        for (size_t end = cur.find ('/', 1);; end = cur.find ('/', end + 1))
        {
            const std::string prefix = cur.substr (0, end == std::string::npos ? cur.size() : end);
            struct stat st {};
            if (::lstat (prefix.c_str(), &st) != 0) break;                          // nothing below can be a link
            if (S_ISLNK (st.st_mode))
            {
                char buf[4096]; const ssize_t n = ::readlink (prefix.c_str(), buf, sizeof buf - 1);
                if (n <= 0) break;
                std::string t (buf, (size_t) n);
                if (t[0] != '/') t = prefix.substr (0, prefix.find_last_of ('/') + 1) + t;   // relative to the link's folder
                cur = lexical (t + (end == std::string::npos ? std::string() : cur.substr (end)));
                changed = followed = true;
                break;
            }
            if (end == std::string::npos) break;
        }
        if (! followed) break;
    }
    out = cur;
    return changed;
}
bool linkTargetImpl (const std::string& path, std::string& target)
{   // N20 R15-02: is the FINAL component a link; if so, the folder it leads to
    std::string p = path; while (p.size() > 1 && p.back() == '/') p.pop_back();
    struct stat lst {}; if (::lstat (p.c_str(), &lst) != 0 || ! S_ISLNK (lst.st_mode)) return false;
    target.clear();
    if (char* r = ::realpath (p.c_str(), nullptr)) { target = r; std::free (r); }
    return true;
}
bool resolvedIdentityImpl (const std::string& path, FileIdentity& out)
{   // N20 R14-02: FOLLOWS a final link (the folder a link left in a root's place leads to)
    Fd f (::open (path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat st {}; if (! f.valid() || ::fstat (f.fd, &st) != 0) return false;
    out = identityOf (st); return true;
}
bool identityChainProvenImpl (const std::string& path, bool parentOfNewFolder)
{
    Fd cur = openRootDir (path);
    Fd f (::open (path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (! cur.valid() || ! f.valid()) return false;
    struct stat a {}, b {};
    if (::fstat (cur.fd, &a) != 0 || ::fstat (f.fd, &b) != 0 || ! (identityOf (a) == identityOf (b))) return false;
    for (int depth = 0; depth < 4096; ++depth)
    {
        struct stat st {}; if (::fstat (cur.fd, &st) != 0) return false;
        Fd up (::openat (cur.fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (! up.valid()) return false;
        struct stat su {}; if (::fstat (up.fd, &su) != 0) return false;
        if (identityOf (su) == identityOf (st)) return mountRootIsWhole (path, parentOfNewFolder);   // "/" reached; N20 R5-01 below
        cur = std::move (up);
    }
    return false;
}

bool containedPosix (int dirfd, const FileIdentity& rootId)
{
    Fd cur (::openat (dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (int depth = 0; cur.valid() && depth < 4096; ++depth)
    {
        struct stat st {}; if (::fstat (cur.fd, &st) != 0) return false;
        if (identityOf (st) == rootId) return true;
        Fd up (::openat (cur.fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        struct stat us {}; if (! up.valid() || ::fstat (up.fd, &us) != 0) return false;
        if (identityOf (us) == identityOf (st)) return false;          // reached "/"
        cur = std::move (up);
    }
    return false;
}

// N11 SLD-G1a-017: the directory and every ancestor up to "/" must not carry a protected identity (online source,
// offline or replaced source), wherever it now sits
std::int64_t bornAt (int dirfd, const char* name, int flags)
{
#if defined(__linux__) && defined(STATX_BTIME)
    struct statx sx {};
    if (::statx (dirfd, name, flags | AT_SYMLINK_NOFOLLOW, STATX_BTIME, &sx) != 0 || ! (sx.stx_mask & STATX_BTIME)) return 0;
    return (std::int64_t) sx.stx_btime.tv_sec * 1000000000LL + sx.stx_btime.tv_nsec;
#else
    (void) dirfd; (void) name; (void) flags; return 0;
#endif
}
std::int64_t bornOfFd (int fd) { return bornAt (fd, "", AT_EMPTY_PATH); }
Status protectedChainCheck (const RootRegistry& reg, int dirfd, const std::string& what)
{
    Fd cur (::openat (dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (int depth = 0; cur.valid() && depth < 4096; ++depth)
    {
        struct stat st {}; if (::fstat (cur.fd, &st) != 0) return Status::fail ("identity_failed", what);
        if (reg.isProtected (identityOf (st))) return Status::fail ("protected_identity", depth == 0 ? what : "ancestor of " + what);
        Fd up (::openat (cur.fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        struct stat us {}; if (! up.valid() || ::fstat (up.fd, &us) != 0) return Status::fail ("identity_failed", "ancestor of " + what);
        if (identityOf (us) == identityOf (st)) return Status::good();          // reached "/"
        cur = std::move (up);
    }
    return Status::fail ("identity_failed", what);
}
Status protectedCheck (const RootRegistry& reg, int dirfd, const std::string& what)
{
    struct stat st {}; if (::fstat (dirfd, &st) != 0) return Status::fail ("identity_failed", what);
    return reg.isProtected (identityOf (st)) ? Status::fail ("protected_identity", what) : Status::good();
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

std::string volumeGuidOf (const std::string&) { return {}; }   // POSIX (CI only): st_dev is the volume identity

Status checkWritableVolume (const std::string& path)
{
    struct statfs f {};
    if (::statfs (path.c_str(), &f) != 0) return Status::fail ("open_failed", path);
    std::string name;
    switch ((unsigned long) f.f_type)
    {
        case 0x4d44UL: name = "vfat"; break;          case 0x2011BAB0UL: name = "exfat"; break;
        case 0x6969UL: name = "nfs"; break;           case 0x517BUL: name = "smb"; break;
        case 0xFF534D42UL: name = "cifs"; break;      case 0xFE534D42UL: name = "smb2"; break;
        case 0x65735546UL: name = "fuse"; break;      default: name = "local"; break;
    }
    if (testVolumeName) name = testVolumeName (path);
    if (name != "local") return Status::fail ("unsupported_filesystem", name + " (writable roots need a local journaling file system): " + path);
    Status ok = Status::good(); ok.detail = name; return ok;
}

Status RootRegistry::addUnlocked (const std::string& id, const std::string& path, RootKind kind)
{
    if (std::any_of (roots_.begin(), roots_.end(), [&] (const Root& r) { return r.id == id; })) return Status::fail ("duplicate_id", id);   // (lock held)
    struct stat lst {};
    if (::lstat (path.c_str(), &lst) != 0) return Status::fail ("open_failed", path);
    if (S_ISLNK (lst.st_mode)) return Status::fail ("reparse_point", path);
    Fd h = openRootDir (path);
    if (! h.valid()) return Status::fail (errno == ENOTDIR ? "not_directory" : "open_failed", path);
    if (isWritable (kind) && kind != RootKind::Data)                 // N19 §6 D (registration modifies nothing)
        if (auto v = checkWritableVolume (path); ! v.ok) return v;
    // N20 R9-01: a WRITABLE root must lie where its location can be proven (the same proof as a recover target: no final
    // link, whole ancestor chain, and - Linux - every mount crossed is a whole local filesystem on a real device;
    // Windows - not a file-backed/virtual/iSCSI disk). A writable root reached through a bind mount, a loop/VHD image
    // or similar could otherwise lie inside a source while its ancestor walk never passes the source root.
    if (isWritable (kind) && ! identityChainProvenImpl (path, false)) return Status::fail ("location_not_provable", path);
    struct stat st {}; ::fstat (h.fd, &st);
    const Root r { id, path, kind, identityOf (st) };
    const auto mine = ancestorIdentities (path);
    if (isWritable (kind))
        if (auto c = writableClearOfOffline (mine, path, offline_, seen_); ! c.ok) return c;   // N20 R15-01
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
    std::lock_guard<std::mutex> lk (mu_.m);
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
        for (const auto& r : roots_) if (r.identity == id) { auto c = std::make_shared<const Root> (r); if (! L.root) L.root = c; L.chain.push_back (c); }
    L.status = Status::good();
    return L;
}

Status RootRegistry::revalidate() const
{
    std::lock_guard<std::mutex> lk (mu_.m);
    RootRegistry fresh;
    fresh.offline_ = offline_;                                               // N11 SLD-G1a-017: offline identities too
    fresh.seen_ = seen_;                                                     // N20 R16-03
    // N20 R19-03: whatever the scratch registry learned (identities a saved path led to during this check) is kept in
    // the REAL session set, on every way out
    struct MergeSeen { const Seen& from; Seen& to; ~MergeSeen() { for (const auto& t : from.copy()) to.add (t); } } mergeSeen { fresh.seen_, seen_ };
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
                       bool replace, const std::function<void (const std::string&)>& hook, std::vector<SafeWriter::CreatedDir>* created = nullptr)
{
    WriteResult r;
    const RootPtr root = reg.find (rootId);
    if (! root) { r.status = Status::fail ("unknown_root", rootId); return r; }
    if (! isWritable (root->kind)) { r.status = Status::fail ("root_not_writable", rootId); return r; }
    if (replace && root->kind != RootKind::Data) { r.status = Status::fail ("replace_not_allowed", rootId); return r; }
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { r.status = s; return r; }
    if (auto s = reg.revalidate(); ! s.ok) { r.status = s; return r; }

    Fd cur = openRootDir (root->path);
    struct stat st {};
    if (! cur.valid() || ::fstat (cur.fd, &st) != 0 || identityOf (st) != root->identity) { r.status = Status::fail ("root_swapped", root->path); return r; }
    if (auto s = protectedChainCheck (reg, cur.fd, root->path); ! s.ok) { r.status = s; return r; }
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        Fd next (::openat (cur.fd, comps[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        bool made = false;
        if (! next.valid() && errno == ENOENT)
        {
            if (::mkdirat (cur.fd, comps[i].c_str(), 0755) == 0) made = true;
            else if (errno != EEXIST) { r.status = Status::fail ("mkdir_failed", comps[i]); return r; }
            next = Fd (::openat (cur.fd, comps[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        }
        if (! next.valid()) { r.status = Status::fail (errno == ELOOP || errno == ENOTDIR ? "reparse_point" : "open_failed", comps[i]); return r; }
        if (auto s = protectedCheck (reg, next.fd, comps[i]); ! s.ok) { r.status = s; return r; }   // before creating inside it
        if (made && created)
        {
            struct stat ds {}; ::fstat (next.fd, &ds);
            std::string relSoFar; for (size_t k = 0; k <= i; ++k) relSoFar += (k ? "/" : "") + comps[k];
            created->push_back ({ relSoFar, identityOf (ds), bornOfFd (next.fd) });
        }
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
        if (written == 0 && hook) hook ("after_first_chunk");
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
    // N09 SLD-G1a-001 (Linux): directories cannot be locked against rename, so containment is re-proved by walking the
    // REAL parent chain ("..") of the open parent handle up to the root identity, immediately before and after publish.
    // A relocation in between is detected and the published name is removed again; the write never reports success.
    // Residual (documented): a relocation can place our temp/output inside another directory for the duration of the
    // write. Linux is CI-only; the Windows product prevents the relocation itself (locked ancestors).
    if (! containedPosix (cur.fd, root->identity)) return abortTmp (Status::fail ("containment_changed", rel));
    if (auto s = reg.revalidate(); ! s.ok) return abortTmp (s);
    if (replace)
    {
        if (::renameat (cur.fd, tmpName.c_str(), cur.fd, leaf.c_str()) != 0) return abortTmp (Status::fail ("publish_failed", rel));
    }
    else if (! renameNoReplace (cur.fd, tmpName.c_str(), leaf.c_str()))
        return abortTmp (Status::fail (errno == EEXIST ? "exists" : "publish_failed", rel));
    ::fsync (cur.fd);
    struct stat fin {}; ::fstat (tmp.fd, &fin); r.identity = identityOf (fin); r.born = bornOfFd (tmp.fd);
    if (! containedPosix (cur.fd, root->identity) || reg.revalidate().ok == false)
    {
        struct stat now {};
        if (::fstatat (cur.fd, leaf.c_str(), &now, AT_SYMLINK_NOFOLLOW) == 0 && identityOf (now) == r.identity) ::unlinkat (cur.fd, leaf.c_str(), 0);
        r.status = Status::fail ("containment_changed", rel + " (after publish; removed)");
        return r;
    }
    r.finalRelPath = rel; r.status = Status::good();
    return r;
}
} // namespace

// ================================================================ owned directories (POSIX)
namespace
{
RootPtr writableRootP (const RootRegistry& reg, const std::string& rootId, Status& st)
{
    const RootPtr root = reg.find (rootId);
    if (! root) { st = Status::fail ("unknown_root", rootId); return nullptr; }
    if (! isWritable (root->kind)) { st = Status::fail ("root_not_writable", rootId); return nullptr; }
    if (auto s = reg.revalidate(); ! s.ok) { st = s; return nullptr; }
    return root;
}
// opens the parent of the last component, handle-relative, never following links; creates missing directories
Status openParentP (const RootRegistry& reg, const Root& root, const std::vector<std::string>& comps, bool create, Fd& out)
{
    Fd cur = openRootDir (root.path);
    struct stat st {};
    if (! cur.valid() || ::fstat (cur.fd, &st) != 0 || identityOf (st) != root.identity) return Status::fail ("root_swapped", root.path);
    if (auto s = protectedChainCheck (reg, cur.fd, root.path); ! s.ok) return s;
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        Fd next (::openat (cur.fd, comps[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (! next.valid() && errno == ENOENT && create)
        {
            if (::mkdirat (cur.fd, comps[i].c_str(), 0755) != 0 && errno != EEXIST) return Status::fail ("mkdir_failed", comps[i]);
            next = Fd (::openat (cur.fd, comps[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        }
        if (! next.valid()) return Status::fail (errno == ELOOP || errno == ENOTDIR ? "reparse_point" : (errno == ENOENT ? "missing" : "open_failed"), comps[i]);
        if (auto s = protectedCheck (reg, next.fd, comps[i]); ! s.ok) return s;   // before creating inside it
        cur = std::move (next);
    }
    out = std::move (cur);
    return Status::good();
}
// N15 SLD-G1a-021 (see the Windows notes): only ledger entries whose identity and type still match are removed or
// published; unknown entries are retained and reported. A directory is removed with rmdir semantics only after its
// own content was removed, so anything moved into it meanwhile stays. Linux limit (disclosed, Linux is CI-only): a
// FILE name could be replaced between its identity check and its unlink.
struct OwnedWalkP { const RootRegistry& reg; const std::map<std::string, SafeWriter::OwnedEntry>& ledger; bool remove; std::vector<std::string> foreign; };
void keepForeignP (OwnedWalkP& w, const std::string& rel, const char* why) { w.foreign.push_back (rel + " (" + why + ")"); }
void keepForeignP (OwnedWalkP& w, const std::string& rel, const std::string& why) { w.foreign.push_back (rel + " (" + why + ")"); }
// N18 self-review (ADV-2 class): POSIX cannot delete through a handle. An entry is first MOVED to a fresh random name in
// the same folder (no-replace), the moved object is proved to be the recorded one (identity + creation instant, one link
// for files), and only then unlinked under that private name; anything else is moved back without replacing (or, if
// its name was taken meanwhile, kept under the private name) and reported. An exchange of the ORIGINAL name during the
// check therefore can no longer point the unlink at foreign content; the residual window is an exchange of the
// unpredictable private name between the check and the unlink (disclosed; Linux is CI-only).
bool unlinkVerifiedP (int dirfd, const std::string& n, const SafeWriter::OwnedEntry& e, std::string& why)
{
#if defined(__linux__) && defined(SYS_renameat2)
    const std::string q = ".sld-del-" + randomToken();
    if (::syscall (SYS_renameat2, dirfd, n.c_str(), dirfd, q.c_str(), 1u /* RENAME_NOREPLACE */) != 0) { why = "delete failed"; return false; }
    struct stat qs {};
    const bool ours = ::fstatat (dirfd, q.c_str(), &qs, AT_SYMLINK_NOFOLLOW) == 0 && identityOf (qs) == e.id && S_ISDIR (qs.st_mode) == e.dir
                      && (e.dir || (S_ISREG (qs.st_mode) && qs.st_nlink == 1)) && e.born != 0 && e.born == bornAt (dirfd, q.c_str(), 0);
    if (ours && ::unlinkat (dirfd, q.c_str(), e.dir ? AT_REMOVEDIR : 0) == 0) return true;
    const bool back = ::syscall (SYS_renameat2, dirfd, q.c_str(), dirfd, n.c_str(), 1u /* RENAME_NOREPLACE */) == 0;
    why = std::string (ours ? "not removed" : "changed during cleanup") + (back ? "" : " - kept as " + q);
    return false;
#else
    (void) dirfd; (void) n; (void) e; why = "delete unsupported on this platform"; return false;
#endif
}
bool walkOwnedP (OwnedWalkP& w, int dirfd, const std::string& key, const std::string& shown, int depth, const std::string& skip = {})
{
    if (depth > 64) { keepForeignP (w, shown, "too deep"); return false; }
    const int dupfd = ::dup (dirfd);
    if (dupfd < 0) { keepForeignP (w, shown, "enumeration failed"); return false; }
    DIR* d = ::fdopendir (dupfd);
    if (! d) { ::close (dupfd); keepForeignP (w, shown, "enumeration failed"); return false; }
    std::vector<std::string> names;
    while (auto* e = ::readdir (d)) { const std::string n = e->d_name; if (n != "." && n != ".." && n != skip) names.push_back (n); }
    ::closedir (d);
    bool clean = true;
    for (auto& n : names)
    {
        const std::string k = key + n, rel = shown + n;
        struct stat st {};
        if (::fstatat (dirfd, n.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) { keepForeignP (w, rel, "unreadable"); clean = false; continue; }
        if (S_ISLNK (st.st_mode)) { keepForeignP (w, rel, "link"); clean = false; continue; }
        const bool isDir = S_ISDIR (st.st_mode);
        if (! isDir && ! S_ISREG (st.st_mode)) { keepForeignP (w, rel, "special file"); clean = false; continue; }
        if (isDir && w.reg.isProtected (identityOf (st))) { keepForeignP (w, rel, "protected identity"); clean = false; continue; }
        const auto it = w.ledger.find (k);
        if (it == w.ledger.end()) { keepForeignP (w, rel, "unknown: no ownership record"); clean = false; continue; }
        if (it->second.id != identityOf (st) || it->second.dir != isDir || (it->second.born == 0 || it->second.born != bornAt (dirfd, n.c_str(), 0)))
        { keepForeignP (w, rel, "identity differs from the ownership record"); clean = false; continue; }
        if (isDir)
        {
            Fd sub (::openat (dirfd, n.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            struct stat ss {};
            if (! sub.valid() || ::fstat (sub.fd, &ss) != 0 || identityOf (ss) != it->second.id) { keepForeignP (w, rel, "changed"); clean = false; continue; }
            if (! walkOwnedP (w, sub.fd, k + "/", rel + "/", depth + 1)) { clean = false; continue; }
            std::string why;
            if (w.remove && ! unlinkVerifiedP (dirfd, n, it->second, why)) { keepForeignP (w, rel, why); clean = false; }
        }
        else
        {
            if (st.st_nlink != 1) { keepForeignP (w, rel, "multiple links"); clean = false; continue; }
            std::string why;
            if (w.remove && ! unlinkVerifiedP (dirfd, n, it->second, why)) { keepForeignP (w, rel, why); clean = false; }
        }
    }
    return clean;
}
std::string residueTextP (const std::vector<std::string>& f)
{
    std::string d; for (size_t i = 0; i < f.size() && i < 20; ++i) d += (i ? "; " : "") + f[i];
    if (f.size() > 20) d += "; +" + std::to_string (f.size() - 20) + " more";
    return d;
}
} // namespace

ReadHandle openReadBeneath (const std::string& rootPath, const FileIdentity& rootId, const std::string& rel, bool allowRename)
{
    (void) allowRename;   // POSIX cannot deny writes; nothing to share
    ReadHandle r;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { r.status = s; return r; }
    Fd cur = openRootDir (rootPath);
    struct stat st {};
    if (! cur.valid() || ::fstat (cur.fd, &st) != 0) { r.status = Status::fail ("root_unavailable", rootPath); return r; }
    if (identityOf (st) != rootId) { r.status = Status::fail ("root_swapped", rootPath); return r; }
    for (size_t i = 0; i + 1 < comps.size(); ++i)
    {
        Fd next (openDirNoAtime (cur.fd, comps[i].c_str()));
        if (! next.valid()) { r.status = Status::fail (errno == ENOENT ? "missing" : (errno == ELOOP || errno == ENOTDIR) ? "link" : "open_failed", comps[i]); return r; }
        cur = std::move (next);
    }
    // N20 R1-20: reading a source never updates its access time where the kernel allows it (O_NOATIME needs the
    // file's owner; otherwise it is refused with EPERM and the plain open is used)
#ifdef O_NOATIME
    Fd f (::openat (cur.fd, comps.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK | O_NOATIME));
    if (! f.valid() && errno == EPERM) f = Fd (::openat (cur.fd, comps.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
#else
    Fd f (::openat (cur.fd, comps.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
#endif
    if (! f.valid()) { r.status = Status::fail (errno == ENOENT ? "missing" : errno == ELOOP ? "link" : "open_failed", rel); return r; }
    struct stat fs {};
    if (::fstat (f.fd, &fs) != 0 || ! S_ISREG (fs.st_mode)) { r.status = Status::fail ("not_regular", rel); return r; }
    ::fcntl (f.fd, F_SETFL, ::fcntl (f.fd, F_GETFL) & ~O_NONBLOCK);
    r.identity = identityOf (fs);
    r.native = f.fd; f.fd = -1;
    r.status = Status::good();
    return r;
}

void closeReadHandle (ReadHandle& h) { if (h.native >= 0) ::close ((int) h.native); h.native = -1; }

// ================================================================ read-only directory listing (POSIX, L0b)
DirListing listBeneath (const std::string& rootPath, const FileIdentity& rootId, const std::string& relDir, std::size_t maxEntries)
{
    DirListing r;
    std::vector<std::string> comps;
    if (! relDir.empty()) { if (auto s = splitRelativePath (relDir, comps); ! s.ok) { r.status = s; return r; } }
    Fd cur = openRootDir (rootPath);
    struct stat st {};
    if (! cur.valid() || ::fstat (cur.fd, &st) != 0) { r.status = Status::fail ("root_unavailable", rootPath); return r; }
    if (identityOf (st) != rootId) { r.status = Status::fail ("root_swapped", rootPath); return r; }
    for (const auto& c : comps)
    {
        Fd next (openDirNoAtime (cur.fd, c.c_str()));
        if (! next.valid()) { r.status = Status::fail (errno == ENOENT ? "missing" : errno == ELOOP ? "link" : errno == ENOTDIR ? "not_a_directory" : "open_failed", c); return r; }
        cur = std::move (next);
    }
    if (::fstat (cur.fd, &st) != 0) { r.status = Status::fail ("list_failed", relDir); return r; }
    r.dirId = identityOf (st);
    const int dupFd = ::dup (cur.fd);
    if (dupFd < 0) { r.status = Status::fail ("list_failed", relDir); return r; }
    DIR* d = ::fdopendir (dupFd);
    if (! d) { ::close (dupFd); r.status = Status::fail ("list_failed", relDir); return r; }
    ::rewinddir (d);
    errno = 0;
    while (struct dirent* de = ::readdir (d))
    {
        const std::string n = de->d_name;
        if (n == "." || n == "..") continue;
        DirEntry e; e.name = n; e.badName = ! validUtf8 (n);
        struct stat es {};
        if (::fstatat (cur.fd, n.c_str(), &es, AT_SYMLINK_NOFOLLOW) != 0) { if (errno == ENOENT) { errno = 0; continue; } ::closedir (d); r.status = Status::fail ("list_failed", relDir + "/" + n); return r; }
        e.kind = S_ISLNK (es.st_mode) ? DirEntry::Link : S_ISDIR (es.st_mode) ? DirEntry::Dir : S_ISREG (es.st_mode) ? DirEntry::File : DirEntry::Other;
        e.id = identityOf (es); e.size = (std::uint64_t) es.st_size;
        e.mtimeNs = (std::int64_t) es.st_mtim.tv_sec * 1000000000LL + es.st_mtim.tv_nsec;
        e.ctimeNs = (std::int64_t) es.st_ctim.tv_sec * 1000000000LL + es.st_ctim.tv_nsec;
        if (r.entries.size() >= maxEntries) { ::closedir (d); r.status = Status::fail ("too_many_entries", relDir); r.entries.clear(); return r; }
        r.entries.push_back (std::move (e));
        errno = 0;
    }
    const int rerr = errno;
    ::closedir (d);
    if (rerr != 0) { r.status = Status::fail ("list_failed", relDir); r.entries.clear(); return r; }
    r.status = Status::good();
    return r;
}

// ================================================================ directory locks (POSIX: pins, re-proved on demand)
DirLock::~DirLock() { if (fd_ >= 0) ::close (fd_); }

bool DirLock::stillValid() const
{
    if (! status.ok || fd_ < 0) return false;
    struct stat st {};
    if (::fstat (fd_, &st) != 0 || sld::fs::identityOf (st) != identity) return false;
    if (! containedPosix (fd_, rootId_)) return false;
    struct stat byPath {};
    return ::stat (absPath.c_str(), &byPath) == 0 && sld::fs::identityOf (byPath) == identity;   // the path still names it
}

std::unique_ptr<DirLock> SafeWriter::lockDirectory (const std::string& rootId, const std::string& relDir) const
{
    std::unique_ptr<DirLock> L (new DirLock());
    const RootPtr root = writableRootP (reg_, rootId, L->status); if (! root) return L;
    L->rootId_ = root->identity;
    std::vector<std::string> comps;
    if (! relDir.empty()) { if (auto s = splitRelativePath (relDir, comps); ! s.ok) { L->status = s; return L; } }
    comps.push_back ("x");
    Fd parent;
    if (auto s = openParentP (reg_, *root, comps, true, parent); ! s.ok) { L->status = s; return L; }
    struct stat st {}; ::fstat (parent.fd, &st);
    L->identity = sld::fs::identityOf (st);
    L->fd_ = parent.fd; parent.fd = -1;
    L->absPath = relDir.empty() ? root->path : root->path + "/" + relDir;
    L->status = Status::good();
    return L;
}

SafeWriter::DirResult SafeWriter::makePrivateDir (const std::string& rootId, const std::string& rel, bool) const
{
    DirResult d;
    const RootPtr root = writableRootP (reg_, rootId, d.status); if (! root) return d;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) { d.status = s; return d; }
    Fd parent;
    if (auto s = openParentP (reg_, *root, comps, true, parent); ! s.ok) { d.status = s; return d; }
    if (::mkdirat (parent.fd, comps.back().c_str(), 0700) != 0) { d.status = Status::fail (errno == EEXIST ? "exists" : "create_failed", rel); return d; }
    Fd h (::openat (parent.fd, comps.back().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat st {};
    if (! h.valid() || ::fstat (h.fd, &st) != 0) { d.status = Status::fail ("create_failed", rel); return d; }
    d.identity = sld::fs::identityOf (st);
    if (! containedPosix (parent.fd, root->identity)) { ::unlinkat (parent.fd, comps.back().c_str(), AT_REMOVEDIR); d.status = Status::fail ("containment_changed", rel); return d; }
    // N18 (ADV18R3-2): a refusal after the folder was created removes it again (empty folder, rmdir semantics: a
    // non-empty or replaced folder is never removed) and says whether it did
    auto refuse = [&] (const std::string& code, const std::string& detail) -> DirResult
    {
        struct stat again {};
        const bool removed = ::fstatat (parent.fd, comps.back().c_str(), &again, AT_SYMLINK_NOFOLLOW) == 0 && sld::fs::identityOf (again) == d.identity
                             && ::unlinkat (parent.fd, comps.back().c_str(), AT_REMOVEDIR) == 0;
        d.status = Status::fail (code, detail + (removed ? " (the new folder was removed)" : " (the new folder was retained: " + rel + ")"));
        return d;
    };
    const std::int64_t born = bornOfFd (h.fd);   // N18 (ADV18-1): the owned folder's own creation instant
    if (born == 0) return refuse ("creation_time_unavailable", rel + " (this file system records no creation time)");
    openLedger (rootId, rel, d.identity, born);
    d.token = randomToken() + randomToken();
    {
        const auto wr = createNew (rootId, rel + "/.sld-owned", std::vector<std::uint8_t> (d.token.begin(), d.token.end()));
        if (! wr.status.ok) { dropLedger (rootId, d.identity); return refuse ("marker_failed", wr.status.error); }
    }
    d.absPath = root->path + "/" + rel; d.status = Status::good();
    return d;
}

Status SafeWriter::identityOf (const std::string& rootId, const std::string& rel, FileIdentity& out) const
{
    Status st; const RootPtr root = writableRootP (reg_, rootId, st); if (! root) return st;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) return s;
    Fd parent;
    if (auto s = openParentP (reg_, *root, comps, false, parent); ! s.ok) return s;
    struct stat e {};
    if (::fstatat (parent.fd, comps.back().c_str(), &e, AT_SYMLINK_NOFOLLOW) != 0) return Status::fail ("missing", rel);
    if (S_ISLNK (e.st_mode)) return Status::fail ("reparse_point", rel);
    out = sld::fs::identityOf (e);
    return Status::good();
}

Status SafeWriter::removeOwnedTree (const std::string& rootId, const std::string& rel, const FileIdentity& expected, const std::string& token) const
{
    if (! ownerTokenMatches (reg_, rootId, rel, token)) return Status::fail ("not_owned", rel + " (marker)");
    Status st; const RootPtr root = writableRootP (reg_, rootId, st); if (! root) return st;
    std::vector<std::string> comps;
    if (auto s = splitRelativePath (rel, comps); ! s.ok) return s;
    Fd parent;
    if (auto s = openParentP (reg_, *root, comps, false, parent); ! s.ok) return s;
    Fd h (::openat (parent.fd, comps.back().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat e {};
    if (! h.valid() || ::fstat (h.fd, &e) != 0) return Status::fail ("missing", rel);
    if (sld::fs::identityOf (e) != expected) return Status::fail ("not_owned", rel);
    if (reg_.isProtected (sld::fs::identityOf (e))) return Status::fail ("protected_identity", rel);
    Ledger l; std::string inside;
    const bool haveLedger = findLedger (rootId, rel, l, inside) && inside.empty() && l.owned == expected;
    if (! haveLedger) l.entries.clear();                          // no ownership record: nothing is removed
    if (haveLedger && (l.ownedBorn == 0 || l.ownedBorn != bornOfFd (h.fd))) return Status::fail ("not_owned", rel + " (identity differs from the ownership record)");
    OwnedWalkP w { reg_, l.entries, true, {} };
    if (! walkOwnedP (w, h.fd, "", rel + "/", 0, ".sld-owned"))
        return Status::fail ("foreign_residue_retained", residueTextP (w.foreign));   // marker kept: ownership stays provable
    {   // N17 (ADV-2): the marker is removed only if the object under that name IS the marker we created (ownership
        // record), proved after moving it to a private name (unlinkVerifiedP)
        struct stat ms {};
        if (::fstatat (h.fd, ".sld-owned", &ms, AT_SYMLINK_NOFOLLOW) == 0)
        {
            const auto it = l.entries.find (".sld-owned"); std::string why;
            if (it == l.entries.end() || it->second.dir || it->second.id != sld::fs::identityOf (ms))
                return Status::fail ("foreign_residue_retained", rel + "/.sld-owned: identity differs from the ownership record");
            if (! unlinkVerifiedP (h.fd, ".sld-owned", it->second, why))
                return Status::fail ("foreign_residue_retained", rel + "/.sld-owned: " + why);
        }
    }
    {   // N18 (ADV18-4): the owned folder itself is removed like every other entry: moved to a private name, proved
        // (identity + creation instant), then removed; anything else is put back and reported
        h = Fd();
        std::string why; const OwnedEntry self { expected, true, l.ownedBorn, {} };
        if (! unlinkVerifiedP (parent.fd, comps.back(), self, why)) return Status::fail ("foreign_residue_retained", rel + " (" + why + ")");
    }
    dropLedger (rootId, expected);
    return Status::good();
}

// N18 (ADV18-6/8): see contentCheckWin. POSIX cannot deny writes while a file is read: a change DURING the final
// read can go unnoticed (disclosed; Linux is CI-only).
Status contentFileP (int parentFd, const std::string& name, const SafeWriter::OwnedEntry& e, const std::string& shown)
{
    Fd f (::openat (parentFd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat st {};
    if (! f.valid() || ::fstat (f.fd, &st) != 0 || ! S_ISREG (st.st_mode) || identityOf (st) != e.id || st.st_nlink != 1) return Status::fail ("content_changed", shown + " (missing or replaced)");
    sd::Sha256 sha; std::vector<std::uint8_t> buf (1 << 20);
    for (;;)
    {
        const ssize_t n = ::read (f.fd, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return Status::fail ("content_changed", shown + " (unreadable)");
        if (n == 0) break;
        sha.update (buf.data(), (size_t) n);
    }
    if (e.sha.empty() || sha.finishHex() != e.sha) return Status::fail ("content_changed", shown + " (bytes differ from what the app wrote and verified)");
    return Status::good();
}
Status contentCheckP (int parentFd, const std::string& leaf, bool isDir, const std::map<std::string, SafeWriter::OwnedEntry>& entries, const std::string& inside, const std::string& shown)
{
    if (! isDir) return contentFileP (parentFd, leaf, entries.at (inside), shown);
    Fd root (::openat (parentFd, leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (! root.valid()) return Status::fail ("content_changed", shown + " (missing)");
    const std::string prefix = inside.empty() ? std::string() : inside + "/";
    for (auto& [k, e] : entries)
    {
        if (e.dir || k.size() <= prefix.size() || k.compare (0, prefix.size(), prefix) != 0) continue;
        std::vector<std::string> parts; { std::string cur; for (char c : k.substr (prefix.size())) { if (c == '/') { parts.push_back (cur); cur.clear(); } else cur += c; } parts.push_back (cur); }
        std::vector<Fd> chain; int at = root.fd;
        for (size_t i = 0; i + 1 < parts.size(); ++i)
        {
            Fd n (::openat (at, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (! n.valid()) return Status::fail ("content_changed", shown + "/" + k.substr (prefix.size()) + " (missing)");
            at = n.fd; chain.push_back (std::move (n));
        }
        if (auto st = contentFileP (at, parts.back(), e, shown + "/" + k.substr (prefix.size())); ! st.ok) return st;
    }
    return Status::good();
}

Status SafeWriter::publishOwned (const std::string& rootId, const std::string& fromRel, const std::string& toRel, const FileIdentity& expected) const
{
    Status st; const RootPtr root = writableRootP (reg_, rootId, st); if (! root) return st;
    std::vector<std::string> fc, tc;
    if (auto s = splitRelativePath (fromRel, fc); ! s.ok) return s;
    if (auto s = splitRelativePath (toRel, tc); ! s.ok) return s;
    Ledger l; std::string inside;
    if (! findLedger (rootId, fromRel, l, inside)) return Status::fail ("not_owned", fromRel + " (no ownership record)");
    if (inside.empty() ? l.owned != expected : (! l.entries.count (inside) || l.entries.at (inside).id != expected))
        return Status::fail ("not_owned", fromRel + " (identity differs from the ownership record)");
    Fd from, to;
    if (auto s = openParentP (reg_, *root, fc, false, from); ! s.ok) return s;
    if (auto s = openParentP (reg_, *root, tc, true, to); ! s.ok) return s;
    struct stat e {};
    if (::fstatat (from.fd, fc.back().c_str(), &e, AT_SYMLINK_NOFOLLOW) != 0) return Status::fail ("missing", fromRel);
    if (S_ISLNK (e.st_mode) || sld::fs::identityOf (e) != expected) return Status::fail ("not_owned", fromRel);
    if (reg_.isProtected (sld::fs::identityOf (e))) return Status::fail ("protected_identity", fromRel);
    const bool isDir = S_ISDIR (e.st_mode);
    if (! inside.empty() && (l.entries.at (inside).dir != isDir || (l.entries.at (inside).born == 0 || l.entries.at (inside).born != bornAt (from.fd, fc.back().c_str(), 0))))
        return Status::fail ("not_owned", fromRel + " (identity differs from the ownership record)");
    if (inside.empty() && (! isDir || l.ownedBorn == 0 || l.ownedBorn != bornAt (from.fd, fc.back().c_str(), 0))) return Status::fail ("not_owned", fromRel + " (identity differs from the ownership record)");
    const std::string key = inside.empty() ? std::string() : inside + "/";
    auto validate = [&] (int parentFd, const std::string& leaf, const std::string& shown) -> Status
    {
        struct stat now {};
        if (::fstatat (parentFd, leaf.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 || sld::fs::identityOf (now) != expected) return Status::fail ("not_owned", shown);
        if (! isDir) return now.st_nlink == 1 ? Status::good() : Status::fail ("multiple_links", shown);
        Fd h (::openat (parentFd, leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        struct stat hs {};
        if (! h.valid() || ::fstat (h.fd, &hs) != 0 || sld::fs::identityOf (hs) != expected) return Status::fail ("not_owned", shown);
        OwnedWalkP w { reg_, l.entries, false, {} };
        if (! walkOwnedP (w, h.fd, key, shown + "/", 0)) return Status::fail ("foreign_content", residueTextP (w.foreign));
        return Status::good();
    };
    if (auto s = validate (from.fd, fc.back(), fromRel); ! s.ok) return s;
    if (testHook) testHook ("publish_validated");
    if (! containedPosix (to.fd, root->identity) || ! containedPosix (from.fd, root->identity)) return Status::fail ("containment_changed", toRel);
#if ! (defined(__linux__) && defined(SYS_renameat2))
    return Status::fail ("publish_unsupported", toRel);
#else
    // N18 (ADV18R3-1): first a no-replace move to a PRIVATE name in the destination folder, validated and re-hashed
    // there; the export name is used only by a final no-replace rename. A failed check moves it back; if that is
    // blocked it stays under the private name and the report says so. (POSIX cannot hold the bytes deny-write between
    // the hash and the final rename: disclosed residual window; Linux is CI-only.)
    std::string curName = ".sld-pub-" + randomToken();
    const std::string privRel = (tc.size() > 1 ? toRel.substr (0, toRel.size() - tc.back().size()) : std::string()) + curName;
    if (::syscall (SYS_renameat2, from.fd, fc.back().c_str(), to.fd, curName.c_str(), 1u /* RENAME_NOREPLACE */) != 0)
        return Status::fail ("publish_failed", toRel + " (not moved: it is still at " + fromRel + ")");
    std::string where = privRel;
    if (testHook) testHook ("published");
    auto back = [&] (const std::string& code, const std::string& why) -> Status
    {
        struct stat now {};
        if (::fstatat (to.fd, curName.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 || sld::fs::identityOf (now) != expected)
            return Status::fail ("publish_rollback_failed", code + ": " + why + "; NOT moved back (" + where + " no longer names the publication) - nothing was replaced or deleted");
        const bool movedBack = ::syscall (SYS_renameat2, to.fd, curName.c_str(), from.fd, fc.back().c_str(), 1u /* RENAME_NOREPLACE */) == 0;
        if (movedBack)
        {
            struct stat moved {};
            if (::fstatat (from.fd, fc.back().c_str(), &moved, AT_SYMLINK_NOFOLLOW) == 0 && sld::fs::identityOf (moved) == expected)
                return Status::fail (code, why + " (moved back to " + fromRel + ")");
            return Status::fail ("publish_rollback_failed", code + ": " + why + "; moved, but " + fromRel + " no longer names the publication - nothing was replaced or deleted");
        }
        const int e2 = errno;
        if (where == toRel)
        {   // never left at the export name: a fresh private name in the destination folder (no-replace)
            std::string fresh; try { fresh = ".sld-pub-" + randomToken(); } catch (...) { fresh = ".sld-pub-" + std::to_string ((unsigned long long) ::getpid()) + "-" + std::to_string ((long long) ::time (nullptr)); }
            if (::syscall (SYS_renameat2, to.fd, curName.c_str(), to.fd, fresh.c_str(), 1u /* RENAME_NOREPLACE */) == 0)
            { curName = fresh; where = (tc.size() > 1 ? toRel.substr (0, toRel.size() - tc.back().size()) : std::string()) + fresh; }
        }
        return Status::fail ("publish_rollback_failed", code + ": " + why + "; NOT moved back (" + (e2 == EEXIST ? std::string ("the original name is now taken") : std::string ("move failed: ") + std::strerror (e2))
                                                         + ") - the publication is retained at " + where + ", nothing was replaced or deleted");
    };
    if (! containedPosix (to.fd, root->identity)) return back ("containment_changed", toRel + " (after publish)");
    if (auto s = validate (to.fd, curName, toRel); ! s.ok) return back ("foreign_content", s.detail + " (inserted during publication)");
    if (auto s = contentCheckP (to.fd, curName, isDir, l.entries, inside, toRel); ! s.ok) return back ("content_changed", s.detail);
    if (testHook) testHook ("publish_verified");
    if (::syscall (SYS_renameat2, to.fd, curName.c_str(), to.fd, tc.back().c_str(), 1u /* RENAME_NOREPLACE */) != 0)
        return back (errno == EEXIST ? "exists" : "publish_failed", toRel);
    curName = tc.back(); where = toRel;
    if (! containedPosix (to.fd, root->identity)) return back ("containment_changed", toRel + " (after publish)");
    if (auto s = validate (to.fd, curName, toRel); ! s.ok) return back ("foreign_content", s.detail + " (inserted during publication)");
    if (auto s = contentCheckP (to.fd, curName, isDir, l.entries, inside, toRel); ! s.ok) return back ("content_changed", s.detail);
#endif
    ledgerMoved (rootId, fromRel, toRel, l, inside);
    return Status::good();
}

WriteResult SafeWriter::createNew (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, false, testHook, &d); recordWrite (rootId, r, d); return r; }
WriteResult SafeWriter::createNewStream (const std::string& rootId, const std::string& rel, const Producer& p, const std::string& expectSha) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, p, expectSha, false, testHook, &d); recordWrite (rootId, r, d); return r; }
WriteResult SafeWriter::replaceOwn (const std::string& rootId, const std::string& rel, const std::vector<std::uint8_t>& bytes) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, vectorProducer (bytes), {}, true, testHook, &d); recordWrite (rootId, r, d); return r; }
WriteResult SafeWriter::replaceOwnStream (const std::string& rootId, const std::string& rel, const Producer& p) const
{ std::vector<CreatedDir> d; auto r = writeImpl (reg_, rootId, rel, p, {}, true, testHook, &d); recordWrite (rootId, r, d); return r; }
#endif

bool identityChainProven (const std::string& path, bool parentOfNewFolder) { return identityChainProvenImpl (path, parentOfNewFolder); }
bool resolvedIdentity (const std::string& path, FileIdentity& out) { return resolvedIdentityImpl (path, out); }
bool linkTarget (const std::string& path, std::string& target) { return linkTargetImpl (path, target); }
bool linkTextResolution (const std::string& path, std::string& out) { return linkTextResolutionImpl (path, out); }
bool insideIdentity (const std::string& path, const FileIdentity& container)
{
    const auto chain = ancestorIdentities (path);
    return std::find (chain.begin(), chain.end(), container) != chain.end();
}

bool insideByIdentity (const std::string& path, const std::string& container)
{
    const auto chain = ancestorIdentities (path);
    const auto c = ancestorIdentities (container);
    if (chain.empty() || c.empty()) return false;
    return std::find (chain.begin(), chain.end(), c.front()) != chain.end();
}

// reads the ownership marker of an owned directory (a small file we wrote; links are refused by the caller's walk)
// ---- N15 SLD-G1a-021: ownership ledger (in memory, per SafeWriter)
void SafeWriter::openLedger (const std::string& rootId, const std::string& rel, const FileIdentity& owned, std::int64_t ownedBorn) const
{
    std::lock_guard<std::mutex> g (ledgerMu_);
    ledgers_.erase (std::remove_if (ledgers_.begin(), ledgers_.end(), [&] (const Ledger& l) { return (l.rootId == rootId && l.rel == rel) || l.owned == owned; }), ledgers_.end());
    ledgers_.push_back ({ rootId, rel, owned, ownedBorn, {} });
}
void SafeWriter::recordCreated (const std::string& rootId, const std::string& rel, const FileIdentity& id, bool dir, std::int64_t born, const std::string& sha) const
{
    std::lock_guard<std::mutex> g (ledgerMu_);
    for (auto& l : ledgers_)
        if (l.rootId == rootId && rel.size() > l.rel.size() + 1 && rel.compare (0, l.rel.size() + 1, l.rel + "/") == 0)
            l.entries[rel.substr (l.rel.size() + 1)] = { id, dir, born, sha };
}
void SafeWriter::recordWrite (const std::string& rootId, const WriteResult& r, const std::vector<CreatedDir>& dirs) const
{
    for (auto& d : dirs) recordCreated (rootId, d.rel, d.id, true, d.born);   // directories this call created exclusively
    if (r.status.ok) recordCreated (rootId, r.finalRelPath, r.identity, false, r.born, r.sha256Hex);
}
bool SafeWriter::findLedger (const std::string& rootId, const std::string& rel, Ledger& out, std::string& inside) const
{
    std::lock_guard<std::mutex> g (ledgerMu_);
    const Ledger* best = nullptr;
    for (auto& l : ledgers_)
    {
        if (l.rootId != rootId) continue;
        const bool exact = rel == l.rel;
        const bool within = rel.size() > l.rel.size() + 1 && rel.compare (0, l.rel.size() + 1, l.rel + "/") == 0;
        if ((exact || within) && (! best || l.rel.size() > best->rel.size())) best = &l;
    }
    if (! best) return false;
    out = *best; inside = rel == best->rel ? std::string() : rel.substr (best->rel.size() + 1);
    return true;
}
void SafeWriter::ledgerMoved (const std::string& rootId, const std::string&, const std::string& toRel, const Ledger& moved, const std::string& inside) const
{
    std::lock_guard<std::mutex> g (ledgerMu_);
    for (auto& l : ledgers_)
    {
        if (l.rootId != rootId || l.owned != moved.owned) continue;
        if (inside.empty()) { l.rel = toRel; continue; }                // the whole owned directory moved
        for (auto it = l.entries.begin(); it != l.entries.end();)       // published content is no longer staging content
            it = (it->first == inside || it->first.rfind (inside + "/", 0) == 0) ? l.entries.erase (it) : std::next (it);
    }
}
void SafeWriter::dropLedger (const std::string& rootId, const FileIdentity& owned) const
{
    std::lock_guard<std::mutex> g (ledgerMu_);
    ledgers_.erase (std::remove_if (ledgers_.begin(), ledgers_.end(), [&] (const Ledger& l) { return l.rootId == rootId && l.owned == owned; }), ledgers_.end());
}

bool ownerTokenMatches (const RootRegistry& reg, const std::string& rootId, const std::string& rel, const std::string& token)
{
    const RootPtr root = reg.find (rootId);
    if (! root || token.empty()) return false;
    const auto loc = reg.locate (root->path + "/" + rel + "/.sld-owned");
    if (! loc.status.ok || ! loc.root || loc.root->id != rootId || loc.links != 1) return false;
    std::FILE* f = nullptr;
#if defined(_WIN32)
    std::string p = root->path + "\\" + rel + "\\.sld-owned"; for (auto& c : p) if (c == '/') c = '\\';
    f = _wfopen (widen (p).c_str(), L"rb");
#else
    f = std::fopen ((root->path + "/" + rel + "/.sld-owned").c_str(), "rb");
#endif
    if (! f) return false;
    char buf[128]; const size_t n = std::fread (buf, 1, sizeof buf, f); std::fclose (f);
    return std::string (buf, n) == token;
}


Status RootRegistry::add (const std::string& id, const std::string& path, RootKind kind)
{
    std::lock_guard<std::mutex> lk (mu_.m);
    return addUnlocked (id, path, kind);
}

void RootRegistry::remove (const std::string& id)
{
    std::lock_guard<std::mutex> lk (mu_.m);
    roots_.erase (std::remove_if (roots_.begin(), roots_.end(), [&] (const Root& r) { return r.id == id; }), roots_.end());
}

Status RootRegistry::addOffline (const std::string& id, const std::string& path, RootKind kind, const FileIdentity& identity)
{
    std::lock_guard<std::mutex> lk (mu_.m);
    offline_.push_back ({ id, path, kind, identity });                       // kept whatever happens below
    for (const auto& w : roots_)
    {
        if (! isWritable (w.kind)) continue;
        const auto chain = ancestorIdentities (w.path);
        if (std::find (chain.begin(), chain.end(), identity) != chain.end())
            return Status::fail ("not_disjoint", std::string (toString (w.kind)) + " root " + w.path + " is inside offline " + toString (kind) + " root " + path);
    }
    return Status::good();
}

Status RootRegistry::promoteOffline (const std::string& id, const std::string& newPath)
{
    std::lock_guard<std::mutex> lk (mu_.m);
    const auto it = std::find_if (offline_.begin(), offline_.end(), [&] (const Root& r) { return r.id == id; });
    if (it == offline_.end()) return Status::fail ("not_offline", id);
    const Root saved = *it;
    if (auto s = addUnlocked (id, newPath, saved.kind); ! s.ok) return s;   // (lock held: the unlocked forms)
    const auto on = std::find_if (roots_.begin(), roots_.end(), [&] (const Root& r) { return r.id == id; });
    if (on == roots_.end() || on->identity != saved.identity)
    { if (on != roots_.end()) roots_.erase (on); return Status::fail ("identity_differs", newPath); }
    offline_.erase (std::find_if (offline_.begin(), offline_.end(), [&] (const Root& r) { return r.id == id; }));
    return Status::good();
}

// N20 R13-01 / R14-04: checked for a NEW source only (never when saved roots are registered again at start, by revalidate
// or by promoteOffline). add() already compares a new source with every registered export/assets root by identity; a
// registered one whose folder has GONE meanwhile has no identity chain left, so it is compared by path text. Export/assets
// roots that are not registered this session are never written (an overlap found at the next start only leaves that
// root unused), so they do not refuse anything here.
Status RootRegistry::checkNewSource (const std::string& path) const
{
    std::lock_guard<std::mutex> lk (mu_.m);
    const auto mine = ancestorIdentities (path);
    if (mine.empty()) return Status::good();                                 // add() reports the folder itself
    std::vector<Root> gone;
    for (const auto& r : roots_) if (isWritable (r.kind) && ancestorIdentities (r.path).empty()) gone.push_back (r);
    return disjointFromOfflineWritable (mine, mine.front(), path, gone);
}

Status RootRegistry::addOfflineLink (const std::string& id, const std::string& path, RootKind kind)
{
    std::lock_guard<std::mutex> lk (mu_.m);
    Root o { id, path, kind, {}, {} }; o.followLink = true;
    offline_.push_back (o);                                                  // kept whatever happens below
    FileIdentity now; const bool resolved = offlineIdentityNow (o, now, &seen_);
    const auto me = normPathText (path);
    for (const auto& w : roots_)
    {
        if (! isWritable (w.kind)) continue;
        const auto chain = ancestorIdentities (w.path);
        if ((resolved && std::find (chain.begin(), chain.end(), now) != chain.end()) || atOrBelowText (normPathText (w.path), me))
            return Status::fail ("not_disjoint", std::string (toString (w.kind)) + " root " + w.path + " is inside offline " + toString (kind) + " root " + path);
    }
    return Status::good();
}

bool RootRegistry::isProtected (const FileIdentity& id) const
{
    std::vector<Root> follow;
    {   // the registry lock covers only the in-memory part ...
        std::lock_guard<std::mutex> lk (mu_.m);
        for (const auto& r : roots_) if (! isWritable (r.kind) && r.identity == id) return true;
        for (const auto& o : offline_) { if (! o.followLink) { if (o.identity == id) return true; } else follow.push_back (o); }
    }
    if (seen_.has (id)) return true;                                                                                        // N20 R16-03
    // ... the probes of followLink paths (file-system calls that may be slow: a removable or network path) run outside
    // it, so the UI thread's root changes and lookups never wait for a background thread's probe (N20 R18 concern 2)
    for (const auto& o : follow) { FileIdentity now; if (offlineIdentityNow (o, now, &seen_) && now == id) return true; }    // N20 R15-01
    return false;
}

RootPtr RootRegistry::find (const std::string& id) const
{
    std::lock_guard<std::mutex> lk (mu_.m);
    for (const auto& r : roots_) if (r.id == id) return std::make_shared<const Root> (r);   // N20 R18-01: a copy
    return nullptr;
}
} // namespace sld::fs
