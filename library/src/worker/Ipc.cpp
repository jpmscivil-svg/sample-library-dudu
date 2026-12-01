#include "Ipc.h"
#include <cstdint>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#else
 #include <cerrno>
 #include <unistd.h>
#endif

namespace sld::worker
{
namespace
{
// returns bytes read; 0 = EOF before anything; -1 = error
long long readAll (PipeHandle h, void* buf, std::size_t n)
{
    auto* p = static_cast<char*> (buf); std::size_t got = 0;
    while (got < n)
    {
#ifdef _WIN32
        DWORD r = 0;
        if (! ReadFile ((HANDLE) h, p + got, (DWORD) (n - got > (1u << 20) ? (1u << 20) : n - got), &r, nullptr))
            return GetLastError() == ERROR_BROKEN_PIPE ? (long long) got : -1;
        if (r == 0) return (long long) got;
#else
        const ssize_t r = ::read (h, p + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return (long long) got;
#endif
        got += (std::size_t) r;
    }
    return (long long) got;
}

bool writeAll (PipeHandle h, const void* buf, std::size_t n)
{
    auto* p = static_cast<const char*> (buf); std::size_t done = 0;
    while (done < n)
    {
#ifdef _WIN32
        DWORD w = 0;
        if (! WriteFile ((HANDLE) h, p + done, (DWORD) (n - done > (1u << 20) ? (1u << 20) : n - done), &w, nullptr) || w == 0) return false;
#else
        const ssize_t w = ::write (h, p + done, n - done);
        if (w < 0) { if (errno == EINTR) continue; return false; }
        if (w == 0) return false;                                  // no progress: never spin
#endif
        done += (std::size_t) w;
    }
    return true;
}
} // namespace

bool writeFrame (PipeHandle h, const std::string& payload)
{
    if (payload.size() > kMaxFrame) return false;
    const std::uint32_t n = (std::uint32_t) payload.size();
    const unsigned char hdr[4] = { (unsigned char) n, (unsigned char) (n >> 8), (unsigned char) (n >> 16), (unsigned char) (n >> 24) };
    return writeAll (h, hdr, 4) && writeAll (h, payload.data(), payload.size());
}

ReadStatus readFrame (PipeHandle h, std::string& out)
{
    unsigned char hdr[4];
    const auto r = readAll (h, hdr, 4);
    if (r == 0) return ReadStatus::Eof;
    if (r != 4) return ReadStatus::IoError;
    const std::uint32_t n = (std::uint32_t) hdr[0] | ((std::uint32_t) hdr[1] << 8) | ((std::uint32_t) hdr[2] << 16) | ((std::uint32_t) hdr[3] << 24);
    if (n > kMaxFrame) return ReadStatus::TooLarge;
    out.assign (n, '\0');
    return readAll (h, out.data(), n) == (long long) n ? ReadStatus::Ok : ReadStatus::IoError;
}
} // namespace sld::worker
