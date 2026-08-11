#include "common/lf_queue.h"

#include <cstdint>
#include <numeric>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

namespace {

// ---------------------------------------------------------------------------
// SPSC - single-threaded semantics
// ---------------------------------------------------------------------------

TEST(SPSCQueue, CapacityRoundsUpToPowerOfTwo) {
    Common::SPSCQueue<int> q(100);
    EXPECT_EQ(q.capacity(), 128u);
}

TEST(SPSCQueue, PushPopRoundTrip) {
    Common::SPSCQueue<int> q(4);
    ASSERT_TRUE(q.tryPush(1));
    ASSERT_TRUE(q.tryPush(2));
    int v = 0;
    ASSERT_TRUE(q.tryPop(&v));
    EXPECT_EQ(v, 1);  // FIFO
    ASSERT_TRUE(q.tryPop(&v));
    EXPECT_EQ(v, 2);
    EXPECT_FALSE(q.tryPop(&v));  // Empty
}

TEST(SPSCQueue, FullRejectsPush) {
    Common::SPSCQueue<int> q(4);  // capacity exactly 4
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.tryPush(i));
    EXPECT_FALSE(q.tryPush(99));
    int v = 0;
    ASSERT_TRUE(q.tryPop(&v));
    EXPECT_TRUE(q.tryPush(99));  // One slot freed, push succeeds again.
}

TEST(SPSCQueue, WrapAroundManyLaps) {
    Common::SPSCQueue<std::uint64_t> q(8);
    std::uint64_t next_expected = 0;
    std::uint64_t next_to_push = 0;
    // 10k operations through an 8-slot ring exercises index wrap thoroughly.
    for (int lap = 0; lap < 10000; ++lap) {
        while (q.tryPush(next_to_push)) ++next_to_push;
        std::uint64_t v = 0;
        while (q.tryPop(&v)) {
            ASSERT_EQ(v, next_expected);
            ++next_expected;
        }
    }
    EXPECT_EQ(next_expected, next_to_push);
}

// ---------------------------------------------------------------------------
// SPSC - two-threaded stress
// ---------------------------------------------------------------------------

TEST(SPSCQueue, TwoThreadStressPreservesOrderAndCount) {
    constexpr std::uint64_t kCount = 2'000'000;
    Common::SPSCQueue<std::uint64_t> q(1024);

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!q.tryPush(i)) {}  // Spin on full.
        }
    });

    std::uint64_t expected = 0;
    std::uint64_t sum = 0;
    while (expected < kCount) {
        std::uint64_t v = 0;
        if (q.tryPop(&v)) {
            ASSERT_EQ(v, expected) << "SPSC order violated";
            sum += v;
            ++expected;
        }
    }
    producer.join();
    EXPECT_EQ(sum, kCount * (kCount - 1) / 2);
}

// ---------------------------------------------------------------------------
// MPSC - single-threaded semantics
// ---------------------------------------------------------------------------

TEST(MPSCQueue, PushPopRoundTrip) {
    Common::MPSCQueue<int> q(4);
    ASSERT_TRUE(q.tryPush(10));
    ASSERT_TRUE(q.tryPush(20));
    int v = 0;
    ASSERT_TRUE(q.tryPop(&v));
    EXPECT_EQ(v, 10);
    ASSERT_TRUE(q.tryPop(&v));
    EXPECT_EQ(v, 20);
    EXPECT_FALSE(q.tryPop(&v));
}

TEST(MPSCQueue, FullRejectsPushAndRecovers) {
    Common::MPSCQueue<int> q(4);
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.tryPush(i));
    EXPECT_FALSE(q.tryPush(99));
    int v = 0;
    ASSERT_TRUE(q.tryPop(&v));
    EXPECT_EQ(v, 0);
    EXPECT_TRUE(q.tryPush(99));
    // Drain fully; last element must be the recovered push.
    std::vector<int> rest;
    while (q.tryPop(&v)) rest.push_back(v);
    ASSERT_EQ(rest.size(), 4u);
    EXPECT_EQ(rest.back(), 99);
}

TEST(MPSCQueue, WrapAroundManyLaps) {
    Common::MPSCQueue<std::uint64_t> q(8);
    std::uint64_t pushed = 0;
    std::uint64_t popped = 0;
    for (int lap = 0; lap < 10000; ++lap) {
        while (q.tryPush(pushed)) ++pushed;
        std::uint64_t v = 0;
        while (q.tryPop(&v)) {
            ASSERT_EQ(v, popped);
            ++popped;
        }
    }
    EXPECT_EQ(pushed, popped);
}

// ---------------------------------------------------------------------------
// MPSC - multi-producer stress
// ---------------------------------------------------------------------------

TEST(MPSCQueue, FourProducersEveryMessageArrivesExactlyOnce) {
    constexpr std::uint64_t kPerProducer = 500'000;
    constexpr unsigned kProducers = 4;
    Common::MPSCQueue<std::uint64_t> q(4096);

    // Message encodes (producer, sequence) so the consumer can check
    // per-producer FIFO order as well as exactly-once delivery.
    std::vector<std::thread> producers;
    for (unsigned p = 0; p < kProducers; ++p) {
        producers.emplace_back([&q, p] {
            for (std::uint64_t i = 0; i < kPerProducer; ++i) {
                const std::uint64_t msg = (static_cast<std::uint64_t>(p) << 32) | i;
                while (!q.tryPush(msg)) {}
            }
        });
    }

    std::vector<std::uint64_t> next_seq(kProducers, 0);
    std::uint64_t received = 0;
    while (received < kPerProducer * kProducers) {
        std::uint64_t msg = 0;
        if (!q.tryPop(&msg)) continue;
        const auto p = static_cast<unsigned>(msg >> 32);
        const std::uint64_t seq = msg & 0xffffffffu;
        ASSERT_LT(p, kProducers);
        ASSERT_EQ(seq, next_seq[p]) << "per-producer FIFO order violated";
        ++next_seq[p];
        ++received;
    }
    for (auto& t : producers) t.join();
    for (unsigned p = 0; p < kProducers; ++p) EXPECT_EQ(next_seq[p], kPerProducer);
}

}  // namespace
