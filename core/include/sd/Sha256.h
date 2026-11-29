// Sampler Dudu – incremental SHA-256 (FIPS 180-4). Used for file hashes and the DUDU-PCM-2 audio fingerprint.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace sd
{
class Sha256
{
public:
    Sha256() { reset(); }
    void reset();
    void update (const void* data, size_t len);
    std::array<uint8_t, 32> finish();
    std::string finishHex();
    static std::string toHex (const std::array<uint8_t, 32>& d);

private:
    void block (const uint8_t* p);
    uint32_t h[8] {};
    uint8_t buf[64] {};
    size_t bufLen = 0;
    uint64_t total = 0;
};
} // namespace sd
