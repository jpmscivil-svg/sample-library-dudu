#include "organise/Rule.h"
#include <map>
#include <set>

namespace sld::organise
{
namespace
{
const std::map<std::string, std::set<std::string>>& fieldOps()
{
    static const std::map<std::string, std::set<std::string>> m {
        { "format", { "=", "in" } }, { "root", { "=", "in" } }, { "text", { "contains" } }, { "fact", { "has" } }, { "duplicate", { "is" } },
        { "family", { "=", "in" } }, { "role", { "=", "in" } },
        { "rating", { "=", ">=", "<=" } }, { "favourite", { "is" } }, { "archived", { "is" } }, { "protected", { "is" } },
        { "tag", { "has" } }, { "collection", { "in" } } };
    return m;
}
struct P
{
    const RuleLimits& lim; int terms = 0; std::string err;
    bool fail (const std::string& e) { if (err.empty()) err = "rule_invalid: " + e; return false; }
    bool str (const mj::Value& v, std::string& out)
    {
        if (v.type != mj::Type::String) return fail ("value must be text");
        if ((int) v.s.size() > lim.maxString) return fail ("text too long");
        for (unsigned char c : v.s) if (c < 0x20 || c == 0x7f) return fail ("control character in text");
        out = v.s; return true;
    }
    bool term (const mj::Value& v, Term& t, int depth)
    {
        if (depth > lim.maxDepth) return fail ("nested deeper than " + std::to_string (lim.maxDepth));
        if (++terms > lim.maxTerms) return fail ("more than " + std::to_string (lim.maxTerms) + " terms");
        if (v.type != mj::Type::Object || v.o.empty()) return fail ("a term must be an object");
        if (v.o.size() == 1 && (v.o[0].first == "all" || v.o[0].first == "any"))
        {
            t.kind = v.o[0].first == "all" ? Term::All : Term::Any;
            const auto& a = v.o[0].second;
            if (a.type != mj::Type::Array || a.a.empty()) return fail ("'" + v.o[0].first + "' needs a non-empty list");
            for (auto& x : a.a) { Term k; if (! term (x, k, depth + 1)) return false; t.kids.push_back (std::move (k)); }
            return true;
        }
        if (v.o.size() == 1 && v.o[0].first == "not")
        {
            t.kind = Term::Not; Term k; if (! term (v.o[0].second, k, depth + 1)) return false; t.kids.push_back (std::move (k)); return true;
        }
        t.kind = Term::Leaf;
        std::set<std::string> keys; for (auto& kv : v.o) { if (! keys.insert (kv.first).second) return fail ("repeated key"); if (kv.first != "f" && kv.first != "op" && kv.first != "v") return fail ("unknown key '" + kv.first + "'"); }
        if (! keys.count ("f") || ! keys.count ("op") || ! keys.count ("v")) return fail ("a term needs f, op and v");
        if (! str (v.get ("f"), t.field) || ! str (v.get ("op"), t.op)) return false;
        const auto it = fieldOps().find (t.field);
        if (it == fieldOps().end()) return fail ("unknown field '" + t.field + "'");
        if (! it->second.count (t.op)) return fail ("operator '" + t.op + "' not allowed for " + t.field);
        const auto& val = v.get ("v");
        if (t.op == "is") { if (val.type != mj::Type::Bool) return fail (t.field + " needs true or false"); t.flag = val.b; return true; }
        if (t.field == "rating")
        {
            if (val.type != mj::Type::Int || val.i < 0 || val.i > 5) return fail ("rating needs a number 0..5");
            t.number = val.i; return true;
        }
        if (t.op == "in")
        {
            if (val.type != mj::Type::Array || val.a.empty()) return fail (t.field + " 'in' needs a non-empty list");
            if ((int) val.a.size() > lim.maxList) return fail ("list longer than " + std::to_string (lim.maxList));
            for (auto& x : val.a) { std::string s; if (! str (x, s)) return false; t.values.push_back (s); }
            return true;
        }
        std::string s; if (! str (val, s)) return false;
        if (s.empty() && t.field != "text") return fail (t.field + " needs a value");
        t.values.push_back (s);
        return true;
    }
};
} // namespace

bool parseRule (const std::string& json, Term& out, std::string& error, const RuleLimits& lim)
{
    if (json.size() > 64 * 1024) { error = "rule_invalid: rule too long"; return false; }
    mj::Value v; std::string e;
    if (! mj::parse (json, v, e, lim.maxDepth * 3 + 4)) { error = "rule_invalid: " + e; return false; }
    P p { lim };
    Term t;
    if (! p.term (v, t, 1)) { error = p.err; return false; }
    out = std::move (t);
    return true;
}

bool isUserField (const std::string& f)
{
    return f == "rating" || f == "favourite" || f == "archived" || f == "protected" || f == "tag" || f == "collection";
}
} // namespace sld::organise
