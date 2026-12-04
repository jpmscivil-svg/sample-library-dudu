// L0c C3 (design D2 4.3; review B1-10/-18): smart collections and saved searches as a small, validated rule language.
// A rule is JSON - stored in user data, so restored from untrusted backups: it is VALIDATED on EVERY load (depth <= 4,
// <= 32 terms, lists <= 1000 values, strings <= 256 bytes, only the fields and operators below; anything else is a
// visible error, never ignored). It is never pasted into SQL: index terms compile to fixed column expressions with
// bound values; user-data terms are first evaluated on the user-data connection into a bounded key set (two-phase).
//   { "all": [ term... ] } | { "any": [ term... ] } | { "not": term } | { "f": field, "op": op, "v": value }
//   index fields:  format (=, in)  root (=, in)  text (contains)  fact (has)  duplicate (is)  family (=, in)  role (=, in)
//   user fields:   rating (=, >=, <=)  favourite (is)  archived (is)  protected (is)  tag (has)  collection (in)
//   family/role use the effective label: the owner's override if any, otherwise the path label.
#pragma once
#include "util/MiniJson.h"
#include <memory>
#include <string>
#include <vector>

namespace sld::organise
{
struct Term
{
    enum Kind { All, Any, Not, Leaf } kind = Leaf;
    std::vector<Term> kids;
    std::string field, op;
    std::vector<std::string> values;   // strings ("in" lists, single values); numbers as text
    std::int64_t number = 0;           // rating comparisons
    bool flag = false;                 // "is" fields
};
struct RuleLimits { int maxDepth = 4, maxTerms = 32, maxList = 1000, maxString = 256; };
// false + error ("rule_invalid: <why>") for anything outside the language
bool parseRule (const std::string& json, Term& out, std::string& error, const RuleLimits& lim = {});
bool isUserField (const std::string& f);
} // namespace sld::organise
