// Incremental MD5 (RFC 1321) – only used to verify a FLAC file's STREAMINFO audio signature (truncation/damage, GPT-M0-10).
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace sd
{
class Md5
{
public:
    Md5() { reset(); }
    void reset();
    void update (const void* data, size_t len);
    std::array<uint8_t, 16> finish();
private:
    void block (const uint8_t* p);
    uint32_t s[4]; uint64_t bits; uint8_t buf[64]; size_t used;
};
} // namespace sd
