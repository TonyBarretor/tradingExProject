#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

/// Lock-free bounded queues used to move messages between exchange threads.
///
/// Two flavors:
///   * SPSCQueue - single producer / single consumer ring buffer. Used for
///     every per-client stream (order responses, market data). Wait-free:
///     each side does a constant number of steps with no CAS loop.
///   * MPSCQueue - multi producer / single consumer (Vyukov bounded queue).
///     Used for the one order-entry queue that all client threads write into
///     and only the matching engine drains.
///
/// Why not a mutex? A lock on the hot path costs a syscall in the contended
/// case, invites priority inversion, and serializes producer and consumer even
/// when they touch different ends of the buffer. With atomics the producer and
/// consumer only synchronize through two indices, using acquire/release
/// ordering: the release store of an index "publishes" the slot writes that
/// happened before it, and the matching acquire load on the other side is
/// guaranteed to see them.
namespace Common {

/// Sizing note: 64 bytes is the cache-line size on x86-64; Apple Silicon lines
/// are 128 bytes, so on M-series padding to 64 only partially separates the
/// indices (still correct - padding is purely a performance measure). We use a
/// constant instead of std::hardware_destructive_interference_size because that
/// value can differ between the compilers/flags that build different TUs of
/// one binary (GCC even warns about exactly this), and we deliberately pad
/// with explicit bytes instead of alignas(kCacheLineBytes) on the members:
/// over-aligning the whole queue type would force the over-aligned operator
/// new on every heap allocation that contains a queue, for no benefit.
inline constexpr std::size_t kCacheLineBytes = 64;

namespace detail {
/// Round up to the next power of two so "index % capacity" can be the much
/// cheaper "index & mask" (a modulo is an integer divide - tens of cycles).
[[nodiscard]] inline constexpr std::size_t nextPow2(std::size_t v) noexcept {
    std::size_t p = 1;
    while (p < v) p <<= 1;
    return p;
}
}  // namespace detail

/// Single-producer / single-consumer lock-free ring buffer.
///
/// The producer owns write_index_, the consumer owns read_index_; each side
/// only ever *writes* its own index and *reads* the other's. Indices increase
/// forever (they are "virtual" positions); the slot is index & mask_. Since
/// both are unsigned, `write - read` is the element count even after wrap.
///
/// False sharing: the two indices are logically independent, but if they sat
/// on the same cache line every consumer update would invalidate the line the
/// producer is about to touch and vice versa - the line ping-pongs between
/// cores on every operation and the "lock-free" queue quietly runs slower
/// than a mutex. The pad_ members below force each index onto its own line.
template <typename T>
class SPSCQueue {
    static_assert(std::is_trivially_copyable_v<T>,
                  "SPSCQueue moves raw bytes between threads; T must be trivially copyable");

   public:
    explicit SPSCQueue(std::size_t min_capacity)
        : slots_(detail::nextPow2(min_capacity)), mask_(slots_.size() - 1) {}

    SPSCQueue(const SPSCQueue&) = delete;
    SPSCQueue& operator=(const SPSCQueue&) = delete;

    /// Producer side. Returns false when the queue is full (caller decides:
    /// spin, drop, or count - the market data publisher counts drops).
    [[nodiscard]] bool tryPush(const T& value) noexcept {
        const std::size_t w = write_index_.load(std::memory_order_relaxed);
        // Full when the producer is a whole capacity ahead of the consumer.
        if (w - read_index_.load(std::memory_order_acquire) >= slots_.size()) return false;
        slots_[w & mask_] = value;
        // Release: publishes the slot write above to the consumer's acquire.
        write_index_.store(w + 1, std::memory_order_release);
        return true;
    }

    /// Consumer side. Returns false when the queue is empty.
    [[nodiscard]] bool tryPop(T* out) noexcept {
        const std::size_t r = read_index_.load(std::memory_order_relaxed);
        if (write_index_.load(std::memory_order_acquire) == r) return false;
        *out = slots_[r & mask_];
        // Release: hands the slot back to the producer.
        read_index_.store(r + 1, std::memory_order_release);
        return true;
    }

