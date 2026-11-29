// Sampler Dudu – real-time thread checks (T-RT-1).
// The engine marks its audio-thread sections with ScopedRealtime. Test binaries (and debug plugin builds) override
// operator new/delete and pthread_mutex_lock to count any allocation or lock taken inside such a section.
#pragma once
#include <atomic>
#include <cstdint>

namespace sd::rt
{
inline thread_local int depth = 0;
inline std::atomic<std::int64_t> allocations { 0 }, frees { 0 }, locks { 0 };
inline bool inRealtime() noexcept { return depth > 0; }

struct ScopedRealtime
{
    ScopedRealtime() noexcept { ++depth; }
    ~ScopedRealtime() { --depth; }
    ScopedRealtime (const ScopedRealtime&) = delete;
    ScopedRealtime& operator= (const ScopedRealtime&) = delete;
};

// Lets a test deliberately do non-RT work on the audio thread (e.g. building fixtures) without counting it.
struct ScopedNonRealtime
{
    int saved;
    ScopedNonRealtime() noexcept : saved (depth) { depth = 0; }
    ~ScopedNonRealtime() { depth = saved; }
};
} // namespace sd::rt
