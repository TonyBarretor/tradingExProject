#include "common/mem_pool.h"

#include <cstdint>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

#include "gtest/gtest.h"

namespace {

struct Payload {
    int a = 0;
    double b = 0.0;
    Payload() = default;
    Payload(int a_in, double b_in) : a(a_in), b(b_in) {}
};

TEST(MemPool, AllocateConstructsWithForwardedArgs) {
    Common::MemPool<Payload> pool(4);
    Payload* p = pool.allocate(7, 2.5);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->a, 7);
    EXPECT_DOUBLE_EQ(p->b, 2.5);
    EXPECT_EQ(pool.used(), 1u);
    pool.deallocate(p);
    EXPECT_EQ(pool.used(), 0u);
}

TEST(MemPool, ReturnsNullptrWhenExhausted) {
    Common::MemPool<int> pool(2);
    int* a = pool.allocate(1);
    int* b = pool.allocate(2);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_TRUE(pool.full());
    EXPECT_EQ(pool.allocate(3), nullptr);  // Exhausted: reject, don't crash.
    pool.deallocate(a);
    int* c = pool.allocate(4);  // Freed capacity is reusable.
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(*c, 4);
    pool.deallocate(b);
    pool.deallocate(c);
}

TEST(MemPool, AllPointersDistinctAndInsideOneSlab) {
    constexpr std::size_t kN = 128;
    Common::MemPool<std::uint64_t> pool(kN);
    std::set<std::uint64_t*> seen;
    for (std::size_t i = 0; i < kN; ++i) {
        std::uint64_t* p = pool.allocate(i);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(seen.insert(p).second) << "pool handed out the same slot twice";
    }
    // Contiguity: max - min spans exactly the slab.
    auto* lo = *seen.begin();
    auto* hi = *seen.rbegin();
    EXPECT_EQ(static_cast<std::size_t>(hi - lo), kN - 1);
    for (auto* p : seen) pool.deallocate(p);
}

TEST(MemPool, LifoReuseKeepsHotSlotFirst) {
    Common::MemPool<int> pool(8);
    int* a = pool.allocate(1);
    int* b = pool.allocate(2);
    pool.deallocate(b);
    // The most recently freed (cache-warm) slot is handed out next.
    EXPECT_EQ(pool.allocate(3), b);
    pool.deallocate(a);
}

TEST(MemPool, DestructorRunsOnDeallocate) {
    static int destroyed = 0;
    struct Probe {
        ~Probe() { ++destroyed; }
    };
    destroyed = 0;
    Common::MemPool<Probe> pool(2);
    Probe* p = pool.allocate();
    ASSERT_NE(p, nullptr);
    pool.deallocate(p);
    EXPECT_EQ(destroyed, 1);
}

TEST(MemPool, PoolDestructorCleansUpLeaks) {
    static int destroyed = 0;
    struct Probe {
        ~Probe() { ++destroyed; }
    };
    destroyed = 0;
    {
        Common::MemPool<Probe> pool(4);
        (void)pool.allocate();
        (void)pool.allocate();  // Never deallocated - pool must destroy them.
    }
    EXPECT_EQ(destroyed, 2);
}

TEST(MemPool, RandomizedAllocFreeAgainstReferenceModel) {
    constexpr std::size_t kCap = 64;
    Common::MemPool<std::uint32_t> pool(kCap);
    std::unordered_map<std::uint32_t*, std::uint32_t> live;  // ptr -> expected value
    std::mt19937 rng(42);
    for (int step = 0; step < 20000; ++step) {
        const bool do_alloc = live.empty() || (live.size() < kCap && (rng() & 1) != 0);
        if (do_alloc) {
            const std::uint32_t v = rng();
            std::uint32_t* p = pool.allocate(v);
            ASSERT_NE(p, nullptr);
            ASSERT_EQ(live.count(p), 0u);
            live[p] = v;
        } else {
            auto it = live.begin();
            std::advance(it, static_cast<long>(rng() % live.size()));
            ASSERT_EQ(*it->first, it->second) << "slot content corrupted";
            pool.deallocate(it->first);
            live.erase(it);
        }
        ASSERT_EQ(pool.used(), live.size());
    }
    // Every survivor still holds its value (no cross-slot stomping).
    for (auto& [p, v] : live) {
        EXPECT_EQ(*p, v);
        pool.deallocate(p);
    }
}

}  // namespace
