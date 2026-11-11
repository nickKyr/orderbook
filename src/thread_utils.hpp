// thread_utils.hpp
//
// Thread pinning via pthread_setaffinity_np on the calling thread.
// Linux-only: there is no portable standard API for this.

#pragma once

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

inline bool pin_this_thread_to_core(int core_id) {
#if defined(__linux__)
    if (core_id < 0 || core_id >= CPU_SETSIZE) return false;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
    (void)core_id;
    return false;
#endif
}
