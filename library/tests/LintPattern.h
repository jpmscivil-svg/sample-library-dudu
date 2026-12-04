// L0c code rule (design D2 4.6, B1-14; widened after reviews B2-14, B3-12, B4-03 and B5-03): every direct file-system call in the
// product sources - reads, writes, renames, deletes, links, attribute changes, any std::filesystem use (aliases too) -
// so that the ratchet in test_l0c_lint.cpp sees each one. Calls are COUNTED (several on one line count several times)
// and the pattern tolerates any whitespace before '('. Shared by the ratchet and by the review tests that attack it.
#pragma once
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
        R"(sqlite3_open|[Vv][Aa][Cc][Uu][Uu][Mm]\s+[Ii][Nn][Tt][Oo]|\b[Aa][Tt][Tt][Aa][Cc][Hh]\s+(?:[Dd][Aa][Tt][Aa][Bb][Aa][Ss][Ee]\s+)?['"?:@$\\(])");
    return r;
}

// B5-03: the ratchet counts code, not comments: comments are blanked before counting (string literals are kept, since
// SQL such as VACUUM INTO / ATTACH lives in them). `inBlock` carries a /* comment across lines.
inline std::string stripComments (const std::string& line, bool& inBlock)
{
    std::string out; out.reserve (line.size());
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i)
    {
        const char c = line[i], n = i + 1 < line.size() ? line[i + 1] : '\0';
        if (inBlock) { if (c == '*' && n == '/') { inBlock = false; ++i; } out += ' '; continue; }
        if (quote) { out += c; if (c == '\\' && n) { out += n; ++i; } else if (c == quote) quote = 0; continue; }
        if (c == '"' || c == '\'') { quote = c; out += c; continue; }
        if (c == '/' && n == '/') break;
        if (c == '/' && n == '*') { inBlock = true; ++i; out += ' '; continue; }
        out += c;
    }
    return out;
}

// B3-12: the number of file-system calls on one line (not whether the line has one)
inline int fileCallCount (const std::string& line)
{
    const auto& r = fileCallPattern();
    return (int) std::distance (std::sregex_iterator (line.begin(), line.end(), r), std::sregex_iterator());
}
}
