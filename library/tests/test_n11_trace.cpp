// N19 §6 B - controlled Windows reproduction of N11.R017b (the unexplained "~Kicks" difference on one CI attempt).
// N11.R017b itself is unchanged (no relaxed assertion). This test repeats its scenario many times and records, for every
// object of the protected tree:
//   - an operation trace (each refused SafeWriter call and its result);
//   - two views of the metadata: the PARENT-INDEX view (FindFirstFileW: the duplicated information NTFS keeps in the
//     parent directory's index and updates lazily - what std::filesystem::directory_iterator reports) and the FILE's OWN
//     view (a handle opened for attributes only: GetFileInformationByHandleEx FileBasicInfo + FileIdInfo);
//   - content digests (names, ids, sizes, SHA-256) and the list of alternate data streams;
//   - the NTFS change journal (USN) from just before the operations to just after, filtered to the protected tree's file
//     ids: the authority on whether anything inside it was created, deleted, renamed, written or had its metadata set.
// Classification per run: "modified" if any USN record or content/own-view change touches the protected tree;
// "index-view only" if only the lazily updated parent-index view differs; "unchanged" otherwise.
// The test FAILS on any "modified" run. It reports the counts either way.
#include "T.h"
#include "fs/SafeWriter.h"
#include "sd/Sha256.h"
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
#endif

namespace fsys = std::filesystem;
using namespace sld;

#ifdef _WIN32
namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
struct OwnView { bool ok = false; LONGLONG create = 0, write = 0, change = 0, access = 0; DWORD attrs = 0; std::string id; };
struct IndexView { bool ok = false; LONGLONG create = 0, write = 0; DWORD attrs = 0; };
LONGLONG ft (FILETIME f) { return (LONGLONG) (((ULONGLONG) f.dwHighDateTime << 32) | f.dwLowDateTime); }
std::string hex (const void* p, size_t n) { static const char* k = "0123456789abcdef"; std::string s; for (size_t i = 0; i < n; ++i) { s += k[((const unsigned char*) p)[i] >> 4]; s += k[((const unsigned char*) p)[i] & 15]; } return s; }

