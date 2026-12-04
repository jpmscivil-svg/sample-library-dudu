// L0c code rule (design D2 4.6, B1-14; widened after reviews B2-14 and B3-12): every direct file-system call in the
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
        R"(\bcreate_hard_link|\blast_write_time\s*\(|)"
        // Win32
        R"(CreateFileW|CreateFileA|\bWriteFile\b|MoveFileEx|MoveFileW|DeleteFileW|ReplaceFileW|CopyFileW|CopyFileExW|CreateDirectoryW|RemoveDirectoryW|)"
        R"(SetFileInformationByHandle|CreateHardLinkW|CreateSymbolicLinkW|SetFileAttributes|SetFileTime|SetEndOfFile|)"
        // POSIX / C
        R"(::open\s*\(|::openat|::unlink|\bunlink\s*\(|::rename|\brename\s*\(|::remove\s*\(|::mkdir|::rmdir|::truncate|::ftruncate|::utime|\butimensat|)"
        R"(::chmod|::fchmod|::chown|::symlink|::link\s*\(|::linkat|::creat\s*\(|)"
        // JUCE
        R"(existsAsFile|loadFileAsString|createInputStream|FileInputStream|FileOutputStream|createOutputStream|appendText|replaceWithText|replaceWithData|)"
        R"(deleteFile|deleteRecursively|moveFileTo|moveToTrash|copyFileTo|copyDirectoryTo|createSymbolicLink|TemporaryFile|setLastModificationTime|setReadOnly|)"
        R"(\.create\s*\(\)|createDirectory|createReaderFor|)"
        // SQLite
        R"(sqlite3_open)");
    return r;
}

// B3-12: the number of file-system calls on one line (not whether the line has one)
inline int fileCallCount (const std::string& line)
{
    const auto& r = fileCallPattern();
    return (int) std::distance (std::sregex_iterator (line.begin(), line.end(), r), std::sregex_iterator());
}
}
