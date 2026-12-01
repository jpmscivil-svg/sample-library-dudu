#include "MiniJson.h"
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mj
{
void Value::set (const std::string& k, Value v)
{
    for (auto& kv : o) if (kv.first == k) { kv.second = std::move (v); return; }
    o.emplace_back (k, std::move (v));
}
const Value& Value::get (const std::string& k) const
{
    static const Value nothing;
    for (auto& kv : o) if (kv.first == k) return kv.second;
    return nothing;
}

static void esc (std::string& out, const std::string& s)
{
    out += '"';
    for (unsigned char c : s)
    {
        switch (c)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf (b, sizeof b, "\\u%04x", c); out += b; }
                else out += (char) c;
        }
    }
    out += '"';
}

static void writeTo (std::string& out, const Value& v)
{
    switch (v.type)
    {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += v.b ? "true" : "false"; break;
        case Type::Int: out += std::to_string (v.i); break;
        case Type::Real:
        {
            if (! std::isfinite (v.d)) { out += "null"; break; }
            char b[40]; std::snprintf (b, sizeof b, "%.17g", v.d); out += b;
            if (! std::strpbrk (b, ".eEn")) out += ".0";    // keep real-ness on round trip
            break;
        }
        case Type::String: esc (out, v.s); break;
        case Type::Array:
            out += '['; for (size_t i = 0; i < v.a.size(); ++i) { if (i) out += ','; writeTo (out, v.a[i]); } out += ']'; break;
        case Type::Object:
            out += '{'; for (size_t i = 0; i < v.o.size(); ++i) { if (i) out += ','; esc (out, v.o[i].first); out += ':'; writeTo (out, v.o[i].second); } out += '}'; break;
    }
}
std::string write (const Value& v) { std::string s; writeTo (s, v); return s; }

namespace
{
struct P
{
    const std::string& t; size_t i = 0; std::string err; int maxDepth;
    void ws() { while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) ++i; }
    bool fail (const char* m) { if (err.empty()) err = std::string (m) + " at " + std::to_string (i); return false; }
    bool lit (const char* w) { const size_t n = std::strlen (w); if (t.compare (i, n, w) != 0) return fail ("bad literal"); i += n; return true; }
    static void utf8 (std::string& o, unsigned cp)
    {
        if (cp < 0x80) o += (char) cp;
        else if (cp < 0x800) { o += (char) (0xC0 | (cp >> 6)); o += (char) (0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { o += (char) (0xE0 | (cp >> 12)); o += (char) (0x80 | ((cp >> 6) & 0x3F)); o += (char) (0x80 | (cp & 0x3F)); }
        else { o += (char) (0xF0 | (cp >> 18)); o += (char) (0x80 | ((cp >> 12) & 0x3F)); o += (char) (0x80 | ((cp >> 6) & 0x3F)); o += (char) (0x80 | (cp & 0x3F)); }
    }
    bool hex4 (unsigned& v)
    {
        if (i + 4 > t.size()) return fail ("short \\u");
        v = 0;
        for (int k = 0; k < 4; ++k)
        {
            const char c = t[i++]; v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned) (c - '0'); else if (c >= 'a' && c <= 'f') v |= (unsigned) (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (unsigned) (c - 'A' + 10); else return fail ("bad hex");
        }
        return true;
    }
    bool str (std::string& o)
    {
        if (t[i] != '"') return fail ("expected string");
        ++i;
        while (i < t.size() && t[i] != '"')
        {
            const char c = t[i++];
            if ((unsigned char) c < 0x20) return fail ("control char in string");
            if (c != '\\') { o += c; continue; }
            if (i >= t.size()) return fail ("bad escape");
            const char e = t[i++];
            switch (e)
            {
                case '"': o += '"'; break; case '\\': o += '\\'; break; case '/': o += '/'; break;
                case 'b': o += '\b'; break; case 'f': o += '\f'; break; case 'n': o += '\n'; break; case 'r': o += '\r'; break; case 't': o += '\t'; break;
                case 'u':
                {
                    unsigned cp; if (! hex4 (cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00)
                    {
                        unsigned lo; if (i + 2 > t.size() || t[i] != '\\' || t[i + 1] != 'u') return fail ("lone surrogate"); i += 2;
                        if (! hex4 (lo) || lo < 0xDC00 || lo > 0xDFFF) return fail ("bad surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8 (o, cp); break;
                }
                default: return fail ("bad escape");
            }
        }
        if (i >= t.size()) return fail ("unterminated string");
        ++i; return true;
    }
    bool val (Value& v, int depth)
    {
        if (depth > maxDepth) return fail ("too deep");
        ws(); if (i >= t.size()) return fail ("unexpected end");
        const char c = t[i];
        if (c == 'n') { v = Value::null(); return lit ("null"); }
        if (c == 't') { v = Value::boolean (true); return lit ("true"); }
        if (c == 'f') { v = Value::boolean (false); return lit ("false"); }
        if (c == '"') { v = Value::string (""); return str (v.s); }
        if (c == '[')
        {
            v = Value::array(); ++i; ws();
            if (i < t.size() && t[i] == ']') { ++i; return true; }
            for (;;)
            {
                Value e; if (! val (e, depth + 1)) return false; v.a.push_back (std::move (e)); ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == ']') { ++i; return true; }
                return fail ("expected , or ]");
            }
        }
        if (c == '{')
        {
            v = Value::object(); ++i; ws();
            if (i < t.size() && t[i] == '}') { ++i; return true; }
            for (;;)
            {
                ws(); std::string k; if (i >= t.size() || ! str (k)) return fail ("expected key"); ws();
                for (auto& kv : v.o) if (kv.first == k) return fail ("duplicate key");
                if (i >= t.size() || t[i] != ':') return fail ("expected :");
                ++i;
                Value e; if (! val (e, depth + 1)) return false; v.o.emplace_back (std::move (k), std::move (e)); ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == '}') { ++i; return true; }
                return fail ("expected , or }");
            }
        }
        // number
        const size_t start = i; bool real = false;
        if (t[i] == '-') ++i;
        while (i < t.size() && ((t[i] >= '0' && t[i] <= '9') || t[i] == '.' || t[i] == 'e' || t[i] == 'E' || t[i] == '+' || t[i] == '-'))
        { if (t[i] == '.' || t[i] == 'e' || t[i] == 'E') real = true; ++i; }
        const std::string num = t.substr (start, i - start);
        if (num.empty() || num == "-") return fail ("bad value");
        char* end = nullptr;
        errno = 0;
        if (real) { v = Value::real (std::strtod (num.c_str(), &end)); if (! std::isfinite (v.d)) return fail ("number out of range"); }
        else { v = Value::integer ((std::int64_t) std::strtoll (num.c_str(), &end, 10)); }
        if (errno == ERANGE) return fail ("number out of range");
        if (end != num.c_str() + num.size()) return fail ("bad number");
        return true;
    }
};
} // namespace

bool parse (const std::string& text, Value& out, std::string& error, int maxDepth)
{
    P p { text, 0, {}, maxDepth };
    if (! p.val (out, 0)) { error = p.err; return false; }
    p.ws();
    if (p.i != text.size()) { error = "trailing data at " + std::to_string (p.i); return false; }
    return true;
}
} // namespace mj
