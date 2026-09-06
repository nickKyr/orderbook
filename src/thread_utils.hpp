// thread_utils.hpp
//
// Thread pinning via native_handle() / pthread_setaffinity_np. Linux-only;
// no portable standard API exists for this, which is exactly why
// std::thread exposes native_handle() at all.

#pragma once

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

inline bool pin_this_thread_to_core(int core_id) {
#if defined(__linux__)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
    (void)core_id;
    return false;
#endif
}
