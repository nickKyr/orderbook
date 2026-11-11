// Multi-threaded tests for the SPSC queue and the spinlock.
// Most useful under ThreadSanitizer: -DOB_SANITIZE=thread

#include "spsc_queue.hpp"
#include "spinlock.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

TEST(SpscQueue, FullAndEmpty) {
    SpscQueue<int, 4> q;
    int v = 0;
    EXPECT_FALSE(q.pop(v));                                  // empty
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.push(i));
    EXPECT_FALSE(q.push(99));                                // full
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(q.pop(v));
        EXPECT_EQ(v, i);                                     // first in, first out
    }
    EXPECT_FALSE(q.pop(v));
}

TEST(SpscQueue, IndicesWrapAround) {
    SpscQueue<int, 4> q;
    int v = 0;
    for (int i = 0; i < 1000; ++i) {                         // far more than the capacity
        ASSERT_TRUE(q.push(i));
        ASSERT_TRUE(q.pop(v));
        ASSERT_EQ(v, i);
    }
}

TEST(SpscQueue, TwoThreadsPreserveOrder) {
    constexpr uint64_t kCount = 1'000'000;
    auto q = std::make_unique<SpscQueue<uint64_t, 1024>>();
    std::thread producer([&] {
        for (uint64_t i = 0; i < kCount; ++i)
            while (!q->push(i)) OB_CPU_PAUSE();              // full: wait for the consumer
    });
    uint64_t expected = 0, v = 0;
    while (expected < kCount) {
        if (q->pop(v)) {
            ASSERT_EQ(v, expected);                          // nothing lost, duplicated or reordered
            ++expected;
        } else {
            OB_CPU_PAUSE();
        }
    }
    producer.join();
    EXPECT_FALSE(q->pop(v));
}

TEST(Spinlock, MutualExclusion) {
    constexpr int kThreads = 4, kIters = 100'000;
    Spinlock lock;
    uint64_t counter = 0;                                    // deliberately not atomic
    std::thread threads[kThreads];
    for (auto& t : threads)
        t = std::thread([&] {
            for (int i = 0; i < kIters; ++i) {
                std::lock_guard<Spinlock> guard(lock);
                ++counter;
            }
        });
    for (auto& t : threads) t.join();
    EXPECT_EQ(counter, uint64_t{kThreads} * kIters);         // no lost updates
}

TEST(Spinlock, TryLock) {
    Spinlock lock;
    EXPECT_TRUE(lock.try_lock());
    EXPECT_FALSE(lock.try_lock());                           // already held
    lock.unlock();
    EXPECT_TRUE(lock.try_lock());
    lock.unlock();
}