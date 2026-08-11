#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/mem_pool.h"
#include "common/types.h"
#include "exchange/matcher/book_events.h"
#include "exchange/matcher/order.h"
#include "exchange/matcher/price_level.h"

namespace Exchange {

/// Central limit order book with price-time priority, backed by sorted maps.
///
/// Layout (the "sorted map of price levels" design from the course):
///
///   bids_: std::map<Price, PriceLevel, std::greater<>>   best bid  = begin()
///   asks_: std::map<Price, PriceLevel, std::less<>>      best ask  = begin()
///   orders_: hashmap OrderId -> Order*                   O(1) cancel/modify lookup
///   client_orders_: hashmap ClientId -> {OrderId}        cancel-on-disconnect
///   pool_: MemPool<Order>                                no heap on the hot path
///
/// Each PriceLevel keeps an intrusive FIFO of orders: price priority comes from
/// the map ordering, time priority from the queue order. One tree node per
/// price *level* (not per order), so a thousand orders at one price cost one
/// map node and a thousand pooled list nodes.
///
/// Complexities: best bid/ask O(1) (map begin), add/cancel O(log L) in the
/// number of price levels L (the tree walk), matching O(1) per fill.
///
/// Not thread-safe by design: exactly one matching-engine thread owns each
/// book. That is the real-world architecture too - serializing all mutations
/// through one thread gives determinism (same input sequence => same book)
/// without a single lock on the hot path.
///
/// Supported semantics (Workshops 3-4): limit/IOC/market orders, partial
/// fills, cancel, modify (down-size keeps time priority, up-size loses it),
/// per-order TTL, self-trade prevention (decrement-and-cancel), and
/// cancel-on-disconnect.
class OrderBook {
   public:
    OrderBook(Common::TickerId ticker, std::size_t max_orders);

    /// Process an incoming order: match what crosses, then rest / cancel the
    /// remainder according to its type. Events are appended to *ev.
    void add(const NewOrder& order, Common::Nanos now, BookEvents* ev);

    /// Cancel a resting order. Only the owner may cancel.
    void cancel(Common::OrderId order_id, Common::ClientId client_id, Common::Nanos now,
                BookEvents* ev);

    /// Change a resting order's quantity. Down-sizing keeps queue priority;
    /// up-sizing moves the order to the back of its level (as on real
    /// exchanges - more size at the same price is new risk for the queue).
    /// new_qty == 0 behaves like cancel.
    void update(Common::OrderId order_id, Common::ClientId client_id, Common::Qty new_qty,
                Common::Nanos now, BookEvents* ev);

    /// Cancel-on-disconnect: remove every resting order of this client.
    /// Returns the number of orders cancelled.
    std::size_t disconnect(Common::ClientId client_id, Common::Nanos now, BookEvents* ev);

    /// Cancel every order whose TTL expired at or before `now`.
    void expireTo(Common::Nanos now, BookEvents* ev);

    [[nodiscard]] Common::Price bestBid() const noexcept;
    [[nodiscard]] Common::Price bestAsk() const noexcept;
    [[nodiscard]] Common::Qty qtyAt(Common::Side side, Common::Price price) const noexcept;
    [[nodiscard]] std::vector<LevelView> depth(Common::Side side, std::size_t max_levels) const;
    [[nodiscard]] const Order* find(Common::OrderId order_id) const noexcept;
    [[nodiscard]] std::size_t numOrders() const noexcept { return orders_.size(); }
    [[nodiscard]] Common::TickerId ticker() const noexcept { return ticker_; }

    /// Human-readable top-of-book snapshot, e.g. for periodic console output.
    [[nodiscard]] std::string toString(std::size_t max_levels = 5) const;

   private:
    using BidMap = std::map<Common::Price, PriceLevel, std::greater<Common::Price>>;
    using AskMap = std::map<Common::Price, PriceLevel, std::less<Common::Price>>;

    /// Match `order` against the opposite side while it crosses. Returns the
    /// unmatched remainder. `crosses(level_price)` encodes the side-specific
    /// price test (and is always true for market orders).
    template <typename OppositeMap, typename CrossFn>
    Common::Qty matchAgainst(OppositeMap& opposite, const NewOrder& order, Common::Qty leaves,
                             CrossFn crosses, BookEvents* ev);

    /// Rest the remainder of a limit order in the book.
    void restOrder(const NewOrder& order, Common::Qty leaves, BookEvents* ev);

    /// Fully remove a resting order: unlink from its level, drop indexes,
    /// erase the level if it became empty, return the node to the pool.
    void removeResting(Order* order);

    PriceLevel* levelFor(Common::Side side, Common::Price price);  ///< Find-or-create.
    void eraseLevelIfEmpty(Common::Side side, Common::Price price);

    BidMap bids_;
    AskMap asks_;
    std::unordered_map<Common::OrderId, Order*> orders_;
    std::unordered_map<Common::ClientId, std::unordered_set<Common::OrderId>> client_orders_;

    /// Min-heap of (expiry_ns, order_id). Entries are lazily discarded when
    /// the order is already gone (filled/cancelled) by the time they surface.
    using ExpiryEntry = std::pair<Common::Nanos, Common::OrderId>;
    std::priority_queue<ExpiryEntry, std::vector<ExpiryEntry>, std::greater<ExpiryEntry>> expiries_;

    Common::MemPool<Order> pool_;
    Common::TickerId ticker_;
    Common::Seq next_priority_ = 1;
};

}  // namespace Exchange
