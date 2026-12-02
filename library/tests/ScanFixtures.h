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
        { FILE_BASIC_INFO b {}; if (GetFileInformationByHandleEx ((HANDLE) h.native, FileBasicInfo, &b, sizeof b)) r.ctimeNs = (b.ChangeTime.QuadPart - 116444736000000000LL) * 100; }
#else
        { struct stat st {}; if (::fstat ((int) h.native, &st) == 0) r.ctimeNs = (std::int64_t) st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec; }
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
        CHECK (idx.open (reg, "data").ok);
    }
};
} // namespace scanfx
