// Preflight: header-only inspection of WAV / RF64 / BW64 / AIFF / AIFC / FLAC (N01 §3). Runs ONLY inside a worker.
// Bounded: at most kMaxChunks chunks are walked and at most kMaxHeaderRead bytes are read; large chunks are skipped by
// offset, never read. Every field is range-checked before use.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace sld::worker
{
struct ByteSource
{
    virtual ~ByteSource() = default;
    virtual std::uint64_t size() const = 0;
    // reads up to n bytes at offset; returns bytes read (0 on error/EOF)
    virtual std::size_t readAt (std::uint64_t offset, void* buf, std::size_t n) = 0;
};

struct PreflightLimits
{
    int maxChannels = 64;
    double minRate = 1000.0, maxRate = 768000.0;
    std::uint64_t analysisDecodeBytes = 256ull << 20;   // decoded float, first 30 s, first 8 channels
    double analysisSeconds = 30.0;
    int analysisChannels = 8;
    std::uint64_t auditionDecodeBytes = 512ull << 20;  // above this audition streams
};

struct PreflightInfo
{
    std::string format;             // wav | rf64 | bw64 | aiff | aifc | flac | unknown
    std::string encoding;           // pcm_int | pcm_float | other
    int channels = 0, bits = 0;
    bool isFloat = false, bigEndian = false;
    double rate = 0;
    std::uint64_t frames = 0;       // declared (FLAC: 0 = unknown)
    std::uint64_t framesPresent = 0;// what the file can actually hold
    std::uint64_t dataOffset = 0, dataBytes = 0;
    std::uint32_t channelMask = 0; bool hasMask = false;
    bool truncated = false;
    bool supported = false;         // the sampler/core can decode it
    std::string reason;             // why not supported / rejected
    std::uint64_t analysisFrames = 0; bool analysisPartial = false;
    bool auditionStreams = false;
    std::uint64_t headerBytesRead = 0;
};

constexpr int kMaxChunks = 4096;
constexpr std::uint64_t kMaxHeaderRead = 1u << 20;

PreflightInfo preflight (ByteSource& src, const PreflightLimits& lim = {});
} // namespace sld::worker