OwnView ownView (const fsys::path& p)
{
    OwnView v;
    HANDLE h = CreateFileW (p.wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return v;
    FILE_BASIC_INFO b {}; FILE_ID_INFO id {};
    if (GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b) && GetFileInformationByHandleEx (h, FileIdInfo, &id, sizeof id))
    {
        v.ok = true; v.create = b.CreationTime.QuadPart; v.write = b.LastWriteTime.QuadPart; v.change = b.ChangeTime.QuadPart; v.access = b.LastAccessTime.QuadPart;
        v.attrs = b.FileAttributes; v.id = hex (id.FileId.Identifier, 16);
    }
    CloseHandle (h);
    return v;
}
IndexView indexView (const fsys::path& p)
{
    IndexView v; WIN32_FIND_DATAW d {};
    HANDLE h = FindFirstFileW (p.wstring().c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return v;
    v.ok = true; v.create = ft (d.ftCreationTime); v.write = ft (d.ftLastWriteTime); v.attrs = d.dwFileAttributes;
    FindClose (h);
    return v;
}
std::string streams (const fsys::path& p)
{
    WIN32_FIND_STREAM_DATA d {}; std::string s;
    HANDLE h = FindFirstStreamW (p.wstring().c_str(), FindStreamInfoStandard, &d, 0);
    if (h == INVALID_HANDLE_VALUE) return "-";
    do { s += s8 (fsys::path (d.cStreamName)) + ":" + std::to_string (d.StreamSize.QuadPart) + ";"; } while (FindNextStreamW (h, &d));
    FindClose (h);
    return s;
}
std::string fileSha (const fsys::path& p)
{
    std::ifstream in (p, std::ios::binary); std::string b ((std::istreambuf_iterator<char> (in)), {});
    sd::Sha256 h; h.update (b.data(), b.size()); return h.finishHex();
}
struct Snap
{
    std::map<std::string, OwnView> own; std::map<std::string, IndexView> idx; std::map<std::string, std::string> content;   // rel -> digest
    std::map<std::string, long long> iter;                                                                                // std::filesystem view
};
Snap snap (const fsys::path& root)
{
    // ORDER MATTERS (observer effect): the parent-index views are read first, before any handle is opened on the
    // objects, because opening a handle can make NTFS refresh the lazily updated duplicated information in the parent
    // index. The own view (handles) is read last.
    Snap s;
    std::vector<fsys::path> all { root };
    std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (root, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
    {
        all.push_back (it->path());
        s.iter[s8 (fsys::relative (it->path(), root))] = (long long) it->last_write_time (ec).time_since_epoch().count();   // exactly what N11.R017b compares
    }
    for (auto& p : all) s.idx[p == root ? std::string (".") : s8 (fsys::relative (p, root))] = indexView (p);
    for (auto& p : all)
    {
        const auto rel = p == root ? std::string (".") : s8 (fsys::relative (p, root));
        s.own[rel] = ownView (p);
        const bool dir = fsys::is_directory (p, ec);
        s.content[rel] = std::string (dir ? "dir" : "file:" + std::to_string (fsys::file_size (p, ec)) + ":" + fileSha (p)) + " streams=" + streams (p);
    }
    return s;
}

// ---- USN change journal (administrator token: GitHub Windows runners have one) -------------------------------------
struct Journal { HANDLE vol = INVALID_HANDLE_VALUE; USN_JOURNAL_DATA_V0 data {}; bool ok = false; std::string error; };
Journal openJournal (const fsys::path& anyPath)
{
    Journal j;
    const auto root = anyPath.root_name().wstring();                                           // "D:"
    j.vol = CreateFileW ((L"\\\\.\\" + root).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (j.vol == INVALID_HANDLE_VALUE) { j.error = "volume_open_failed:" + std::to_string (GetLastError()); return j; }
    DWORD got = 0;
    if (! DeviceIoControl (j.vol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &j.data, sizeof j.data, &got, nullptr)) { j.error = "query_journal_failed:" + std::to_string (GetLastError()); return j; }
    j.ok = true; return j;
}
USN nextUsn (Journal& j)
{
    DWORD got = 0; USN_JOURNAL_DATA_V0 d {};
    if (! DeviceIoControl (j.vol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &d, sizeof d, &got, nullptr)) return 0;
    return d.NextUsn;
}
struct Rec { std::string id, parent, name; DWORD reason = 0; };
std::vector<Rec> readSince (Journal& j, USN from)
{
    std::vector<Rec> out;
    READ_USN_JOURNAL_DATA_V1 q {}; q.StartUsn = from; q.ReasonMask = 0xFFFFFFFF; q.ReturnOnlyOnClose = FALSE; q.Timeout = 0; q.BytesToWaitFor = 0;
    q.UsnJournalID = j.data.UsnJournalID; q.MinMajorVersion = 2; q.MaxMajorVersion = 3;
    std::vector<unsigned char> buf (1 << 16);
    for (int guard = 0; guard < 4096; ++guard)
    {
        DWORD got = 0;
        if (! DeviceIoControl (j.vol, FSCTL_READ_USN_JOURNAL, &q, sizeof q, buf.data(), (DWORD) buf.size(), &got, nullptr) || got <= sizeof (USN)) break;
        const USN next = *(USN*) buf.data();
        for (DWORD off = sizeof (USN); off < got;)
        {
            const auto* r = (const USN_RECORD_COMMON_HEADER*) (buf.data() + off);
            if (r->RecordLength == 0) break;
            Rec x;
            if (r->MajorVersion == 2)
            {
                const auto* v = (const USN_RECORD_V2*) r;
                ULONGLONG a = v->FileReferenceNumber, b = v->ParentFileReferenceNumber; unsigned char ida[16] {}, idb[16] {};
                std::memcpy (ida, &a, 8); std::memcpy (idb, &b, 8);
                x.id = hex (ida, 16); x.parent = hex (idb, 16); x.reason = v->Reason;
                x.name = s8 (fsys::path (std::wstring ((const wchar_t*) ((const char*) v + v->FileNameOffset), v->FileNameLength / sizeof (wchar_t))));
            }
            else if (r->MajorVersion == 3)
            {
                const auto* v = (const USN_RECORD_V3*) r;
                x.id = hex (v->FileReferenceNumber.Identifier, 16); x.parent = hex (v->ParentFileReferenceNumber.Identifier, 16); x.reason = v->Reason;
                x.name = s8 (fsys::path (std::wstring ((const wchar_t*) ((const char*) v + v->FileNameOffset), v->FileNameLength / sizeof (wchar_t))));
            }
            if (! x.id.empty()) out.push_back (x);
            off += r->RecordLength;
        }
        if (next == q.StartUsn) break;
        q.StartUsn = next;
    }
    return out;
}
std::string reasons (DWORD r)
{
    static const std::pair<DWORD, const char*> k[] = { { USN_REASON_DATA_OVERWRITE, "DATA_OVERWRITE" }, { USN_REASON_DATA_EXTEND, "DATA_EXTEND" }, { USN_REASON_DATA_TRUNCATION, "DATA_TRUNCATION" },
        { USN_REASON_NAMED_DATA_OVERWRITE, "NAMED_DATA_OVERWRITE" }, { USN_REASON_NAMED_DATA_EXTEND, "NAMED_DATA_EXTEND" }, { USN_REASON_NAMED_DATA_TRUNCATION, "NAMED_DATA_TRUNCATION" },
        { USN_REASON_FILE_CREATE, "FILE_CREATE" }, { USN_REASON_FILE_DELETE, "FILE_DELETE" }, { USN_REASON_EA_CHANGE, "EA_CHANGE" }, { USN_REASON_SECURITY_CHANGE, "SECURITY_CHANGE" },
        { USN_REASON_RENAME_OLD_NAME, "RENAME_OLD" }, { USN_REASON_RENAME_NEW_NAME, "RENAME_NEW" }, { USN_REASON_INDEXABLE_CHANGE, "INDEXABLE_CHANGE" }, { USN_REASON_BASIC_INFO_CHANGE, "BASIC_INFO_CHANGE" },
        { USN_REASON_HARD_LINK_CHANGE, "HARD_LINK_CHANGE" }, { USN_REASON_COMPRESSION_CHANGE, "COMPRESSION_CHANGE" }, { USN_REASON_ENCRYPTION_CHANGE, "ENCRYPTION_CHANGE" },
        { USN_REASON_OBJECT_ID_CHANGE, "OBJECT_ID_CHANGE" }, { USN_REASON_REPARSE_POINT_CHANGE, "REPARSE_POINT_CHANGE" }, { USN_REASON_STREAM_CHANGE, "STREAM_CHANGE" }, { USN_REASON_CLOSE, "CLOSE" } };
    std::string s; for (auto& [b, n] : k) if (r & b) s += std::string (s.empty() ? "" : "|") + n; return s;
}
} // namespace
#endif

TEST (N19, B_R017bControlledWindowsTraceWithChangeJournal)
{
#ifndef _WIN32
    sldt::skip ("Windows/NTFS only (N19 §6 B)");
#else
    const int runs = 20;
    int modified = 0, indexOnly = 0, indexOnlyStale = 0, unchanged = 0, journalRuns = 0, controlIndexOnly = 0, controlModified = 0;
    std::string firstIndexOnly, firstModified, firstControl;
    auto classify = [&] (const Snap& before, const Snap& after, const std::vector<Rec>& touched, bool& mod, bool& idxOnly, bool& staleRefresh, std::string& detail)
    {
        mod = before.content != after.content || before.own.size() != after.own.size() || ! touched.empty();
        bool idxChanged = false; staleRefresh = true;
        for (auto& [rel, v] : before.own)
        {
            const auto a = after.own.count (rel) ? after.own.at (rel) : OwnView {};
            if (! a.ok || a.id != v.id || a.create != v.create || a.write != v.write || a.change != v.change || a.attrs != v.attrs) { mod = true; detail += "own~" + rel + " "; }
            const auto bi = before.idx.at (rel); const auto ai = after.idx.count (rel) ? after.idx.at (rel) : IndexView {};
            const bool iterDiff = before.iter.count (rel) && after.iter.count (rel) && before.iter.at (rel) != after.iter.at (rel);
            if (bi.write != ai.write || iterDiff)
            {
                idxChanged = true;
                // the refreshed index value is the timestamp the object's own record ALREADY had before the operations
                if (ai.write != v.write) staleRefresh = false;
                detail += "index~" + rel + " (index " + std::to_string (bi.write) + " -> " + std::to_string (ai.write) + "; own record before " + std::to_string (v.write) + ", after " + std::to_string (a.write) + ") ";
            }
        }
        for (auto& r : touched) detail += "usn[" + r.name + ":" + reasons (r.reason) + "] ";
        idxOnly = ! mod && idxChanged;
    };
    for (int run = 0; run < runs; ++run)
    {
        for (int mode = 0; mode < 3; ++mode)          // 0: export registered after the return; 1: before; 2: CONTROL (no app operation)
        {
            const auto base = fsys::path (sldt::tempDir ("n19-b"));
            fsys::create_directories (base / "Data"); fsys::create_directories (base / "Samples" / "Kicks"); fsys::create_directories (base / "Exports");
            { std::ofstream (base / "Samples" / "Kicks" / "kick.wav") << "RIFF"; }
            fs::RootRegistry reg;
            CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
            CHECK (reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok);
            const auto saved = reg.find ("src")->identity;
            reg.remove ("src");
            if (mode == 1) CHECK (reg.add ("exp", s8 (base / "Exports"), fs::RootKind::Export).ok);
            reg.addOffline ("src", s8 (base / "Samples"), fs::RootKind::Source, saved);
            fsys::rename (base / "Samples", base / "Exports" / "returned");
            const auto prot = base / "Exports" / "returned";
            Journal j = openJournal (base);
            const USN start = j.ok ? nextUsn (j) : 0;
            const auto before = snap (prot);                       // N11.R017b takes its baseline here (after the rename)
            std::set<std::string> ids; for (auto& [rel, v] : before.own) if (v.ok) ids.insert (v.id);
            std::string trace;
            if (mode == 2)
            {   // control: no SafeWriter at all - only a reader opens and closes an attributes handle on Kicks
                HANDLE h = CreateFileW ((prot / "Kicks").wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                if (h != INVALID_HANDLE_VALUE) CloseHandle (h);
                trace = "control: one FILE_READ_ATTRIBUTES open/close of Kicks";
            }
            else
            {
                if (mode == 0 && ! reg.add ("exp", s8 (base / "Exports"), fs::RootKind::Export).ok) { if (j.ok) CloseHandle (j.vol); continue; }
                fs::SafeWriter w (reg);
                auto op = [&] (const char* name, const fs::Status& st) { trace += std::string (name) + "=" + (st.ok ? "ok" : st.error) + " "; };
                op ("createNew", w.createNew ("exp", "returned/probe.bin", { 1, 2, 3 }).status);
                op ("createNew_deep", w.createNew ("exp", "returned/new/deeper/probe.bin", { 1, 2, 3 }).status);
                op ("makePrivateDir", w.makePrivateDir ("exp", "returned/.sld-staging-x").status);
                { auto lk = w.lockDirectory ("exp", "returned/Kicks"); op ("lockDirectory", lk->status); }
                auto st = w.makePrivateDir ("exp", ".stage");
                if (st.status.ok) { op ("publishOwned", w.publishOwned ("exp", ".stage", "returned/published", st.identity)); w.removeOwnedTree ("exp", ".stage", st.identity, st.token); }
                op ("createNew_elsewhere", w.createNew ("exp", "elsewhere/ok.bin", { 1 }).status);
            }
            const auto after = snap (prot);
            std::vector<Rec> touched;
            if (j.ok)
            {
                ++journalRuns;
                for (auto& r : readSince (j, start)) if (ids.count (r.id) || ids.count (r.parent)) touched.push_back (r);
                CloseHandle (j.vol);
            }
            bool mod = false, idxOnly = false, stale = false; std::string detail;
            classify (before, after, touched, mod, idxOnly, stale, detail);
            if (mode == 2) { controlModified += mod; controlIndexOnly += idxOnly; if (idxOnly && firstControl.empty()) firstControl = detail; continue; }
            if (mod) { ++modified; if (firstModified.empty()) firstModified = trace + "| " + detail; }
            else if (idxOnly) { ++indexOnly; indexOnlyStale += stale; if (firstIndexOnly.empty()) firstIndexOnly = trace + "| " + detail; }
            else ++unchanged;
            if (run == 0 && mode == 0) { sldt::note ("journal", j.ok ? "open" : j.error); sldt::note ("trace_run0", trace); }
        }
    }
    sldt::note ("app_runs", std::to_string (runs * 2) + ", journal read in " + std::to_string (journalRuns) + " runs (incl. control)");
    sldt::note ("app_classified", "modified=" + std::to_string (modified) + " index_view_only=" + std::to_string (indexOnly) + " (refreshed to the pre-existing own value: "
                + std::to_string (indexOnlyStale) + ") unchanged=" + std::to_string (unchanged));
    sldt::note ("control_no_app", "modified=" + std::to_string (controlModified) + " index_view_only=" + std::to_string (controlIndexOnly) + " of " + std::to_string (runs));
    if (! firstIndexOnly.empty()) sldt::note ("first_index_view_only", firstIndexOnly);
    if (! firstControl.empty()) sldt::note ("first_control_index_view_only", firstControl);
    if (! firstModified.empty()) sldt::note ("first_modified", firstModified);
    CHECK_EQ (modified, 0);
    CHECK_EQ (indexOnlyStale, indexOnly);                    // every index-only difference is a refresh to the true, older value
    CHECK_EQ (controlModified, 0);
#endif
}