    /// Approximate (racy) size - fine for stats/monitoring, not for logic.
    [[nodiscard]] std::size_t sizeApprox() const noexcept {
        return write_index_.load(std::memory_order_relaxed) -
               read_index_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

   private:
    std::vector<T> slots_;
    std::size_t mask_;

    [[maybe_unused]] char pad0_[kCacheLineBytes]{};  ///< Keep write_index_ off the line holding slots_/mask_.
    std::atomic<std::size_t> write_index_{0};        ///< Written by producer only.
    [[maybe_unused]] char pad1_[kCacheLineBytes - sizeof(std::atomic<std::size_t>)]{};
    std::atomic<std::size_t> read_index_{0};         ///< Written by consumer only.
    [[maybe_unused]] char pad2_[kCacheLineBytes - sizeof(std::atomic<std::size_t>)]{};
};

/// Multi-producer / single-consumer bounded queue (Dmitry Vyukov's design,
/// restricted to one consumer).
///
/// Every cell carries its own sequence number, which encodes whose turn the
/// cell is:
///   seq == pos          -> cell is free, a producer may claim position pos
///   seq == pos + 1      -> cell holds the element for position pos (consumer's turn)
///   seq == pos + N      -> cell has been consumed and recycled for the next lap
///
/// A producer claims a position with one CAS on enqueue_pos_, writes the data,
/// then *releases* it by bumping the cell's seq - so a slow producer never
/// blocks the queue's correctness, and the consumer simply waits until the
/// cell it is looking at is published. The consumer is single-threaded, so
/// dequeue_pos_ needs no atomicity at all.
template <typename T>
class MPSCQueue {
    static_assert(std::is_trivially_copyable_v<T>,
                  "MPSCQueue moves raw bytes between threads; T must be trivially copyable");

   public:
    explicit MPSCQueue(std::size_t min_capacity)
        : cells_(detail::nextPow2(min_capacity)), mask_(cells_.size() - 1) {
        for (std::size_t i = 0; i < cells_.size(); ++i) {
            cells_[i].seq.store(i, std::memory_order_relaxed);
        }
    }

    MPSCQueue(const MPSCQueue&) = delete;
    MPSCQueue& operator=(const MPSCQueue&) = delete;

    /// Any thread may call. Returns false when full.
    [[nodiscard]] bool tryPush(const T& value) noexcept {
        std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells_[pos & mask_];
            const std::size_t seq = cell.seq.load(std::memory_order_acquire);
            const auto dif = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
            if (dif == 0) {
                // Cell is free for exactly this position: try to claim it.
                if (enqueue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    cell.data = value;
                    cell.seq.store(pos + 1, std::memory_order_release);  // Publish.
                    return true;
                }
                // CAS failed: pos was refreshed with the current value; retry.
            } else if (dif < 0) {
                return false;  // Cell still holds an unconsumed element from a full lap ago.
            } else {
                pos = enqueue_pos_.load(std::memory_order_relaxed);  // Someone claimed it; reload.
            }
        }
    }

    /// Single consumer only.
    [[nodiscard]] bool tryPop(T* out) noexcept {
        Cell& cell = cells_[dequeue_pos_ & mask_];
        const std::size_t seq = cell.seq.load(std::memory_order_acquire);
        const auto dif =
            static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(dequeue_pos_ + 1);
        if (dif < 0) return false;  // Not yet published.
        *out = cell.data;
        // Recycle the cell for the next lap around the ring.
        cell.seq.store(dequeue_pos_ + cells_.size(), std::memory_order_release);
        ++dequeue_pos_;
        return true;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return cells_.size(); }

   private:
    struct Cell {
        std::atomic<std::size_t> seq{0};
        T data{};
    };

    std::vector<Cell> cells_;
    std::size_t mask_;

    [[maybe_unused]] char pad0_[kCacheLineBytes]{};
    std::atomic<std::size_t> enqueue_pos_{0};  ///< Shared by all producers (CAS).
    [[maybe_unused]] char pad1_[kCacheLineBytes - sizeof(std::atomic<std::size_t>)]{};
    std::size_t dequeue_pos_{0};               ///< Consumer-private; no atomicity needed.
    [[maybe_unused]] char pad2_[kCacheLineBytes - sizeof(std::size_t)]{};
};

}  // namespace Common
