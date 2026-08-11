#pragma once

#include <cstddef>
#include <cstdint>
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

/// Central limit order book with price-time priority, backed by tick-indexed
/// arrays (the "HFT-style" design from the course).
///
/// The book pre-allocates one PriceLevel per tick over a fixed price band
/// [base_price, base_price + num_ticks). A price maps to a level with one
/// subtraction:
///
///   level = levels[(price - base_price)]           // O(1), branchless, contiguous
///
/// Best bid/ask are cached indices that step outward when a level empties.
/// Every hot-path operation - add, cancel, match, best-price - is O(1); the
/// only loop is the pointer walk across empty ticks after a level drains,
/// which is bounded and touches contiguous, prefetch-friendly memory.
///
/// The cost is memory proportional to the price band whether or not levels
/// are populated, and orders outside the band must be rejected (a production
/// system re-centers the band; we keep that out of scope and document it).
/// This is the classic tradeoff versus the sorted-map book: O(1) with a
/// bounded dense band vs. O(log L) with no band at all. For a liquid,
/// tick-dense instrument the array wins decisively - see
/// benchmarks/order_book_benchmark.
///
/// Semantics are identical to OrderBook (limit/IOC/market, partial fills,
/// modify with priority rules, TTL, self-trade prevention, disconnect) - the
/// differential test in tests/array_order_book_test.cpp holds both books to
/// bit-identical event streams over randomized workloads.
class ArrayOrderBook {
   public:
    ArrayOrderBook(Common::TickerId ticker, Common::Price base_price, std::size_t num_ticks,
                   std::size_t max_orders);

    void add(const NewOrder& order, Common::Nanos now, BookEvents* ev);
    void cancel(Common::OrderId order_id, Common::ClientId client_id, Common::Nanos now,
                BookEvents* ev);
    void update(Common::OrderId order_id, Common::ClientId client_id, Common::Qty new_qty,
                Common::Nanos now, BookEvents* ev);
    std::size_t disconnect(Common::ClientId client_id, Common::Nanos now, BookEvents* ev);
    void expireTo(Common::Nanos now, BookEvents* ev);

    [[nodiscard]] Common::Price bestBid() const noexcept;
    [[nodiscard]] Common::Price bestAsk() const noexcept;
    [[nodiscard]] Common::Qty qtyAt(Common::Side side, Common::Price price) const noexcept;
    [[nodiscard]] std::vector<LevelView> depth(Common::Side side, std::size_t max_levels) const;
    [[nodiscard]] const Order* find(Common::OrderId order_id) const noexcept;
    [[nodiscard]] std::size_t numOrders() const noexcept { return orders_.size(); }
    [[nodiscard]] Common::TickerId ticker() const noexcept { return ticker_; }
    [[nodiscard]] std::string toString(std::size_t max_levels = 5) const;

   private:
    [[nodiscard]] bool inBand(Common::Price price) const noexcept {
        return price >= base_price_ && price < base_price_ + static_cast<Common::Price>(num_ticks_);
    }
    [[nodiscard]] std::int64_t indexOf(Common::Price price) const noexcept {
        return price - base_price_;
    }

    void restOrder(const NewOrder& order, Common::Qty leaves, BookEvents* ev);
    void removeResting(Order* order);
    void advanceBestBid() noexcept;  ///< Walk down past empty ticks.
    void advanceBestAsk() noexcept;  ///< Walk up past empty ticks.

    Common::TickerId ticker_;
    Common::Price base_price_;
    std::size_t num_ticks_;

    std::vector<PriceLevel> bid_levels_;  ///< Indexed by (price - base), one slot per tick.
    std::vector<PriceLevel> ask_levels_;
    std::int64_t best_bid_ = -1;                    ///< Index; -1 = no bids.
    std::int64_t best_ask_;                         ///< Index; num_ticks_ = no asks.

    std::unordered_map<Common::OrderId, Order*> orders_;
    std::unordered_map<Common::ClientId, std::unordered_set<Common::OrderId>> client_orders_;

    using ExpiryEntry = std::pair<Common::Nanos, Common::OrderId>;
    std::priority_queue<ExpiryEntry, std::vector<ExpiryEntry>, std::greater<ExpiryEntry>> expiries_;

    Common::MemPool<Order> pool_;
    Common::Seq next_priority_ = 1;
};

}  // namespace Exchange
