#pragma once

#include <cassert>
#include <cstdint>

#include "common/types.h"
#include "exchange/matcher/order.h"

namespace Exchange {

/// One price point in the book: the FIFO queue of resting orders at that price
/// plus cached aggregates. Time priority *is* the list order - new orders
/// append at the tail, the matcher always consumes from the head.
///
/// Both book implementations (sorted-map and tick-indexed-array) share this
/// struct, so the linking/unlinking logic lives in exactly one place.
struct PriceLevel {
    Common::Price price = 0;
    Common::Qty total_qty = 0;      ///< Sum of resting qty at this price.
    std::uint32_t num_orders = 0;   ///< Queue length.
    Order* head = nullptr;          ///< Oldest order (highest time priority).
    Order* tail = nullptr;          ///< Newest order.

    [[nodiscard]] bool empty() const noexcept { return num_orders == 0; }

    /// Link `o` at the back of the queue (lowest time priority).
    void append(Order* o) noexcept {
        o->level = this;
        o->prev = tail;
        o->next = nullptr;
        if (tail != nullptr) {
            tail->next = o;
        } else {
            head = o;
        }
        tail = o;
        ++num_orders;
        total_qty += o->qty;
    }

    /// Unlink `o` from the queue. Does not free the order.
    void remove(Order* o) noexcept {
        assert(o->level == this);
        if (o->prev != nullptr) {
            o->prev->next = o->next;
        } else {
            head = o->next;
        }
        if (o->next != nullptr) {
            o->next->prev = o->prev;
        } else {
            tail = o->prev;
        }
        assert(num_orders > 0);
        assert(total_qty >= o->qty);
        --num_orders;
        total_qty -= o->qty;
        o->prev = nullptr;
        o->next = nullptr;
        o->level = nullptr;
    }
};

/// Snapshot of one level, used by tests, the client-side book, and toString().
struct LevelView {
    Common::Price price = 0;
    Common::Qty qty = 0;
    std::uint32_t num_orders = 0;

    bool operator==(const LevelView&) const = default;
};

}  // namespace Exchange
