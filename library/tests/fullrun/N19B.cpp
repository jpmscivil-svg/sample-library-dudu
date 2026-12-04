// N19 §6 B - controlled Windows source-protection run (design D2 4.6; review B1-02/-14/-22/-23/-24). Modes of sld_fullrun:
//   --n19b-setup <base>              richer synthetic source tree (read-only, hidden, ADS, hard-link pair, 0-byte, hostile
//                                    header, nested unicode/long names) + AppData/Assets/Exports
//   --n19b-digest <dir> <out.json>   per-object digests: content SHA-256, size, creation/write/change times, attributes,
//                                    FILE_ID_INFO, link count, ADS names + SHA-256, security descriptor hash, object id
//                                    (read only, FSCTL_GET_OBJECT_ID), EA size, reparse tag, 8.3 name; LastAccess apart
//   --n19b-usn-start <dir> <out.json>   journal id / next USN / lowest valid USN + the FRNs of every source object
//   --n19b-usn-end <start.json> <dir> <out.json>   every journal record since the start whose FRN or PARENT FRN is in
//                                    the source set (grown transitively with objects created during the run)
//   --n19b-run <base> <product exe>  the monitored session through the PRODUCT model (AppModel): add the source, index,
//                                    apply, Discover, audition decode, backup + verify, automatic backup, diagnose,
//                                    kit export in every format, re-index, close
// The pass/fail decision is made by tools/n19b_check.py over these files and the Process Monitor capture.
#include "AppModel.h"
#include "Diagnose.h"
#include "kit/Export.h"
#include "sd/Sha256.h"
#include "sd/Presets.h"
#include "util/MiniJson.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <winioctl.h>
 #include <aclapi.h>
#endif

namespace fsys = std::filesystem;
using namespace sld;

