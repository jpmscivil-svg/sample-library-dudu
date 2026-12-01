// Small cross-platform helpers shared by the worker host, the worker and the stores.
#pragma once
#include <cstdint>
#include <string>

namespace sld::plat
{
#ifdef _WIN32
std::wstring widen (const std::string& utf8);
std::string narrow (const std::wstring& w);
#endif

// Metadata of a path WITHOUT following a final link. Used for FsInstanceId and the quarantine key (no file content
// is read, so this is allowed in the UI process).
struct FileStat
{
    bool ok = false;
    bool isLink = false, isDir = false, isRegular = false;
    std::uint64_t volume = 0, idHigh = 0, idLow = 0;   // FsInstanceId (Windows: volume serial + 128-bit file ID)
    std::uint64_t size = 0;
    std::int64_t mtimeNs = 0;                          // LastWrite in ns since the Unix epoch
    std::uint32_t links = 0;
    std::string error;
};
FileStat statNoFollow (const std::string& utf8Path);

std::string selfExePath();
std::int64_t nowMs();       // monotonic
} // namespace sld::plat
