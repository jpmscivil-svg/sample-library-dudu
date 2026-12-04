// L0c C3/C6 (design D2 3 C0, 4.3, 4.7; RA1 RM-3.1): the genre-neutral role model and the deterministic path lexicon.
//  * A label is family / role / articulation. Families cover drums, percussion, pitched instruments, voice, synths, FX,
//    loops - and UNKNOWN, a first-class value: no rule guesses beyond its evidence.
//  * labelFromPath() looks only at the path (folder and file-name tokens; the UI process parses no audio). The file
//    name outranks folders; a conflict between families at the same level is Unknown with the conflict as evidence.
//  * Drum roles are the 18 kit-piece roles of the pinned core's built-in MIDI maps, so a drum label binds to a map
//    without translation (RM-4). Every other family's roles are open text (owner-editable, extensible).
#pragma once
#include <string>
#include <vector>

namespace sld::organise
{
constexpr int kLexiconVersion = 1;
struct Label
{
    std::string family = "unknown", role, articulation;
    std::string evidence;            // e.g. "file name token 'kick'" or "folder 'Strings/Violin pizz': 'violin', 'pizz'"
    bool unknown() const { return family == "unknown"; }
};
const std::vector<std::string>& families();
const std::vector<std::string>& drumRoles();             // the 18 kit-piece roles of the core's built-in maps
Label labelFromPath (const std::string& relPath);        // '/'-separated, UTF-8
// owner edits: family must be one of families(); role/articulation <= 64 bytes, printable; drum roles from drumRoles()
bool validLabel (const std::string& family, const std::string& role, const std::string& articulation, std::string& error);
} // namespace sld::organise
