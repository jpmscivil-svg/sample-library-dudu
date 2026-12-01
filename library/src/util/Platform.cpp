#include "Platform.h"
#include <chrono>
#include <cstring>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <sys/stat.h>
 #include <unistd.h>
 #include <climits>
 #include <cerrno>
 #include <cstring>
#endif

namespace sld::plat
{
std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now().time_since_epoch()).count();
}

#ifdef _WIN32
std::wstring widen (const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar (CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w ((size_t) (n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar (CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), w.data(), n);
    return w;
}
std::string narrow (const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte (CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s ((size_t) (n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte (CP_UTF8, 0, w.data(), (int) w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

FileStat statNoFollow (const std::string& path)
{
    FileStat st;
    HANDLE h = CreateFileW (widen (path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) { st.error = "open_failed:" + std::to_string (GetLastError()); return st; }
    FILE_ID_INFO id {}; FILE_BASIC_INFO basic {}; FILE_STANDARD_INFO stdi {};
    const bool ok = GetFileInformationByHandleEx (h, FileIdInfo, &id, sizeof id) && GetFileInformationByHandleEx (h, FileBasicInfo, &basic, sizeof basic)
                    && GetFileInformationByHandleEx (h, FileStandardInfo, &stdi, sizeof stdi);
    CloseHandle (h);
    if (! ok) { st.error = "query_failed"; return st; }
    st.ok = true;
    st.isLink = (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    st.isDir = stdi.Directory != 0;
    st.isRegular = ! st.isDir && ! st.isLink;
    st.volume = id.VolumeSerialNumber;
    std::uint64_t hi = 0, lo = 0;
    static_assert (sizeof id.FileId.Identifier == 16);
    std::memcpy (&lo, id.FileId.Identifier, 8); std::memcpy (&hi, id.FileId.Identifier + 8, 8);
    st.idHigh = hi; st.idLow = lo;
    st.size = (std::uint64_t) stdi.EndOfFile.QuadPart;
    st.mtimeNs = (basic.LastWriteTime.QuadPart - 116444736000000000LL) * 100;
    st.links = stdi.NumberOfLinks;
    return st;
}

std::string selfExePath()
{
    std::wstring buf (32768, L'\0');
    const DWORD n = GetModuleFileNameW (nullptr, buf.data(), (DWORD) buf.size());
    buf.resize (n);
    return narrow (buf);
}
#else
FileStat statNoFollow (const std::string& path)
{
    FileStat st;
    struct stat s {};
    if (lstat (path.c_str(), &s) != 0) { st.error = std::string ("lstat_failed:") + std::strerror (errno); return st; }
    st.ok = true;
    st.isLink = S_ISLNK (s.st_mode); st.isDir = S_ISDIR (s.st_mode); st.isRegular = S_ISREG (s.st_mode);
    st.volume = (std::uint64_t) s.st_dev; st.idHigh = 0; st.idLow = (std::uint64_t) s.st_ino;
    st.size = (std::uint64_t) s.st_size;
    st.mtimeNs = (std::int64_t) s.st_mtim.tv_sec * 1000000000LL + s.st_mtim.tv_nsec;
    st.links = (std::uint32_t) s.st_nlink;
    return st;
}

std::string selfExePath()
{
    char buf[PATH_MAX];
    const ssize_t n = readlink ("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string (buf, (size_t) n) : std::string();
}
#endif
} // namespace sld::plat