namespace n19b
{
namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
fsys::path u8 (const std::string& s) { return fsys::path (std::u8string ((const char8_t*) s.c_str())); }
std::string hex (const void* p, size_t n) { static const char* k = "0123456789abcdef"; std::string s; for (size_t i = 0; i < n; ++i) { s += k[((const unsigned char*) p)[i] >> 4]; s += k[((const unsigned char*) p)[i] & 15]; } return s; }
std::string shaOfBytes (const std::string& b) { sd::Sha256 h; h.update (b.data(), b.size()); return h.finishHex(); }
bool writeText (const std::string& path, const std::string& text) { std::ofstream o (u8 (path), std::ios::binary); o << text; return (bool) o; }
bool readText (const std::string& path, std::string& out) { std::ifstream in (u8 (path), std::ios::binary); if (! in) return false; out.assign ((std::istreambuf_iterator<char> (in)), {}); return true; }
int fail (const std::string& m) { std::fprintf (stderr, "N19B FAIL: %s\n", m.c_str()); return 1; }

std::vector<fsys::path> objects (const fsys::path& root)
{
    std::vector<fsys::path> all { root }; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        all.push_back (it->path());
    std::sort (all.begin(), all.end());
    return all;
}
std::string relOf (const fsys::path& p, const fsys::path& root) { return p == root ? std::string (".") : s8 (fsys::relative (p, root)); }

#ifdef _WIN32
using NtQueryInformationFile_t = LONG (NTAPI*) (HANDLE, void*, void*, ULONG, int);
std::string fileSha (HANDLE h)
{
    sd::Sha256 sh; std::vector<char> b (1 << 16); DWORD got = 0; LARGE_INTEGER z {}; SetFilePointerEx (h, z, nullptr, FILE_BEGIN);
    while (ReadFile (h, b.data(), (DWORD) b.size(), &got, nullptr) && got > 0) sh.update (b.data(), got);
    return sh.finishHex();
}
std::string streamDigests (const fsys::path& p)
{
    WIN32_FIND_STREAM_DATA d {}; std::string s;
    HANDLE h = FindFirstStreamW (p.wstring().c_str(), FindStreamInfoStandard, &d, 0);
    if (h == INVALID_HANDLE_VALUE) return "-";
    do
    {
        const std::wstring name (d.cStreamName);
        std::string dig;
        if (name != L"::$DATA")
        {   // a named stream's content, read with read-only access
            HANDLE sh = CreateFileW ((p.wstring() + name.substr (0, name.size() - 6)).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (sh != INVALID_HANDLE_VALUE) { dig = fileSha (sh); CloseHandle (sh); }
        }
        s += s8 (fsys::path (name)) + ":" + std::to_string (d.StreamSize.QuadPart) + (dig.empty() ? "" : ":" + dig) + ";";
    } while (FindNextStreamW (h, &d));
    FindClose (h);
    return s;
}
std::string sdHash (const fsys::path& p)
{
    DWORD need = 0; const SECURITY_INFORMATION si = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    GetFileSecurityW (p.wstring().c_str(), si, nullptr, 0, &need);
    if (! need) return "-";
    std::vector<unsigned char> b (need);
    if (! GetFileSecurityW (p.wstring().c_str(), si, (PSECURITY_DESCRIPTOR) b.data(), need, &need)) return "-";
    // the self-relative form is canonical for one object; hashed as is
    return shaOfBytes (std::string ((const char*) b.data(), b.size()));
}
mj::Value digestOne (const fsys::path& p, bool dir, std::string& lastAccess)
{
    mj::Value v = mj::Value::object();
    HANDLE h = CreateFileW (p.wstring().c_str(), dir ? FILE_READ_ATTRIBUTES | SYNCHRONIZE : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) { v.set ("error", mj::Value::string ("open_failed:" + std::to_string (GetLastError()))); return v; }
    FILE_BASIC_INFO b {}; FILE_ID_INFO id {}; FILE_STANDARD_INFO st {}; FILE_ATTRIBUTE_TAG_INFO tag {};
    GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b);
    GetFileInformationByHandleEx (h, FileIdInfo, &id, sizeof id);
    GetFileInformationByHandleEx (h, FileStandardInfo, &st, sizeof st);
    GetFileInformationByHandleEx (h, FileAttributeTagInfo, &tag, sizeof tag);
    v.set ("kind", mj::Value::string (dir ? "dir" : "file"));
    v.set ("size", mj::Value::integer (st.EndOfFile.QuadPart));
    v.set ("created", mj::Value::integer (b.CreationTime.QuadPart));
    v.set ("written", mj::Value::integer (b.LastWriteTime.QuadPart));
    v.set ("changed", mj::Value::integer (b.ChangeTime.QuadPart));
    v.set ("attributes", mj::Value::integer (b.FileAttributes));
    v.set ("file_id", mj::Value::string (hex (&id.VolumeSerialNumber, 8) + ":" + hex (id.FileId.Identifier, 16)));
    v.set ("links", mj::Value::integer (st.NumberOfLinks));
    v.set ("reparse_tag", mj::Value::integer (tag.ReparseTag));
    {   // object id: GET only (never CREATE_OR_GET)
        FILE_OBJECTID_BUFFER ob {}; DWORD got = 0;
        v.set ("object_id", mj::Value::string (DeviceIoControl (h, FSCTL_GET_OBJECT_ID, nullptr, 0, &ob, sizeof ob, &got, nullptr) ? hex (ob.ObjectId, 16) : std::string ("none")));
    }
    {   // extended attributes: their total size (FileEaInformation)
        static auto q = (NtQueryInformationFile_t) (void*) GetProcAddress (GetModuleHandleW (L"ntdll.dll"), "NtQueryInformationFile");
        ULONG ea = 0; unsigned char iosb[16] {};
        v.set ("ea_size", mj::Value::integer (q && q (h, iosb, &ea, sizeof ea, 7 /* FileEaInformation */) == 0 ? (std::int64_t) ea : -1));
    }
    if (! dir) v.set ("sha256", mj::Value::string (fileSha (h)));
    CloseHandle (h);
    v.set ("streams", mj::Value::string (dir ? std::string ("-") : streamDigests (p)));
    v.set ("security", mj::Value::string (sdHash (p)));
    {
        wchar_t sn[1024] {}; const DWORD n = GetShortPathNameW (p.wstring().c_str(), sn, 1024);
        v.set ("short_name", mj::Value::string (n ? s8 (fsys::path (std::wstring (sn, n)).filename()) : std::string ("-")));
    }
    lastAccess = std::to_string (b.LastAccessTime.QuadPart);
    return v;
}
#else
mj::Value digestOne (const fsys::path& p, bool dir, std::string& lastAccess)
{   // POSIX (CI only; N19 B is a Windows run): content + basic metadata
    mj::Value v = mj::Value::object(); std::error_code ec;
    v.set ("kind", mj::Value::string (dir ? "dir" : "file"));
    if (! dir) { std::string b; std::ifstream in (p, std::ios::binary); b.assign ((std::istreambuf_iterator<char> (in)), {}); v.set ("sha256", mj::Value::string (shaOfBytes (b))); v.set ("size", mj::Value::integer ((std::int64_t) b.size())); }
    v.set ("written", mj::Value::integer ((std::int64_t) fsys::last_write_time (p, ec).time_since_epoch().count()));
    v.set ("links", mj::Value::integer ((std::int64_t) fsys::hard_link_count (p, ec)));
    v.set ("perms", mj::Value::integer ((std::int64_t) fsys::status (p, ec).permissions()));
    lastAccess = "-";
    return v;
}
#endif
} // namespace

