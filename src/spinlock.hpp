// spinlock.hpp
//
// A test-and-test-and-set (TTAS) spinlock. Appropriate only for very short
// critical sections (tens to low hundreds of ns) protected between threads
// that are pinned to dedicated cores -- see README.md for the full
// discussion of when a spinlock is and isn't the right tool.

#pragma once
#include <atomic>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define OB_CPU_PAUSE() _mm_pause()
#else
#define OB_CPU_PAUSE() std::this_thread::yield()
#endif

class Spinlock {
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
public:
    void lock() {
        // Outer loop: the only place a real (expensive) RMW write happens.
        while (flag_.test_and_set(std::memory_order_acquire)) {
            // Inner loop: spin on a cheap, shared-friendly READ. Multiple
            // spinning threads can hold this cache line in MESI Shared
            // state with zero coherence traffic while nothing changes.
            while (flag_.test(std::memory_order_relaxed))
                OB_CPU_PAUSE();
        }
    }
    void unlock() { flag_.clear(std::memory_order_release); }
};
