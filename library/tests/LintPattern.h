// L0c code rule (design D2 4.6, B1-14; widened after reviews B2-14, B3-12 and B4-03): every direct file-system call in the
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
        R"(std::filesystem\b|fsys::|std::ifstream|std::ofstream|std::fstream|\bfopen|\bfreopen|_wfopen|_wopen\b|\bmkstemp|\bmkdtemp|\btmpfile\s*\(|)"
        R"(\bremove_all\s*\(|\bcreate_directories\s*\(|\bcreate_directory\s*\(|\bcopy_file\s*\(|\bresize_file\s*\(|\bpermissions\s*\(|\bcreate_symlink|\bcreate_directory_symlink|)"
        R"(\bcreate_hard_link|\blast_write_time\s*\(|\bcopy_symlink|\w+::copy\s*\(|)"
        // Win32
        R"(\bCreateFile\w*|\bWriteFile\w*|\b(?:DeleteFile|MoveFile|CopyFile|ReplaceFile|CreateDirectory|RemoveDirectory|CreateHardLink|CreateSymbolicLink)\w*|)"
        R"(SetFileInformationByHandle|SetFileAttributes|SetFileTime|SetEndOfFile|SHFileOperation|IFileOperation|)"
        // POSIX / C, qualified or not (B4-03): an unqualified call is any name not preceded by '.', '->' or '::' (member
        // functions of the same name are not file calls); '::name' is matched separately
        R"(::open\s*\(|::openat|::unlink|::rename|::remove\s*\(|::mkdir|::rmdir|::truncate|::ftruncate|::utime|\butimensat|)"
        R"(::chmod|::fchmod|::chown|::symlink|::link\s*\(|::linkat|::creat\s*\(|)"
        R"((?:^|[^\w.>:])(?:open|openat|remove|rename|renameat|unlink|unlinkat|mkdir|rmdir|creat|symlink|link|truncate|ftruncate|chmod|chown|utime|mkfifo)\s*\(|)"
        R"(\b_w(?:remove|rename|unlink|mkdir|rmdir|chmod|creat|sopen)\b|)"
        // JUCE
        R"(existsAsFile|loadFileAsString|createInputStream|FileInputStream|FileOutputStream|createOutputStream|appendText|replaceWithText|replaceWithData|)"
        R"(deleteFile|deleteRecursively|moveFileTo|moveToTrash|copyFileTo|copyDirectoryTo|createSymbolicLink|TemporaryFile|setLastModificationTime|setReadOnly|)"
        R"(appendData|replaceFileIn|setExecutePermission|setCreationTime|setLastAccessTime|uncompressTo|uncompressEntry|)"
        R"((?:\.|->)create\s*\(\)|createDirectory|createReaderFor|)"
        // SQLite (a file named in SQL is a file write too)
        R"(sqlite3_open|VACUUM\s+INTO|\bATTACH\b)");
    return r;
}

// B3-12: the number of file-system calls on one line (not whether the line has one)
inline int fileCallCount (const std::string& line)
{
    const auto& r = fileCallPattern();
    return (int) std::distance (std::sregex_iterator (line.begin(), line.end(), r), std::sregex_iterator());
}
}