int digest (const std::string& dir, const std::string& out)
{
    const auto root = u8 (dir);
    mj::Value objs = mj::Value::object(), access = mj::Value::object();
    for (auto& p : objects (root))
    {
        std::error_code ec; const bool isDir = fsys::is_directory (fsys::symlink_status (p, ec));
        std::string la;
        objs.set (relOf (p, root), digestOne (p, isDir, la));
        access.set (relOf (p, root), mj::Value::string (la));
    }
    mj::Value top = mj::Value::object();
    top.set ("root", mj::Value::string (dir));
    top.set ("objects", objs);
    top.set ("last_access", access);
    return writeText (out, mj::write (top)) ? 0 : fail ("write " + out);
}

#ifdef _WIN32
namespace
{
struct Journal { HANDLE vol = INVALID_HANDLE_VALUE; USN_JOURNAL_DATA_V0 data {}; bool ok = false; std::string error; };
Journal openJournal (const fsys::path& anyPath, bool create)
{
    Journal j;
    const auto root = anyPath.root_name().wstring();
    j.vol = CreateFileW ((L"\\\\.\\" + root).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (j.vol == INVALID_HANDLE_VALUE) { j.error = "volume_open_failed:" + std::to_string (GetLastError()); return j; }
    DWORD got = 0;
    if (! DeviceIoControl (j.vol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &j.data, sizeof j.data, &got, nullptr))
    {
        if (! create) { j.error = "query_journal_failed:" + std::to_string (GetLastError()); return j; }
        CREATE_USN_JOURNAL_DATA c { 64ull << 20, 8ull << 20 };
        if (! DeviceIoControl (j.vol, FSCTL_CREATE_USN_JOURNAL, &c, sizeof c, nullptr, 0, &got, nullptr)) { j.error = "create_journal_failed:" + std::to_string (GetLastError()); return j; }
        if (! DeviceIoControl (j.vol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &j.data, sizeof j.data, &got, nullptr)) { j.error = "query_journal_failed:" + std::to_string (GetLastError()); return j; }
    }
    j.ok = true; return j;
}
std::string frnOf (const fsys::path& p)
{
    HANDLE h = CreateFileW (p.wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    FILE_ID_INFO id {}; const bool ok = GetFileInformationByHandleEx (h, FileIdInfo, &id, sizeof id); CloseHandle (h);
    return ok ? hex (id.FileId.Identifier, 16) : std::string();
}
struct Rec { std::string id, parent, name; DWORD reason = 0; USN usn = 0; };
bool readSince (Journal& j, USN from, std::vector<Rec>& out)
{
    READ_USN_JOURNAL_DATA_V1 q {}; q.StartUsn = from; q.ReasonMask = 0xFFFFFFFF; q.UsnJournalID = j.data.UsnJournalID; q.MinMajorVersion = 2; q.MaxMajorVersion = 3;
    std::vector<unsigned char> buf (1 << 16);
    for (int guard = 0; guard < 65536; ++guard)
    {
        DWORD got = 0;
        if (! DeviceIoControl (j.vol, FSCTL_READ_USN_JOURNAL, &q, sizeof q, buf.data(), (DWORD) buf.size(), &got, nullptr)) return false;
        if (got <= sizeof (USN)) return true;
        const USN next = *(USN*) buf.data();
        for (DWORD off = sizeof (USN); off < got;)
        {
            const auto* r = (const USN_RECORD_COMMON_HEADER*) (buf.data() + off);
            if (r->RecordLength == 0) break;
            Rec x;
            if (r->MajorVersion == 2)
            {
                const auto* v = (const USN_RECORD_V2*) r; ULONGLONG a = v->FileReferenceNumber, b = v->ParentFileReferenceNumber; unsigned char ida[16] {}, idb[16] {};
                std::memcpy (ida, &a, 8); std::memcpy (idb, &b, 8); x.id = hex (ida, 16); x.parent = hex (idb, 16); x.reason = v->Reason; x.usn = v->Usn;
                x.name = s8 (fsys::path (std::wstring ((const wchar_t*) ((const char*) v + v->FileNameOffset), v->FileNameLength / sizeof (wchar_t))));
            }
            else if (r->MajorVersion == 3)
            {
                const auto* v = (const USN_RECORD_V3*) r; x.id = hex (v->FileReferenceNumber.Identifier, 16); x.parent = hex (v->ParentFileReferenceNumber.Identifier, 16); x.reason = v->Reason; x.usn = v->Usn;
                x.name = s8 (fsys::path (std::wstring ((const wchar_t*) ((const char*) v + v->FileNameOffset), v->FileNameLength / sizeof (wchar_t))));
            }
            if (! x.id.empty()) out.push_back (x);
            off += r->RecordLength;
        }
        if (next == q.StartUsn) return true;
        q.StartUsn = next;
    }
    return false;
}
} // namespace

int usnStart (const std::string& dir, const std::string& out)
{
    const auto root = u8 (dir);
    auto j = openJournal (root, true);
    mj::Value top = mj::Value::object();
    if (! j.ok) { top.set ("error", mj::Value::string (j.error)); writeText (out, mj::write (top)); return fail (j.error); }
    mj::Value frns = mj::Value::object();
    for (auto& p : objects (root)) frns.set (frnOf (p), mj::Value::string (relOf (p, root)));
    top.set ("journal_id", mj::Value::string (std::to_string (j.data.UsnJournalID)));
    top.set ("start_usn", mj::Value::string (std::to_string (j.data.NextUsn)));
    top.set ("lowest_valid_usn", mj::Value::string (std::to_string (j.data.LowestValidUsn)));
    top.set ("frns", frns);
    CloseHandle (j.vol);
    return writeText (out, mj::write (top)) ? 0 : fail ("write " + out);
}

int usnEnd (const std::string& startFile, const std::string& dir, const std::string& out)
{
    std::string text, e; mj::Value st;
    if (! readText (startFile, text) || ! mj::parse (text, st, e)) return fail ("start file");
    auto j = openJournal (u8 (dir), false);
    mj::Value top = mj::Value::object();
    auto invalid = [&] (const std::string& why) { top.set ("verdict", mj::Value::string ("INVALID")); top.set ("reason", mj::Value::string (why)); writeText (out, mj::write (top)); return 2; };
    if (! j.ok) return invalid ("journal: " + j.error);
    const USN start = (USN) std::stoll (st.get ("start_usn").s);
    if (std::to_string (j.data.UsnJournalID) != st.get ("journal_id").s) return invalid ("journal id changed during the run");
    if (j.data.LowestValidUsn > start) return invalid ("journal records of the run were purged (LowestValidUsn passed the start)");
    std::vector<Rec> recs;
    if (! readSince (j, start, recs)) return invalid ("journal read failed: " + std::to_string (GetLastError()));
    std::set<std::string> set; for (auto& kv : st.get ("frns").o) if (! kv.first.empty()) set.insert (kv.first);
    mj::Value hits = mj::Value::array(); int offending = 0, closeOnly = 0;
    for (auto& r : recs)
    {
        const bool inSet = set.count (r.id) || set.count (r.parent);
        if (! inSet) continue;
        if ((r.reason & USN_REASON_FILE_CREATE) && set.count (r.parent)) set.insert (r.id);   // grown transitively
        const bool onlyClose = r.reason == USN_REASON_CLOSE;
        closeOnly += onlyClose; offending += ! onlyClose;
        mj::Value h = mj::Value::object();
        h.set ("usn", mj::Value::string (std::to_string (r.usn))); h.set ("frn", mj::Value::string (r.id)); h.set ("parent", mj::Value::string (r.parent));
        h.set ("name", mj::Value::string (r.name)); h.set ("reason", mj::Value::integer (r.reason)); h.set ("close_only", mj::Value::boolean (onlyClose));
        hits.a.push_back (h);
    }
    top.set ("journal_id", st.get ("journal_id")); top.set ("start_usn", st.get ("start_usn"));
    top.set ("end_usn", mj::Value::string (std::to_string (j.data.NextUsn)));
    top.set ("records_read", mj::Value::integer ((std::int64_t) recs.size()));
    top.set ("records_touching_sources", hits);
    top.set ("offending", mj::Value::integer (offending)); top.set ("close_only", mj::Value::integer (closeOnly));
    top.set ("verdict", mj::Value::string (offending ? "FAIL" : "PASS"));
    CloseHandle (j.vol);
    writeText (out, mj::write (top));
    return offending ? 1 : 0;
}
#else
int usnStart (const std::string&, const std::string& out) { writeText (out, "{\"error\":\"windows_only\"}"); return 3; }
int usnEnd (const std::string&, const std::string&, const std::string& out) { writeText (out, "{\"verdict\":\"INVALID\",\"reason\":\"windows_only\"}"); return 2; }
#endif

// ------------------------------------------------------------------------------------------------ material and session
namespace
{
void put (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << bytes; }
std::string wav16 (int frames, unsigned seed, int rate = 48000, int ch = 1)
{
    std::string d; std::uint32_t x = 2463534242u ^ seed;
    for (int i = 0; i < frames * ch; ++i) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; const std::int16_t s = (std::int16_t) ((int) (x % 20000) - 10000); d.append ((const char*) &s, 2); }
    auto le32 = [] (std::uint32_t v) { return std::string ((const char*) &v, 4); }; auto le16 = [] (std::uint16_t v) { return std::string ((const char*) &v, 2); };
    return "RIFF" + le32 (36 + (std::uint32_t) d.size()) + "WAVEfmt " + le32 (16) + le16 (1) + le16 ((std::uint16_t) ch) + le32 ((std::uint32_t) rate)
         + le32 ((std::uint32_t) (rate * 2 * ch)) + le16 ((std::uint16_t) (2 * ch)) + le16 (16) + "data" + le32 ((std::uint32_t) d.size()) + d;
}
} // namespace

int setup (const std::string& baseText)
{
    const auto base = u8 (baseText); std::error_code ec;
    fsys::remove_all (base, ec);
    const auto src = base / "Samples";
    // genre-neutral names: drums, keys, strings, voice, fx, loops
    const char* families[] = { "Drums/Kick", "Drums/Snare", "Keys/Piano", "Strings/Violin pizz", "Voice/Choir aah", "FX/Riser", "Loops/Perc 120" };
    int n = 0;
    for (int f = 0; f < 7; ++f)
        for (int i = 0; i < 80; ++i)
            put (src / families[f] / ("take " + std::to_string (i) + (i % 3 == 0 ? " v" + std::to_string (1 + i % 4) : "") + ".wav"), wav16 (600 + 37 * i, (unsigned) (f * 1000 + i), i % 2 ? 44100 : 48000, 1 + (i % 2))), ++n;
    put (src / u8"Unicode/Grün été 日本.wav", wav16 (900, 7));
    put (src / ("Long/" + std::string (120, 'n') + ".wav"), wav16 (700, 8));
    put (src / "Edge/empty.wav", "");
    put (src / "Edge/lying header.wav", wav16 (500, 9).substr (0, 60));
    put (src / "Edge/not audio.wav", "plain text, not audio");
    put (src / "Edge/read only.wav", wav16 (800, 10));
    put (src / "Edge/hidden.wav", wav16 (800, 11));
    put (src / "Edge/with stream.wav", wav16 (800, 12));
    put (src / "Edge/linked a.wav", wav16 (800, 13));
    fsys::create_hard_link (src / "Edge/linked a.wav", src / "Edge/linked b.wav", ec);
#ifdef _WIN32
    SetFileAttributesW ((src / "Edge/read only.wav").wstring().c_str(), FILE_ATTRIBUTE_READONLY);
    SetFileAttributesW ((src / "Edge/hidden.wav").wstring().c_str(), FILE_ATTRIBUTE_HIDDEN);
    { std::ofstream ((src / "Edge/with stream.wav").wstring() + L":owner-note", std::ios::binary) << "an alternate data stream"; }
#else
    fsys::permissions (src / "Edge/read only.wav", fsys::perms::owner_write | fsys::perms::group_write | fsys::perms::others_write, fsys::perm_options::remove, ec);
#endif
    for (auto d : { "AppData", "Assets", "Exports" }) fsys::create_directories (base / d);
#ifdef _WIN32
    // the setup's cached writes are flushed NOW (before monitoring starts): otherwise the system's lazy writer flushes
    // them during the run and the trace shows System WriteFile on sources (diagnostic noise, never an app operation)
    {
        const auto drive = src.root_name().wstring();                 // e.g. "D:"
        HANDLE v = CreateFileW ((L"\\\\.\\" + drive).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        const bool volFlushed = v != INVALID_HANDLE_VALUE && FlushFileBuffers (v);
        if (v != INVALID_HANDLE_VALUE) CloseHandle (v);
        if (! volFlushed)
            for (auto& e : fsys::recursive_directory_iterator (src, ec))
                if (e.is_regular_file (ec))
                {
                    HANDLE h = CreateFileW (e.path().wstring().c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                    if (h != INVALID_HANDLE_VALUE) { FlushFileBuffers (h); CloseHandle (h); }
                }
        std::printf ("n19b setup: cached writes flushed (%s)\n", volFlushed ? "volume" : "per file");
    }
#endif
    std::printf ("n19b setup ok: %d audio files + edge cases in %s\n", n, s8 (src).c_str());
    return 0;
}

int run (const std::string& baseText, const std::string& exe)
{
    const auto base = u8 (baseText);
    app::AppModel m; std::string err;
    if (! m.open (s8 (base / "AppData"), exe, err)) return fail ("open: " + err);
    if (! m.addSource (s8 (base / "Samples")).ok) return fail ("addSource");
    if (! m.setAssets (s8 (base / "Assets")).ok) return fail ("setAssets");
    if (! m.addExport (s8 (base / "Exports")).ok) return fail ("addExport");
    std::string src, exp;
    for (auto& r : m.roots()) { if (r.kind == "source") src = r.id; if (r.kind == "export") exp = r.id; }
    auto indexOnce = [&] (const char* what)
    {
        m.beginIndexing();
        const auto r = m.scanSource (src);
        m.applyIndexEvents();
        std::printf ("%s: %s, %lld new, %lld unchanged, %lld not playable\n", what, r.completed ? "complete" : "NOT complete", (long long) r.identified, (long long) r.unchanged,
                     (long long) (r.unsupported + r.failed + r.quarantined));
        return r.completed;
    };
    if (! indexOnce ("index")) return fail ("index");
    app::AppModel::DiscoverFilter f;
    const auto total = m.discoverCount (f);
    auto rows = m.discoverPage (f, 0, 40);
    std::printf ("discover: %lld rows\n", (long long) total);
    int auditioned = 0;
    for (size_t i = 0; i < rows.size() && auditioned < 20; ++i)
    {
        audition::Item it; std::string e;
        if (m.auditionItem (rows[i].id, it, e)) { std::vector<audition::Item> one { it }; m.auditioner().prefetch (one); ++auditioned; }
    }
    std::printf ("auditioned: %d\n", auditioned);
    // owner data and backups
    for (size_t i = 0; i < rows.size() && i < 10; ++i) m.userData().db().run ("INSERT OR IGNORE INTO item_user (pcm_id, rating, updated_at) VALUES (?, 4, 1)", { rows[i].pcmId });
    const auto b = m.backup (err); if (b.empty()) return fail ("backup: " + err);
    if (m.autoBackup (true, err).empty()) return fail ("auto backup: " + err);
    // a kit from indexed sources, exported in every format (each sample re-verified by the validator)
    sd::Kit kit = sd::Kit::makeDefault(); kit.name = "N19B";
    for (auto& p : kit.pads) { p.used = false; p.layers.clear(); }
    int pads = 0;
    for (auto& r : rows)
    {
        if (pads >= 8 || r.pcmId.empty()) continue;
        auto& p = kit.pads[(size_t) pads]; p.used = true; p.name = "P" + juce::String (pads + 1); p.notes = { { 36 + pads, 0 } };
        sd::Layer l; l.sample.absPath = juce::String::fromUTF8 (kit::absPathIn (m.registry(), r.rootId, r.rel).c_str()); l.sample.fileHash = r.contentHash; l.sample.pcmDigest = r.pcmId;
        p.layers = { l }; ++pads;
    }
    kit::Exporter x (m.registry(), m.writer(), m.pool(), "data");
    auto ex = [&] (const char* what, const kit::ExportResult& r)
    {
        std::printf ("export %s: %s\n", what, r.ok ? "ok" : "FAILED");
        for (auto& i : r.issues) std::printf ("  %s %s %s\n", i.where.c_str(), i.code.c_str(), i.detail.c_str());
        return r.ok;
    };
    if (! ex ("referenced kit", x.referencedKit (kit, exp, "Referenced/N19B.dudukit"))) return fail ("referenced kit");
    if (! ex ("collected", x.collected (kit, exp, "Collected"))) return fail ("collected");
    if (! ex ("portable", x.monolith (kit, exp, "N19B.dudukitz"))) return fail ("monolith");
    if (! ex ("pad", x.referencedPad (kit.pads[0], true, exp, "Pads/P1.dudupad"))) return fail ("pad");
    if (! ex ("map", x.midiMap (sd::midiMapFromKit (kit, "N19B map"), exp, "Maps/N19B.dudumap"))) return fail ("map");
    if (! indexOnce ("re-index")) return fail ("re-index");
    if (! m.close (60000)) return fail ("close");
    // the read-only diagnostic of the closed data folder
    const auto d = app::diagnose (s8 (base / "AppData"));
    std::printf ("diagnose: %s\n", d.healthy ? "healthy" : "NOT healthy");
    {   // last act: the tail sentinel in the data root (the capture must contain it)
        std::FILE* tf = std::fopen (s8 (base / "AppData" / "zz-monitor-tail-sentinel.txt").c_str(), "wb");
        if (! tf) return fail ("tail sentinel");
        std::fputs ("end", tf); std::fclose (tf);
    }
    std::printf ("n19b run ok\n");
    return d.healthy ? 0 : fail ("diagnose");
}
} // namespace n19b
