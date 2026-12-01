// Minimal deterministic JSON (objects keep insertion order; integers are kept exact as int64). Library-internal formats only.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mj
{
enum class Type { Null, Bool, Int, Real, String, Array, Object };
struct Value
{
    Type type = Type::Null;
    bool b = false; std::int64_t i = 0; double d = 0; std::string s;
    std::vector<Value> a;
    std::vector<std::pair<std::string, Value>> o;

    static Value null() { return {}; }
    static Value boolean (bool v) { Value x; x.type = Type::Bool; x.b = v; return x; }
    static Value integer (std::int64_t v) { Value x; x.type = Type::Int; x.i = v; return x; }
    static Value real (double v) { Value x; x.type = Type::Real; x.d = v; return x; }
    static Value string (std::string v) { Value x; x.type = Type::String; x.s = std::move (v); return x; }
    static Value array() { Value x; x.type = Type::Array; return x; }
    static Value object() { Value x; x.type = Type::Object; return x; }
    void set (const std::string& k, Value v);
    const Value& get (const std::string& k) const;   // returns a static null when missing
};
std::string write (const Value& v);
bool parse (const std::string& text, Value& out, std::string& error, int maxDepth = 64);
} // namespace mj
