// L0c code rule (design D2 4.6, B1-14; widened after review B2-14): every direct file-system call in the product
// sources - reads, writes, renames, deletes, attribute changes, any std::filesystem call - so that the ratchet in
// test_l0c_lint.cpp sees each one. Shared by the ratchet and by the review test that attacks it.
#pragma once
#include <regex>

namespace sldt
{
inline const std::regex& fileCallPattern()
{
    static const std::regex r (
        R"(std::filesystem::|fsys::|std::ifstream|std::ofstream|std::fstream|\bfopen|\bfreopen|CreateFileW|CreateFileA|MoveFileEx|MoveFileW|DeleteFileW|ReplaceFileW|SetFileAttributes|SetFileTime|)"
        R"(::open \(|::openat|::unlink|\bunlink \(|::rename|std::rename|\brename \(|::mkdir|::rmdir|::truncate|::utime|\butimensat|::chmod|)"
        R"(existsAsFile|loadFileAsString|createInputStream|FileInputStream|FileOutputStream|createOutputStream|appendText|replaceWithText|replaceWithData|)"
        R"(deleteFile|deleteRecursively|moveFileTo|copyFileTo|setLastModificationTime|\.create \(\)|\.create\(\)|createDirectory|createReaderFor|sqlite3_open)");
    return r;
}
}
