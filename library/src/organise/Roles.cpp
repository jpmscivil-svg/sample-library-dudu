#include "organise/Roles.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <set>

namespace sld::organise
{
const std::vector<std::string>& families()
{
    static const std::vector<std::string> f { "drums", "percussion", "keys", "strings", "brass", "woodwinds", "guitar", "bass", "vocals", "synth", "fx", "loops", "unknown" };
    return f;
}
const std::vector<std::string>& drumRoles()
{   // identical to the pinned core's kMapRoles (core/src/MidiMapsBuiltin.inc); checked by a test against midiMapRoles()
    static const std::vector<std::string> r { "Kick", "Snare", "Side Stick", "Snare Rimshot", "Hi-Hat Closed", "Hi-Hat Open", "Hi-Hat Pedal",
                                              "Rack Tom 1", "Rack Tom 2", "Rack Tom 3", "Floor Tom 1", "Floor Tom 2", "Crash 1", "Crash 2",
                                              "Ride", "Ride Bell", "China", "Splash" };
    return r;
}

namespace
{
struct Rule { std::vector<std::string> tokens; std::string family, role; };   // all tokens must occur (adjacent words joined)
// one token list per rule; the most specific (most tokens) matching rule of a level wins
const std::vector<Rule>& rules()
{
    static const std::vector<Rule> r {
        // drums (roles = core map roles)
        { { "kick" }, "drums", "Kick" }, { { "bd" }, "drums", "Kick" }, { { "bassdrum" }, "drums", "Kick" }, { { "bass", "drum" }, "drums", "Kick" },
        { { "snare" }, "drums", "Snare" }, { { "sd" }, "drums", "Snare" },
        { { "sidestick" }, "drums", "Side Stick" }, { { "side", "stick" }, "drums", "Side Stick" }, { { "rimclick" }, "drums", "Side Stick" }, { { "cross", "stick" }, "drums", "Side Stick" },
        { { "rimshot" }, "drums", "Snare Rimshot" }, { { "snare", "rim" }, "drums", "Snare Rimshot" }, { { "snare", "rimshot" }, "drums", "Snare Rimshot" },
        { { "hihat" }, "drums", "Hi-Hat Closed" }, { { "hi", "hat" }, "drums", "Hi-Hat Closed" }, { { "hh" }, "drums", "Hi-Hat Closed" }, { { "hat" }, "drums", "Hi-Hat Closed" },
        { { "hihat", "open" }, "drums", "Hi-Hat Open" }, { { "hat", "open" }, "drums", "Hi-Hat Open" }, { { "hh", "open" }, "drums", "Hi-Hat Open" }, { { "ohh" }, "drums", "Hi-Hat Open" }, { { "oh" }, "drums", "Hi-Hat Open" },
        { { "hihat", "pedal" }, "drums", "Hi-Hat Pedal" }, { { "hat", "pedal" }, "drums", "Hi-Hat Pedal" }, { { "hh", "pedal" }, "drums", "Hi-Hat Pedal" },
        { { "hihat", "closed" }, "drums", "Hi-Hat Closed" }, { { "chh" }, "drums", "Hi-Hat Closed" },
        { { "tom" }, "drums", "Rack Tom 1" }, { { "rack", "tom" }, "drums", "Rack Tom 1" }, { { "hi", "tom" }, "drums", "Rack Tom 1" }, { { "mid", "tom" }, "drums", "Rack Tom 2" },
        { { "floor", "tom" }, "drums", "Floor Tom 1" }, { { "low", "tom" }, "drums", "Floor Tom 1" },
        { { "crash" }, "drums", "Crash 1" }, { { "ride" }, "drums", "Ride" }, { { "ride", "bell" }, "drums", "Ride Bell" },
        { { "china" }, "drums", "China" }, { { "splash" }, "drums", "Splash" },
        // percussion
        { { "clap" }, "percussion", "Clap" }, { { "shaker" }, "percussion", "Shaker" }, { { "tambourine" }, "percussion", "Tambourine" },
        { { "conga" }, "percussion", "Conga" }, { { "bongo" }, "percussion", "Bongo" }, { { "cowbell" }, "percussion", "Cowbell" },
        { { "cajon" }, "percussion", "Cajon" }, { { "djembe" }, "percussion", "Djembe" }, { { "timbale" }, "percussion", "Timbale" },
        { { "woodblock" }, "percussion", "Woodblock" }, { { "triangle" }, "percussion", "Triangle" }, { { "perc" }, "percussion", "Percussion" },
        { { "percussion" }, "percussion", "Percussion" }, { { "marimba" }, "percussion", "Marimba" }, { { "vibraphone" }, "percussion", "Vibraphone" },
        { { "glockenspiel" }, "percussion", "Glockenspiel" }, { { "timpani" }, "percussion", "Timpani" },
        // keys
        { { "piano" }, "keys", "Piano" }, { { "rhodes" }, "keys", "Electric Piano" }, { { "epiano" }, "keys", "Electric Piano" }, { { "wurlitzer" }, "keys", "Electric Piano" },
        { { "organ" }, "keys", "Organ" }, { { "clavinet" }, "keys", "Clavinet" }, { { "clav" }, "keys", "Clavinet" }, { { "harpsichord" }, "keys", "Harpsichord" },
        { { "celesta" }, "keys", "Celesta" }, { { "keys" }, "keys", "Keys" },
        // strings
        { { "violin" }, "strings", "Violin" }, { { "viola" }, "strings", "Viola" }, { { "cello" }, "strings", "Cello" }, { { "contrabass" }, "strings", "Double Bass" },
        { { "double", "bass" }, "strings", "Double Bass" }, { { "harp" }, "strings", "Harp" }, { { "strings" }, "strings", "Strings" },
        // brass
        { { "trumpet" }, "brass", "Trumpet" }, { { "trombone" }, "brass", "Trombone" }, { { "tuba" }, "brass", "Tuba" }, { { "french", "horn" }, "brass", "French Horn" },
        { { "horn" }, "brass", "Horn" }, { { "brass" }, "brass", "Brass" },
        // woodwinds
        { { "flute" }, "woodwinds", "Flute" }, { { "clarinet" }, "woodwinds", "Clarinet" }, { { "oboe" }, "woodwinds", "Oboe" }, { { "bassoon" }, "woodwinds", "Bassoon" },
        { { "sax" }, "woodwinds", "Saxophone" }, { { "saxophone" }, "woodwinds", "Saxophone" }, { { "woodwind" }, "woodwinds", "Woodwinds" },
        // guitar / bass
        { { "guitar" }, "guitar", "Guitar" }, { { "gtr" }, "guitar", "Guitar" }, { { "acoustic", "guitar" }, "guitar", "Acoustic Guitar" }, { { "electric", "guitar" }, "guitar", "Electric Guitar" },
        { { "bass" }, "bass", "Bass" }, { { "bass", "guitar" }, "bass", "Bass" }, { { "synth", "bass" }, "bass", "Synth Bass" },
        // vocals
        { { "lead", "vocal" }, "vocals", "Lead Vocal" }, { { "lead", "vox" }, "vocals", "Lead Vocal" }, { { "vocal" }, "vocals", "Vocal" }, { { "vocals" }, "vocals", "Vocal" }, { { "vox" }, "vocals", "Vocal" }, { { "voice" }, "vocals", "Voice" }, { { "choir" }, "vocals", "Choir" },
        // synth
        { { "synth" }, "synth", "Synth" }, { { "pad" }, "synth", "Pad" }, { { "lead" }, "synth", "Lead" }, { { "arp" }, "synth", "Arpeggio" }, { { "pluck" }, "synth", "Pluck" },
        // fx
        { { "fx" }, "fx", "FX" }, { { "sfx" }, "fx", "FX" }, { { "riser" }, "fx", "Riser" }, { { "impact" }, "fx", "Impact" }, { { "whoosh" }, "fx", "Whoosh" },
        { { "sweep" }, "fx", "Sweep" }, { { "foley" }, "fx", "Foley" }, { { "noise" }, "fx", "Noise" }, { { "downlifter" }, "fx", "Downlifter" },
        // loops
        { { "loop" }, "loops", "Loop" }, { { "loops" }, "loops", "Loop" },
    };
    return r;
}
const std::map<std::string, std::string>& articulations()
{
    static const std::map<std::string, std::string> a {
        { "pizz", "pizzicato" }, { "pizzicato", "pizzicato" }, { "legato", "legato" }, { "staccato", "staccato" }, { "stacc", "staccato" },
        { "spiccato", "spiccato" }, { "tremolo", "tremolo" }, { "trem", "tremolo" }, { "sustain", "sustain" }, { "sus", "sustain" },
        { "muted", "muted" }, { "mute", "muted" }, { "harmonics", "harmonics" }, { "ghost", "ghost" }, { "flam", "flam" }, { "roll", "roll" },
        { "open", "open" }, { "closed", "closed" }, { "pedal", "pedal" }, { "bell", "bell" }, { "rim", "rim" }, { "aah", "aah" }, { "ooh", "ooh" },
        { "palm", "palm mute" }, { "slide", "slide" }, { "vibrato", "vibrato" }, { "marcato", "marcato" } };
    return a;
}
std::vector<std::string> tokens (const std::string& s)
{
    std::vector<std::string> out; std::string cur;
    auto flush = [&] { if (! cur.empty()) out.push_back (cur); cur.clear(); };
    for (unsigned char c : s)
    {
        if (c >= 0x80) { cur += (char) c; continue; }          // non-ASCII bytes stay inside a token (never split UTF-8)
        if (std::isalpha (c)) cur += (char) std::tolower (c);
        else flush();                                         // digits, spaces, '_', '-', '.' separate tokens
    }
    flush();
    return out;
}
bool hasSeq (const std::vector<std::string>& t, const std::vector<std::string>& seq)
{   // every word of the rule occurs at this level, in any order ("Hat Open" and "Open Hat"); a written-together form
    // ("bassdrum") is a rule of its own
    for (auto& w : seq) if (std::find (t.begin(), t.end(), w) == t.end()) return false;
    return true;
}
struct Hit { const Rule* rule = nullptr; bool conflict = false; std::string other; };
Hit best (const std::vector<std::string>& t)
{
    Hit h; size_t bestLen = 0;
    // a loop of anything is a loop: a "loop" word decides the family at its level (its instrument words do not conflict)
    for (auto& r : rules()) if (r.family == "loops" && hasSeq (t, r.tokens)) { h.rule = &r; return h; }
    for (auto& r : rules())
    {
        if (! hasSeq (t, r.tokens)) continue;
        if (r.tokens.size() > bestLen) { h.rule = &r; bestLen = r.tokens.size(); h.conflict = false; h.other.clear(); }
        else if (r.tokens.size() == bestLen && h.rule && (r.family != h.rule->family || r.role != h.rule->role))
        {   // same specificity, different meaning: ambiguous unless the family agrees (then the more general role is kept)
            if (r.family != h.rule->family) { h.conflict = true; h.other = r.family + "/" + r.role; }
        }
    }
    return h;
}
std::string joined (const std::vector<std::string>& seq) { std::string s; for (auto& x : seq) s += (s.empty() ? "" : " ") + x; return s; }
} // namespace

Label labelFromPath (const std::string& relPath)
{
    Label L;
    std::vector<std::string> parts; { std::string cur; for (char c : relPath) { if (c == '/' || c == '\\') { if (! cur.empty()) parts.push_back (cur); cur.clear(); } else cur += c; } if (! cur.empty()) parts.push_back (cur); }
    if (parts.empty()) { L.evidence = "no path"; return L; }
    // the file name (without extension) first, then the folders from the nearest outwards
    std::string file = parts.back(); if (const auto dot = file.find_last_of ('.'); dot != std::string::npos && dot > 0) file = file.substr (0, dot);
    std::vector<std::pair<std::string, std::vector<std::string>>> levels;
    levels.push_back ({ "file name '" + file + "'", tokens (file) });
    for (size_t i = parts.size() - 1; i-- > 0;) levels.push_back ({ "folder '" + parts[i] + "'", tokens (parts[i]) });
    for (auto& [where, t] : levels)
    {
        const auto h = best (t);
        if (! h.rule) continue;
        if (h.conflict) { L.evidence = "ambiguous in " + where + ": " + h.rule->family + "/" + h.rule->role + " or " + h.other; return L; }   // Unknown
        L.family = h.rule->family; L.role = h.rule->role;
        L.evidence = where + ": '" + joined (h.rule->tokens) + "'";
        break;
    }
    // an articulation from the nearest level that names one (it never changes the family)
    if (! L.unknown())
        for (auto& [where, t] : levels)
        {
            std::string found;
            for (auto& tok : t) if (auto it = articulations().find (tok); it != articulations().end()) { found = it->second; break; }
            if (found.empty()) continue;
            // hats: open / closed / pedal are already in the role
            if (L.family == "drums" && (found == "open" || found == "closed" || found == "pedal" || found == "bell" || found == "rim")) break;
            L.articulation = found; L.evidence += "; articulation from " + where;
            break;
        }
    if (L.unknown() && L.evidence.empty()) L.evidence = "no lexicon token in the path";
    return L;
}

bool validLabel (const std::string& family, const std::string& role, const std::string& articulation, std::string& error)
{
    if (std::find (families().begin(), families().end(), family) == families().end()) { error = "unknown_family"; return false; }
    auto printable = [] (const std::string& s) { for (unsigned char c : s) if (c < 0x20 || c == 0x7f) return false; return true; };
    if (role.size() > 64 || articulation.size() > 64 || ! printable (role) || ! printable (articulation)) { error = "bad_text"; return false; }
    if (family == "drums" && ! role.empty() && std::find (drumRoles().begin(), drumRoles().end(), role) == drumRoles().end()) { error = "unknown_drum_role"; return false; }
    if (family == "unknown" && (! role.empty() || ! articulation.empty())) { error = "unknown_has_no_role"; return false; }
    return true;
}
} // namespace sld::organise
