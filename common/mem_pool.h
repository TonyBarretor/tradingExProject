#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>
#include <numeric>
#include <utility>
#include <vector>

namespace Common {

/// Fixed-capacity object pool: pre-allocates storage for `capacity` objects of
/// type T at construction, then serves allocate()/deallocate() with no heap
/// activity at runtime.
///
/// Why an exchange wants this on the hot path:
///   * `new`/`delete` route through the general-purpose allocator - hundreds of
///     cycles, lock contention, and unpredictable tail latency.
///   * A pool is a pointer-bump plus a free-list pop: O(1), branch-predictable,
///     and jitter-free.
///   * All objects live in one contiguous block, so hot orders stay packed
///     together and prefetch well (cache locality), instead of being scattered
///     across the heap by many separate allocations.
///
/// Design ("two vectors"): a contiguous slab of raw slots plus a stack of free
/// slot indices. allocate() pops an index and placement-news the object into
/// that slot; deallocate() runs the destructor and pushes the index back. Both
/// operations are O(1). The free-list is LIFO so a just-freed (still
/// cache-warm) slot is the next one handed out.
///
/// Not thread-safe by design: in this exchange every pool is owned by exactly
/// one thread (the matching engine), which is the cheapest correct
/// synchronization there is.
template <typename T>
class MemPool {
   public:
    explicit MemPool(std::size_t capacity)
        : slots_(capacity), in_use_(capacity, false) {
        free_indices_.resize(capacity);
        // Fill with capacity-1, ..., 1, 0 so that index 0 is handed out first
        // (pop_back takes from the end) - purely cosmetic, but it makes
        // allocation order predictable in tests.
        std::iota(free_indices_.rbegin(), free_indices_.rend(), 0u);
    }

    ~MemPool() {
        // Destroy any objects the owner forgot to deallocate so we never leak
        // non-trivial destructors. In the exchange the pool lives for the
        // whole process, so this is a shutdown-only path.
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (in_use_[i]) ptrAt(i)->~T();
        }
    }

    MemPool(const MemPool&) = delete;
    MemPool& operator=(const MemPool&) = delete;
    MemPool(MemPool&&) = delete;
    MemPool& operator=(MemPool&&) = delete;

    /// Construct a T in a free slot, forwarding `args` to its constructor.
    /// Returns nullptr when the pool is exhausted (caller decides policy -
    /// the matching engine turns this into an order reject rather than
    /// crashing or silently heap-allocating).
    template <typename... Args>
    [[nodiscard]] T* allocate(Args&&... args) {
        if (free_indices_.empty()) return nullptr;
        const std::uint32_t index = free_indices_.back();
        free_indices_.pop_back();
        assert(!in_use_[index]);
        in_use_[index] = true;
        // Placement new: construct into pre-allocated raw storage. This is the
        // "construction without allocation" half of what a normal `new` does.
        T* obj = ::new (static_cast<void*>(slots_[index].storage)) T(std::forward<Args>(args)...);
        return obj;
    }

    /// Destroy the object and return its slot to the free list.
    void deallocate(T* obj) {
        const std::size_t index = indexOf(obj);
        assert(index < slots_.size());
        assert(in_use_[index]);
        in_use_[index] = false;
        obj->~T();  // Manual destructor call - the counterpart of placement new.
        free_indices_.push_back(static_cast<std::uint32_t>(index));
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }
    [[nodiscard]] std::size_t used() const noexcept { return slots_.size() - free_indices_.size(); }
    [[nodiscard]] bool empty() const noexcept { return used() == 0; }
    [[nodiscard]] bool full() const noexcept { return free_indices_.empty(); }

   private:
    /// Raw, correctly-aligned storage for one T. We keep slots as raw bytes
    /// (not T) so the pool never default-constructs objects it hasn't handed
    /// out, and object lifetime is controlled explicitly via placement
    /// new / ~T().
    struct alignas(alignof(T)) Slot {
        std::byte storage[sizeof(T)];
    };

    [[nodiscard]] T* ptrAt(std::size_t index) noexcept {
        return std::launder(reinterpret_cast<T*>(slots_[index].storage));
    }

    [[nodiscard]] std::size_t indexOf(const T* obj) const noexcept {
        const auto* slot = reinterpret_cast<const Slot*>(obj);
        return static_cast<std::size_t>(slot - slots_.data());
    }

    std::vector<Slot> slots_;                   ///< Contiguous object storage.
    std::vector<std::uint32_t> free_indices_;   ///< LIFO free list of slot indices.
    std::vector<bool> in_use_;                  ///< Double-free / leak detection.
};

}  // namespace Common
