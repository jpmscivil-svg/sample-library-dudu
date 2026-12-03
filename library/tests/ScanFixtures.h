// L0b scanner test fixtures shared by the JUCE-free scanner tests: an in-process identifier (SHA-256 through a
// beneath-root handle, before/after metadata) and a disposable world with a data root and one source root.
#pragma once
#include "T.h"
#include "scan/Scanner.h"
#include "util/Platform.h"
#include "sd/Sha256.h"
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

namespace scanfx
{
namespace fsys = std::filesystem;
using namespace sld;
inline std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
inline void writeFile (const fsys::path& p, const std::string& bytes) { fsys::create_directories (p.parent_path()); std::ofstream (p, std::ios::binary) << bytes; }

// in-process stand-in for the scan worker: one handle, SHA-256 of the bytes, before/after metadata
// N20 R3-06 (fixture change, disclosed): reports the link count as the real worker does (it was always 1 here)
struct FakeIdentifier : scan::Identifier
{
    std::function<void (const scan::IdentifyRequest&)> beforeRead;     // test hook: mutate between listing and read
    std::mutex mu; int calls = 0;
    scan::IdentifyResult identify (const scan::IdentifyRequest& q) override
    {
        { std::lock_guard<std::mutex> g (mu); ++calls; }
        if (beforeRead) beforeRead (q);
        scan::IdentifyResult r;
        auto h = fs::openReadBeneath (q.rootPath, q.rootIdentity, q.rel);
        if (! h.status.ok) { r.status = h.status.error == "missing" ? scan::IdentifyResult::Missing : h.status.error == "busy" ? scan::IdentifyResult::Busy : scan::IdentifyResult::Failed; r.detail = h.status.error; return r; }
        const auto path = q.rootPath + "/" + q.rel;
        const auto before = plat::statNoFollow (path);
        sd::Sha256 sha; std::vector<unsigned char> buf (1 << 16); std::uint64_t off = 0;
        for (;;)
        {
#ifdef _WIN32
            OVERLAPPED ov {}; ov.Offset = (DWORD) off; ov.OffsetHigh = (DWORD) (off >> 32); DWORD got = 0;
            if (! ReadFile ((HANDLE) h.native, buf.data(), (DWORD) buf.size(), &got, &ov) || got == 0) break;
            const long long n = got;
#else
            const long long n = ::pread ((int) h.native, buf.data(), buf.size(), (off_t) off);
            if (n <= 0) break;
#endif
            sha.update (buf.data(), (size_t) n); off += (std::uint64_t) n;
        }
        const auto after = plat::statNoFollow (path);
        r.id = h.identity; r.size = off;
        r.mtimeNs = before.mtimeNs;
#ifdef _WIN32
        { FILE_BASIC_INFO b {}; if (GetFileInformationByHandleEx ((HANDLE) h.native, FileBasicInfo, &b, sizeof b)) r.ctimeNs = plat::fileTimeToUnixNs (b.ChangeTime.QuadPart); }
        { FILE_STANDARD_INFO si {}; if (GetFileInformationByHandleEx ((HANDLE) h.native, FileStandardInfo, &si, sizeof si)) r.links = si.NumberOfLinks; }
#else
        { struct stat st {}; if (::fstat ((int) h.native, &st) == 0) { r.ctimeNs = (std::int64_t) st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec; r.links = (std::uint64_t) st.st_nlink; } }
#endif
        r.stable = before.ok && after.ok && before.size == after.size && before.mtimeNs == after.mtimeNs && off == before.size
                   && fs::FileIdentity { before.volume, before.idHigh, before.idLow } == h.identity;
        fs::closeReadHandle (h);
        r.contentHash = sha.finishHex();
        r.pcmId = "pcm-" + r.contentHash.substr (0, 16);
        r.format = q.rel.substr (q.rel.find_last_of ('.') + 1);
        r.factsJson = "{\"bytes\":" + std::to_string (off) + "}";
        r.status = scan::IdentifyResult::Ok;
        return r;
    }
};

// N20 R1-18: everything a source must keep: every entry (no new or removed names), type, size, SHA-256, LastWrite,
// ChangeTime/ctime and attributes/mode (atime is excluded: reads may update it where the system manages it)
inline std::map<std::string, std::string> sourceFingerprint (const fsys::path& root)
{
    std::map<std::string, std::string> m; std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator (root, ec); ! ec && it != fsys::recursive_directory_iterator(); it.increment (ec))
    {
        const auto p = it->path(); std::string v;
#ifdef _WIN32
        HANDLE h = CreateFileW (p.wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        FILE_BASIC_INFO b {}; FILE_STANDARD_INFO st {};
        if (h != INVALID_HANDLE_VALUE) { GetFileInformationByHandleEx (h, FileBasicInfo, &b, sizeof b); GetFileInformationByHandleEx (h, FileStandardInfo, &st, sizeof st); CloseHandle (h); }
        v = std::to_string (b.LastWriteTime.QuadPart) + "|" + std::to_string (b.ChangeTime.QuadPart) + "|" + std::to_string (b.FileAttributes) + "|" + std::to_string (st.EndOfFile.QuadPart);
#else
        struct stat st {}; ::lstat (p.c_str(), &st);
        v = std::to_string (st.st_mtim.tv_sec) + "." + std::to_string (st.st_mtim.tv_nsec) + "|" + std::to_string (st.st_ctim.tv_sec) + "." + std::to_string (st.st_ctim.tv_nsec)
          + "|" + std::to_string (st.st_mode) + "|" + std::to_string (st.st_size) + "|" + std::to_string (st.st_nlink);
#endif
        if (it->is_regular_file (ec)) { std::ifstream in (p, std::ios::binary); std::string bytes ((std::istreambuf_iterator<char> (in)), {}); sd::Sha256 sh; sh.update (bytes.data(), bytes.size()); v += "|" + sh.finishHex(); }
        m[s8 (fsys::relative (p, root))] = v;
    }
    return m;
}

struct World
{
    fsys::path base;
    fs::RootRegistry reg;
    store::Index idx;
    explicit World (const std::string& tag, const fsys::path& existing = {})
    {
        base = existing.empty() ? fsys::path (sldt::tempDir (tag)) : existing;
        fsys::create_directories (base / "Data"); fsys::create_directories (base / "Src");
        CHECK (reg.add ("data", s8 (base / "Data"), fs::RootKind::Data).ok);
        CHECK (reg.add ("src", s8 (base / "Src"), fs::RootKind::Source).ok);
        const auto o = idx.open (reg, "data");
        if (! o.ok) sldt::note ("idx_open_failed", o.message + " (code " + std::to_string (o.code) + ")");   // N20: make a CI flake explain itself
        CHECK (o.ok);
    }
};
} // namespace scanfx
