#pragma once

#include <format>
#include <string>

#include "common/types.h"

namespace Exchange {

/// How long an order is willing to wait.
enum class OrderType : std::uint8_t {
    kLimit = 0,  ///< "Buy/sell at my price or better"; the remainder rests in the book.
    kIoc = 1,    ///< Immediate-or-cancel: match what you can now, cancel the rest.
    kMarket = 2, ///< "At whatever price is available"; never rests (treated as IOC with no price limit).
};

[[nodiscard]] inline std::string toString(OrderType t) {
    switch (t) {
        case OrderType::kLimit: return "LIMIT";
        case OrderType::kIoc: return "IOC";
        case OrderType::kMarket: return "MARKET";
    }
    return "?";
}

struct PriceLevel;  // Defined in order_book.h / array_order_book.h.

/// A resting order in the book.
///
/// The order doubles as a node of its price level's FIFO queue via the
/// intrusive prev/next pointers - no separate list-node allocation, which is
/// exactly why orders are handed out by a MemPool: one pool slot = one order =
/// one queue node, contiguous and reusable.
struct Order {
    Common::OrderId order_id = Common::kInvalidOrderId;
    Common::ClientId client_id = Common::kInvalidClientId;
    Common::TickerId ticker_id = Common::kInvalidTickerId;
    Common::Side side = Common::Side::kBuy;
    Common::Price price = 0;
    Common::Qty qty = 0;            ///< Remaining (unfilled) quantity.
    Common::Seq priority = 0;       ///< Arrival sequence; smaller = earlier = matched first at a price.
    Common::Nanos expiry_ns = 0;    ///< Absolute expiry time; 0 = good-till-cancel.

    // Intrusive FIFO links within this order's price level.
    Order* prev = nullptr;
    Order* next = nullptr;
    /// Back-pointer to the owning price level so cancel/fill can unlink in O(1)
    /// without a price lookup. (std::map nodes are stable, so this stays valid.)
    PriceLevel* level = nullptr;

    Order() = default;
    Order(Common::OrderId id, Common::ClientId client, Common::TickerId ticker, Common::Side s,
          Common::Price p, Common::Qty q, Common::Seq prio, Common::Nanos expiry)
        : order_id(id), client_id(client), ticker_id(ticker), side(s), price(p), qty(q),
          priority(prio), expiry_ns(expiry) {}

    [[nodiscard]] std::string toString() const {
        return std::format("Order[id:{} client:{} ticker:{} {} {} @ {} prio:{}{}]", order_id,
                           client_id, ticker_id, Common::toString(side), qty,
                           Common::priceToString(price), priority,
                           expiry_ns > 0 ? std::format(" ttl_until:{}ns", expiry_ns) : "");
    }
};

/// An incoming order request, before the book has accepted it.
struct NewOrder {
    Common::OrderId order_id = Common::kInvalidOrderId;
    Common::ClientId client_id = Common::kInvalidClientId;
    Common::Side side = Common::Side::kBuy;
    Common::Price price = 0;         ///< Ignored for kMarket.
    Common::Qty qty = 0;
    OrderType type = OrderType::kLimit;
    Common::Nanos expiry_ns = 0;     ///< 0 = good-till-cancel; only meaningful for kLimit.
};

}  // namespace Exchange
