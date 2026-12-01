// Worker IPC: length-prefixed JSON frames over the two anonymous pipes (4-byte little-endian length, then UTF-8 JSON).
// A frame larger than kMaxFrame is a protocol violation: the host kills the worker.
#pragma once
#include <cstddef>
#include <string>

namespace sld::worker
{
constexpr std::size_t kMaxFrame = 16u << 20;

#ifdef _WIN32
using PipeHandle = void*;
#else
using PipeHandle = int;
#endif

enum class ReadStatus { Ok, Eof, TooLarge, IoError };
bool writeFrame (PipeHandle h, const std::string& payload);
ReadStatus readFrame (PipeHandle h, std::string& out);
} // namespace sld::worker
