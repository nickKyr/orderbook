// spsc_queue.hpp
//
// Single-producer/single-consumer lock-free ring buffer. Power-of-two
// capacity (mask instead of modulo), head/tail padded to separate cache
// lines (each is written by exactly one thread -- see README on false
// sharing), acquire/release pairing publishes each slot write across
// threads without a mutex or condition variable.

#pragma once
#include <atomic>
#include <array>
#include <cstddef>

// Hardcoded rather than std::hardware_destructive_interference_size: GCC
// warns that constant can vary by -mtune/-mcpu and change struct layout
// across translation units (an ABI hazard), which is exactly the
// trade-off discussed in the README -- 64 is correct for x86-64 and ARM
// Cortex-A/Apple Silicon; POWER uses 128.
inline constexpr size_t kCacheLine = 64;

template <class T, size_t N>
class SpscQueue { // FIFO
    static_assert((N & (N - 1)) == 0, "N must be a power of two");

    std::array<T, N> buf_;
    alignas(kCacheLine) std::atomic<size_t> head_{0};   // consumer-owned; index of the consumer
    alignas(kCacheLine) std::atomic<size_t> tail_{0};   // producer-owned; index of the producer

public:
    [[nodiscard]] bool push(const T& v) {
        size_t t = tail_.load(std::memory_order_relaxed);
        if (t - head_.load(std::memory_order_acquire) == N) return false;   // full
        buf_[t & (N - 1)] = v;
        tail_.store(t + 1, std::memory_order_release);                       // publish the slot write
        return true;
    }
    [[nodiscard]] bool pop(T& out) {
        size_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_.load(std::memory_order_acquire)) return false;        // empty
        out = buf_[h & (N - 1)];
        head_.store(h + 1, std::memory_order_release);
        return true;
    }
};
