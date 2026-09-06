// rdtsc.hpp
//
// Cycle-accurate timing via RDTSCP (serializing, unlike plain RDTSC --
// it waits for prior instructions to retire before reading the counter,
// and prevents later instructions from starting early). Includes a
// calibration routine to convert cycles to nanoseconds, since the TSC
// frequency isn't the same as the CPU's dynamic clock speed and varies
// by machine.

#pragma once
#include <cstdint>
#include <chrono>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
inline uint64_t rdtsc() {
    unsigned aux;
    return __builtin_ia32_rdtscp(&aux);
}
#else
// Fallback for non-x86 targets: not cycle-accurate, but keeps the harness
// portable. Reports std::chrono nanoseconds directly instead of cycles.
inline uint64_t rdtsc() {
    return static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
}
#endif

// Measures TSC ticks per nanosecond by comparing an RDTSC delta against a
// wall-clock sleep of known duration. Run this once at the start of a
// benchmark; a longer calibration window reduces sleep-jitter error.
inline double calibrate_cycles_per_ns(int calibration_ms = 100) {
    uint64_t c0 = rdtsc();
    auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(calibration_ms));
    uint64_t c1 = rdtsc();
    auto t1 = std::chrono::steady_clock::now();

    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    double cycles = static_cast<double>(c1 - c0);
    return cycles / ns;   // cycles per nanosecond
}
