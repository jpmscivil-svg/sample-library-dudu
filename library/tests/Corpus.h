// L0b WP6: deterministic test corpora. Everything is generated into a disposable folder; nothing is downloaded or read
// from a real library.
//  - synthetic(): up to 100 k small, valid audio files (WAV 8/16/24/32-int and 32-float, AIFF 16/24, big-endian), in a
//    nested tree with byte copies, renamed copies, cross-container copies (same samples, WAV <-> AIFF) and near
//    neighbours that must never be exact duplicates. Deterministic: the same Spec gives byte-identical files and the
//    same manifest digest on every platform.
//  - hostile(): the T-DEC-3 end-to-end corpus - truncated, lying and looping headers, decode bombs, huge channel counts,
//    invalid rates, non-finite samples, unsupported encodings, random and mutated bytes, empty and tiny files, long and
//    non-ASCII names, deep nesting. Each entry carries the outcome class it must end in.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sldc
{
struct Spec
{
    std::uint64_t seed = 20261202;
    int files = 1000;              // audio files written (the manifest also lists the few non-audio files)
    int fanout = 8;                // subfolders per folder
    int perDir = 40;               // files per leaf folder before a new folder is opened
    int depth = 3;                 // folder depth
    int minFrames = 256, maxFrames = 2048;
    double byteCopies = 0.05, renamedCopies = 0.03, crossContainer = 0.03, nearNeighbours = 0.04;
    bool nonAsciiNames = true;
};

struct Entry
{
    std::string rel;               // '/'-separated, UTF-8
    std::uint64_t size = 0;
    std::string sha256;            // of the file bytes
    std::string audioKey;          // equal for files whose decoded audio is identical (same rate, channels, samples); empty for non-audio
    std::string kind;              // "original" | "byte_copy" | "renamed_copy" | "cross_container" | "near_neighbour" | "other"
};

struct Manifest
{
    std::vector<Entry> entries;
    std::uint64_t totalBytes = 0;
    std::string digest() const;    // SHA-256 over (rel, size, sha256, audioKey, kind), sorted by rel
    std::string toJson() const;
};

// Writes the corpus beneath root (which must exist and be empty). Returns false with a reason on any I/O failure.
bool synthetic (const std::string& root, const Spec& spec, Manifest& out, std::string& error);

struct Hostile
{
    std::string rel;
    std::string expect;            // "identified" | "rejected" (unsupported/failed/quarantined) | "ignored" (extension) | "skipped_name" (not UTF-8) | "any"
    std::string what;
};
bool hostile (const std::string& root, std::vector<Hostile>& out, std::string& error, int mutated = 200);
} // namespace sldc
