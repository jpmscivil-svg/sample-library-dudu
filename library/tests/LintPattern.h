// L0c code rule (design D2 4.6, B1-14; widened after reviews B2-14, B3-12, B4-03 and B5-03): every direct file-system call in the
// product sources - reads, writes, renames, deletes, links, attribute changes, any std::filesystem use (aliases too) -
// so that the ratchet in test_l0c_lint.cpp sees each one. Calls are COUNTED (several on one line count several times)
// and the pattern tolerates any whitespace before '('. Shared by the ratchet and by the review tests that attack it.
#pragma once
#include <cctype>
#include <iterator>
#include <regex>
#include <string>

namespace sldt
{
inline const std::regex& fileCallPattern()
{
    static const std::regex r (
        // std::filesystem and any alias of it (alias uses are caught by the mutating member names below)
        R"(std::filesystem\b|fsys::|\b(?:basic_|w)?(?:i|o)?fstream\b|\b(?:basic_|w)?filebuf\b|\bfopen|\bfreopen|_wfopen|_wopen\b|\bmkstemp|\bmkdtemp|\btmpfile\s*\(|)"
        R"(\bremove_all\s*\(|\bcreate_directories\s*\(|\bcreate_directory\s*\(|\bcopy_file\s*\(|\bresize_file\s*\(|\bpermissions\s*\(|\bcreate_symlink|\bcreate_directory_symlink|)"
        R"(\bcreate_hard_link|\blast_write_time\s*\(|\bcopy_symlink|\w+::copy\s*\(|)"
        // Win32
        R"(\bCreateFile\w*|\bWriteFile\w*|\b(?:DeleteFile|MoveFile|CopyFile|ReplaceFile|CreateDirectory|RemoveDirectory|CreateHardLink|CreateSymbolicLink)\w*|)"
        R"(SetFileInformationByHandle|SetFileAttributes|SetFileTime|SetEndOfFile|SHFileOperation|IFileOperation|SHCreateDirectory\w*|\bOpenFile\b|)"
        // POSIX / C, qualified or not (B4-03): an unqualified call is any name not preceded by '.', '->' or '::' (member
        // functions of the same name are not file calls); '::name' is matched separately
        R"(::open\s*\(|::openat|::unlink|::rename|::remove\s*\(|::mkdir|::rmdir|::truncate|::ftruncate|::utime|\butimensat|)"
        R"(::chmod|::fchmod|::chown|::symlink|::link\s*\(|::linkat|::creat\s*\(|)"
        R"((?:^|[^\w.>:])(?:open|open64|openat|openat64|remove|rename|renameat|renameat2|unlink|unlinkat|mkdir|mkdirat|rmdir|creat|creat64|symlink|symlinkat|link|linkat|)"
        R"(truncate|truncate64|ftruncate|ftruncate64|chmod|fchmod|fchmodat|lchmod|chown|fchown|lchown|fchownat|utime|utimes|futimes|lutimes|futimens|mknod|mknodat|mkfifo|mkfifoat)\s*\(|)"
        // MSVC CRT (B5-03: the spellings the C4996 deprecation warning recommends), narrow and wide
        R"(\b_w?(?:remove|rename|unlink|mkdir|rmdir|chmod|creat|open|sopen|sopen_s|utime|utime64|fsopen|fopen_s|freopen_s)\b|\b_wfopen_s\b|)"
        // JUCE
        R"(existsAsFile|loadFileAsString|createInputStream|FileInputStream|FileOutputStream|createOutputStream|appendText|replaceWithText|replaceWithData|)"
        R"(deleteFile|deleteRecursively|moveFileTo|moveToTrash|copyFileTo|copyDirectoryTo|createSymbolicLink|TemporaryFile|setLastModificationTime|setReadOnly|)"
        R"(appendData|replaceFileIn|setExecutePermission|setCreationTime|setLastAccessTime|uncompressTo|uncompressEntry|)"
        R"(MemoryMappedFile|PropertiesFile|FileLogger|downloadToFile|)"
        // a process could delete or write anything (B5-03)
        R"(\bsystem\s*\(|\b_?w?popen\s*\(|ShellExecute\w*|CreateProcess\w*|ChildProcess|\bexecv\w*|\bposix_spawn\w*|)"
        R"((?:\.|->)create\s*\(\)|createDirectory|createReaderFor|)"
        // SQLite (a file named in SQL is a file write too)
        R"(sqlite3_open)");
    return r;
}

// B5-03 / B6-03: the ratchet counts code, not comments. Comments are blanked before counting; string literals are kept
// (SQL such as VACUUM INTO / ATTACH lives in them). The state carries a /* comment, a raw string literal R"d(...)d" and
// a string continued with a trailing backslash across lines; digit separators (10'000) are not character literals.
struct StripState { bool inBlock = false; bool inLine = false; char quote = 0; std::string rawEnd; };
inline std::string stripComments (const std::string& line, StripState& st)
{
    auto isId = [] (char c) { return std::isalnum ((unsigned char) c) || c == '_'; };
    std::string out; out.reserve (line.size());
    if (st.inLine)
    {   // B7-03: a // comment whose previous line ended in a backslash continues here
        st.inLine = ! line.empty() && line.back() == '\\';
        return std::string (line.size(), ' ');
    }
    bool numTok = false;                                         // inside a token that began with a digit (pp-number)
    for (std::size_t i = 0; i < line.size(); ++i)
    {
        const char c = line[i], n = i + 1 < line.size() ? line[i + 1] : '\0';
        if (! st.rawEnd.empty())
        {   // inside a raw string: everything is kept up to its exact terminator
            if (line.compare (i, st.rawEnd.size(), st.rawEnd) == 0) { out += st.rawEnd; i += st.rawEnd.size() - 1; st.rawEnd.clear(); }
            else out += c;
            continue;
        }
        if (st.inBlock) { if (c == '*' && n == '/') { st.inBlock = false; ++i; } out += ' '; continue; }
        if (st.quote)
        {
            out += c;
            if (c == '\\' && n) { out += n; ++i; }
            else if (c == st.quote) st.quote = 0;
            continue;
        }
        if (c == 'R' && n == '"' && (i == 0 || ! isId (line[i - 1]) || line[i - 1] == '8' || line[i - 1] == 'u' || line[i - 1] == 'U' || line[i - 1] == 'L'))
        {   // raw string literal: R"delim( ... )delim"
            const auto open = line.find ('(', i + 2);
            if (open != std::string::npos && open - (i + 2) <= 16)
            {
                st.rawEnd = ")" + line.substr (i + 2, open - (i + 2)) + "\"";
                out += line.substr (i, open - i + 1); i = open; numTok = false; continue;
            }
        }
        if (c == '\'' && numTok && std::isxdigit ((unsigned char) n)) { out += c; continue; }   // digit separator
        if (c == '"' || c == '\'') { st.quote = c; out += c; numTok = false; continue; }
        if (c == '/' && n == '/') { st.inLine = line.back() == '\\'; break; }   // B7-03: a trailing backslash continues it
        if (c == '/' && n == '*') { st.inBlock = true; ++i; out += ' '; numTok = false; continue; }
        if (isId (c)) { if (i == 0 || ! (isId (line[i - 1]) || line[i - 1] == '\'' || line[i - 1] == '.')) numTok = std::isdigit ((unsigned char) c) != 0; }
        else if (c == '.') { if (std::isdigit ((unsigned char) n) && (i == 0 || ! isId (line[i - 1]))) numTok = true; }   // B7-03: .5'0
        else numTok = false;
        out += c;
    }
    // a string continues on the next line only after a trailing backslash; otherwise an unterminated quote ends here
    if (st.quote && ! (line.size() >= 1 && line.back() == '\\')) st.quote = 0;
    return out;
}
inline std::string stripComments (const std::string& line, bool& inBlock)
{   // single-line form (no raw string or continuation spans lines)
    StripState st; st.inBlock = inBlock;
    auto r = stripComments (line, st);
    inBlock = st.inBlock;
    return r;
}

// B5-03 / B6-03 / B7-03: SQL that names a file (VACUUM [schema] INTO <file>, ATTACH [DATABASE] <expr>), case-insensitive
// as SQL is. "re-attach offer(s)" in messages is text, not SQL.
inline const std::regex& sqlFilePattern()
{
    static const std::regex r (R"(\bvacuum\s+(?:\S+\s+)?into\b|\battach\s+(?:database\s+)?(?:['"?:@$\\(]|(?!offers?\b)[a-z_]+\s*\())", std::regex::ECMAScript | std::regex::icase);
    return r;
}

// B3-12: the number of file-system calls on one line (not whether the line has one)
inline int fileCallCount (const std::string& line)
{
    const auto& r = fileCallPattern(); const auto& q = sqlFilePattern();
    return (int) (std::distance (std::sregex_iterator (line.begin(), line.end(), r), std::sregex_iterator())
                 + std::distance (std::sregex_iterator (line.begin(), line.end(), q), std::sregex_iterator()));
}
}
