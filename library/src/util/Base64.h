// Minimal base64 (RFC 4648, padded) for binary payloads inside JSON IPC frames. decode() is strict: wrong length,
// bad characters or bad padding fail.
#pragma once
#include <cstdint>
#include <string>

namespace sld::b64
{
inline std::string encode (const void* data, std::size_t n)
{
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto* p = static_cast<const unsigned char*> (data);
    std::string o; o.reserve ((n + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= n; i += 3)
    {
        const std::uint32_t v = (std::uint32_t) p[i] << 16 | (std::uint32_t) p[i + 1] << 8 | p[i + 2];
        o += k[v >> 18]; o += k[(v >> 12) & 63]; o += k[(v >> 6) & 63]; o += k[v & 63];
    }
    if (n - i == 1) { const std::uint32_t v = (std::uint32_t) p[i] << 16; o += k[v >> 18]; o += k[(v >> 12) & 63]; o += "=="; }
    else if (n - i == 2) { const std::uint32_t v = (std::uint32_t) p[i] << 16 | (std::uint32_t) p[i + 1] << 8; o += k[v >> 18]; o += k[(v >> 12) & 63]; o += k[(v >> 6) & 63]; o += '='; }
    return o;
}
inline bool decode (const std::string& s, std::string& out)
{
    out.clear();
    if (s.size() % 4) return false;
    auto val = [] (char c) -> int { if (c >= 'A' && c <= 'Z') return c - 'A'; if (c >= 'a' && c <= 'z') return c - 'a' + 26; if (c >= '0' && c <= '9') return c - '0' + 52; if (c == '+') return 62; if (c == '/') return 63; return -1; };
    out.reserve (s.size() / 4 * 3);
    for (std::size_t i = 0; i < s.size(); i += 4)
    {
        const bool last = i + 4 == s.size();
        const int a = val (s[i]), b = val (s[i + 1]);
        const int c = s[i + 2] == '=' && last ? -2 : val (s[i + 2]);
        const int d = s[i + 3] == '=' && last ? -2 : val (s[i + 3]);
        if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2)) return false;
        const std::uint32_t v = (std::uint32_t) a << 18 | (std::uint32_t) b << 12 | (std::uint32_t) (c < 0 ? 0 : c) << 6 | (std::uint32_t) (d < 0 ? 0 : d);
        out += (char) (v >> 16);
        if (c >= 0) out += (char) ((v >> 8) & 0xff);
        if (d >= 0) out += (char) (v & 0xff);
    }
    return true;
}
} // namespace sld::b64
