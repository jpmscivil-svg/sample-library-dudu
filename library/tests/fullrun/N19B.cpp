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
#include "kit/Preview.h"
#include "sd/Sha256.h"
#include "sd/Presets.h"
#include "util/MiniJson.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <map>
#include <random>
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

// G2C-11: an enumeration that fails part-way is a failure (never a partial inventory presented as complete)
bool gObjectsFailed = false;
std::vector<fsys::path> objects (const fsys::path& root)
{
    std::vector<fsys::path> all { root }; std::error_code ec;
    auto it = fsys::recursive_directory_iterator (root, fsys::directory_options::none, ec);
    for (; ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
        all.push_back (it->path());
    if (ec) { gObjectsFailed = true; std::fprintf (stderr, "N19B: enumeration of %s failed: %s\n", s8 (root).c_str(), ec.message().c_str()); }
    std::sort (all.begin(), all.end());
    return all;
}
std::string relOf (const fsys::path& p, const fsys::path& root) { return p == root ? std::string (".") : s8 (fsys::relative (p, root)); }
// SLD-G2a-002: the run's identity, made by --n19b-setup in <base>/n19b-manifest.json (beside the source root, never in it);
// every evidence file carries it and the checker requires them all to match
std::string runIdOf (const fsys::path& sourceRoot)
{
    std::string text, e; mj::Value v;
    std::ifstream in (sourceRoot.parent_path() / "n19b-manifest.json", std::ios::binary);
    if (! in) return {};
    text.assign ((std::istreambuf_iterator<char> (in)), {});
    if (! mj::parse (text, v, e) || v.get ("run_id").type != mj::Type::String) return {};
    return v.get ("run_id").s;
}

#ifdef _WIN32
using NtQueryInformationFile_t = LONG (NTAPI*) (HANDLE, void*, void*, ULONG, int);
// SLD-G2a-002: a digest read succeeds only when every read succeeded and the bytes read are the stream's size;
// otherwise "" (the object's digest is then marked failed - never a hash of a partial read)
std::string fileSha (HANDLE h, std::int64_t expected = -1)
{
    sd::Sha256 sh; std::vector<char> b (1 << 16); DWORD got = 0; LARGE_INTEGER z {}; std::int64_t total = 0;
    if (! SetFilePointerEx (h, z, nullptr, FILE_BEGIN)) return {};
    for (;;)
    {
        if (! ReadFile (h, b.data(), (DWORD) b.size(), &got, nullptr)) return {};
        if (got == 0) break;
        sh.update (b.data(), got); total += got;
    }
    if (expected >= 0 && total != expected) return {};
    return sh.finishHex();
}
std::string streamDigests (const fsys::path& p)
{
    WIN32_FIND_STREAM_DATA d {}; std::string s;
    HANDLE h = FindFirstStreamW (p.wstring().c_str(), FindStreamInfoStandard, &d, 0);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_HANDLE_EOF ? std::string() : std::string ("-");   // no stream / failed
    do
    {
        const std::wstring name (d.cStreamName);
        std::string dig;
        if (name != L"::$DATA")
        {   // a named stream's content, read with read-only access
            HANDLE sh = CreateFileW ((p.wstring() + name.substr (0, name.size() - 6)).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (sh != INVALID_HANDLE_VALUE) { dig = fileSha (sh, d.StreamSize.QuadPart); CloseHandle (sh); }
            if (dig.empty()) { FindClose (h); return "-"; }       // a stream that could not be read: the digest failed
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
    std::string errs;                                             // SLD-G2a-002: every read is checked; any failure is recorded
    if (! GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b)) errs += "basic;";
    if (! GetFileInformationByHandleEx (h, FileIdInfo, &id, sizeof id)) errs += "id;";
    if (! GetFileInformationByHandleEx (h, FileStandardInfo, &st, sizeof st)) errs += "standard;";
    if (! GetFileInformationByHandleEx (h, FileAttributeTagInfo, &tag, sizeof tag)) errs += "tag;";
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
        const bool eaOk = q && q (h, iosb, &ea, sizeof ea, 7 /* FileEaInformation */) == 0;
        if (! eaOk) errs += "ea;";                                   // G2C-11: a failed read is a failure, not a value
        v.set ("ea_size", mj::Value::integer (eaOk ? (std::int64_t) ea : -1));
    }
    if (! dir)
    {
        const auto sha = fileSha (h, st.EndOfFile.QuadPart);
        if (sha.empty()) errs += "content;";
        v.set ("sha256", mj::Value::string (sha));
    }
    CloseHandle (h);
    const auto streams = streamDigests (p);                       // G2C-01: named streams of directories too
    if (streams == "-") errs += "streams;";
    v.set ("streams", mj::Value::string (streams));
    const auto sec = sdHash (p);
    if (sec == "-") errs += "security;";
    v.set ("security", mj::Value::string (sec));
    {
        wchar_t sn[1024] {}; DWORD n = GetShortPathNameW (p.wstring().c_str(), sn, 1024);
        if (n >= 1024) n = 0;                                         // G2C-11: a result that does not fit is a failure
        if (! n) errs += "short_name;";
        v.set ("short_name", mj::Value::string (n ? s8 (fsys::path (std::wstring (sn, n)).filename()) : std::string ("-")));
    }
    v.set ("read_ok", mj::Value::boolean (errs.empty()));
    if (! errs.empty()) v.set ("error", mj::Value::string ("read_failed:" + errs));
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
    if (gObjectsFailed) return fail ("enumeration failed: the inventory would be partial");
    mj::Value top = mj::Value::object();
    top.set ("root", mj::Value::string (dir));
    top.set ("run_id", mj::Value::string (runIdOf (root)));
#ifdef _WIN32
    top.set ("platform", mj::Value::string ("windows"));
#else
    top.set ("platform", mj::Value::string ("posix"));
#endif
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
    mj::Value frns = mj::Value::object(); int n = 0;
    const auto objs = objects (root);
    if (gObjectsFailed) { CloseHandle (j.vol); return fail ("enumeration failed: the reference set would be partial"); }
    for (auto& p : objs)
    {
        const auto frn = frnOf (p);
        if (frn.empty()) { top.set ("error", mj::Value::string ("no file reference for " + relOf (p, root))); writeText (out, mj::write (top)); CloseHandle (j.vol); return fail ("frn " + relOf (p, root)); }
        frns.set (frn, mj::Value::string (relOf (p, root))); ++n;
    }
    top.set ("run_id", mj::Value::string (runIdOf (root)));
    top.set ("objects", mj::Value::integer (n));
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
    top.set ("run_id", st.get ("run_id"));
    top.set ("journal_id", st.get ("journal_id")); top.set ("start_usn", st.get ("start_usn"));
    top.set ("journal_id_now", mj::Value::string (std::to_string (j.data.UsnJournalID)));   // G2C-15: measured here, not copied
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
    put (base / "External" / "reference.wav", wav16 (2400, 99));   // a one-shot outside reference (not a source)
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
    {   // SLD-G2a-002: the expected inventory and the run identity, fixed BEFORE monitoring starts
        std::random_device rd; std::string id;
        for (int i = 0; i < 4; ++i) { const std::uint32_t x = rd() ^ (std::uint32_t) std::chrono::steady_clock::now().time_since_epoch().count(); id += hex (&x, 4); }
        mj::Value man = mj::Value::object(), list = mj::Value::array();
        for (auto& p : objects (src)) list.a.push_back (mj::Value::string (relOf (p, src)));
        if (gObjectsFailed) return fail ("enumeration failed: the manifest would be partial");
        man.set ("run_id", mj::Value::string (id));
        man.set ("source_root", mj::Value::string (s8 (fsys::absolute (src))));
        man.set ("object_count", mj::Value::integer ((std::int64_t) list.a.size()));
        man.set ("objects", list);
        if (! writeText (s8 (base / "n19b-manifest.json"), mj::write (man))) return fail ("manifest");
        std::printf ("n19b run id %s: %d objects in the manifest\n", id.c_str(), (int) list.a.size());
    }
    std::printf ("n19b setup ok: %d audio files + edge cases in %s\n", n, s8 (src).c_str());
    return 0;
}

int run (const std::string& baseText, const std::string& exe)
{
    const auto base = u8 (baseText);
    const auto runId = runIdOf (base / "Samples");
    if (runId.empty()) return fail ("no run identity (n19b-manifest.json from --n19b-setup)");
    {   // G2C-07: one session per setup - a run identity is never reused
        std::error_code ec;
        if (fsys::exists (base / ("zz-n19b-start-" + runId + ".txt"), ec)) return fail ("this setup's run identity was already used: run --n19b-setup again");
    }
    auto sentinel = [&] (const char* which)
    {   // SLD-G2a-002: the session's first and last acts, named with the run identity (the capture must contain both)
        std::FILE* f = std::fopen (s8 (base / ("zz-n19b-" + std::string (which) + "-" + runId + ".txt")).c_str(), "wb");   // beside the data root (an open needs it empty)
        if (! f) return false;
        std::fputs (which, f); std::fclose (f); return true;
    };
    if (! sentinel ("start")) return fail ("start sentinel");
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
    // SLD-G2a-002 (N25): the source-touching paths the N24 trace did not cover
    {   // edit identity: location-scope edits re-check each file's identity in a worker (metadata only)
        std::vector<app::AppModel::DiscoverRow> some (rows.begin(), rows.begin() + std::min<size_t> (rows.size(), 6));
        const auto a = m.setItemField (some, app::AppModel::ItemField::Favourite, 1, app::AppModel::Scope::Location);
        const auto b = m.tagItems (some, "n19b", true, app::AppModel::Scope::Location);
        std::printf ("edit identity (location scope): favourite %d ok / %d skipped, tag %d ok / %d skipped\n", a.ok, (int) a.skipped.size(), b.ok, (int) b.skipped.size());
        if (a.ok == 0 || b.ok == 0) return fail ("location edits");
    }
    {   // describe + similarity, including an external one-shot reference and a reference that is a source file
        const auto d = m.describe (1000);
        std::printf ("describe: %d described, %d failed%s\n", d.described, d.failed, d.error.empty() ? "" : (" (" + d.error + ")").c_str());
        app::AppModel::SimilarQuery q; std::string e1, e2, e3;
        const auto h1 = rows.empty() ? std::vector<app::AppModel::SimilarHit>() : m.similarTo (rows[0], q, &e1);
        const auto h2 = m.similarToFile (s8 (base / "External" / "reference.wav"), q, &e2, nullptr, 30000);
        const auto h3 = rows.empty() ? std::vector<app::AppModel::SimilarHit>() : m.similarToFile (kit::absPathIn (m.registry(), rows[0].rootId, rows[0].rel), q, &e3, nullptr, 30000);
        std::printf ("similarity: %d / external %d%s / source-file reference %d%s\n", (int) h1.size(), (int) h2.size(), e2.empty() ? "" : (" " + e2).c_str(), (int) h3.size(), e3.empty() ? "" : (" " + e3).c_str());
        if (d.described == 0 || h2.empty() || h3.empty()) return fail ("describe / similarity");
    }
    {   // preview / kit decode: the kit's samples decoded by workers into the preview (no device)
        kit::KitPreview pv (m.auditionCache());
        std::string e;
        if (! pv.prepare (48000.0, 512, e)) return fail ("preview prepare: " + e);
        pv.beginLoad();
        auto L = pv.load (m.pool(), m.registry(), kit);
        const int loaded = L.loaded, notLoaded = L.notLoaded;
        const bool pub = pv.publish (kit, std::move (L), e);
        std::printf ("preview decode: %d loaded, %d not loaded, published %s\n", loaded, notLoaded, pub ? "yes" : ("no: " + e).c_str());
        pv.unload();
        if (loaded == 0 || ! pub) return fail ("preview decode");
    }
    {   // organise: labels, grouping, a smart collection, archive + its rule query
        std::vector<app::AppModel::DiscoverRow> some (rows.begin(), rows.begin() + std::min<size_t> (rows.size(), 4));
        (void) m.setItemField (some, app::AppModel::ItemField::Favourite, 1);   // audio scope too: the rule below matches these
        const int relabelled = m.relabel (5000);
        const auto groups = m.groupItems (rows);
        const auto lab = m.setLabel (some, "fx", "Impact", "");
        std::string e;
        const std::string rule = R"({"f":"favourite","op":"is","v":true})";
        const bool smart = m.saveSmartCollection ("n19b favourites", rule, e);
        app::AppModel::DiscoverFilter rf; rf.rule = rule;
        const auto ruleCount = m.discoverCount (rf, &e);
        const auto arch = m.setItemField (std::vector<app::AppModel::DiscoverRow> (some.begin(), some.begin() + std::min<size_t> (some.size(), 2)), app::AppModel::ItemField::Archived, 1);
        std::printf ("organise: relabelled %d, %d group items, label %d ok, smart collection %s, rule count %lld, archived %d ok%s\n", relabelled, (int) groups.size(),
                     lab.ok, smart ? "saved" : "NOT saved", (long long) ruleCount, arch.ok, e.empty() ? "" : (" (" + e + ")").c_str());
        if (groups.empty() || ! smart || ruleCount <= 0 || lab.ok == 0 || arch.ok == 0) return fail ("organise");
    }
    {   // source removal and restore (the index rows of the source go, the source is untouched; restore re-reads it)
        const auto rm = m.removeSource (src);
        const auto rs = m.restoreSource (src);
        std::printf ("source removal: %s%s, restore: %s\n", rm.ok ? "ok" : rm.error.c_str(), rm.detail.empty() ? "" : (" (" + rm.detail + ")").c_str(), rs.ok ? "ok" : rs.error.c_str());
        if (! rm.ok || ! rs.ok || ! rm.detail.empty()) return fail ("remove / restore");   // a complete removal: nothing paused
    }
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
    if (! sentinel ("end")) return fail ("end sentinel");
    std::printf ("n19b run ok\n");
    return d.healthy ? 0 : fail ("diagnose");
}
} // namespace n19b
