#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "common/types.h"

namespace Exchange {

/// Why an order (or part of one) was cancelled.
enum class CancelReason : std::uint8_t {
    kUser = 0,           ///< Client asked.
    kExpired = 1,        ///< Time-to-live elapsed.
    kSelfTrade = 2,      ///< Self-trade prevention: decrement-and-cancel.
    kIocRemainder = 3,   ///< IOC/market order remainder that could not match immediately.
    kDisconnect = 4,     ///< Cancel-on-disconnect swept the client's orders.
    kPoolExhausted = 5,  ///< Book is at capacity; remainder could not rest.
};

[[nodiscard]] inline std::string toString(CancelReason r) {
    switch (r) {
        case CancelReason::kUser: return "USER";
        case CancelReason::kExpired: return "EXPIRED";
        case CancelReason::kSelfTrade: return "SELF_TRADE";
        case CancelReason::kIocRemainder: return "IOC_REMAINDER";
        case CancelReason::kDisconnect: return "DISCONNECT";
        case CancelReason::kPoolExhausted: return "POOL_EXHAUSTED";
    }
    return "?";
}

/// Why a request was rejected outright (nothing happened to the book).
enum class RejectReason : std::uint8_t {
    kNone = 0,
    kBadQty = 1,
    kBadPrice = 2,
    kPriceOutOfBand = 3,   ///< Tick-array book only: price outside its preallocated range.
    kDuplicateOrderId = 4,
    kUnknownOrder = 5,
    kNotOwner = 6,         ///< Cancel/modify for an order another client owns.
    kPoolExhausted = 7,
};

[[nodiscard]] inline std::string toString(RejectReason r) {
    switch (r) {
        case RejectReason::kNone: return "NONE";
        case RejectReason::kBadQty: return "BAD_QTY";
        case RejectReason::kBadPrice: return "BAD_PRICE";
        case RejectReason::kPriceOutOfBand: return "PRICE_OUT_OF_BAND";
        case RejectReason::kDuplicateOrderId: return "DUPLICATE_ORDER_ID";
        case RejectReason::kUnknownOrder: return "UNKNOWN_ORDER";
        case RejectReason::kNotOwner: return "NOT_OWNER";
        case RejectReason::kPoolExhausted: return "POOL_EXHAUSTED";
    }
    return "?";
}

/// One trade: the incoming (taker) order matched a resting (maker) order.
/// Executions always happen at the maker's price - the taker asked for "that
/// price or better" and price-time priority hands it the best available.
struct FillEvent {
    Common::OrderId taker_order_id = Common::kInvalidOrderId;
    Common::ClientId taker_client_id = Common::kInvalidClientId;
    Common::OrderId maker_order_id = Common::kInvalidOrderId;
    Common::ClientId maker_client_id = Common::kInvalidClientId;
    Common::Side aggressor_side = Common::Side::kBuy;  ///< Side of the taker.
    Common::Price price = 0;                           ///< Maker's (execution) price.
    Common::Qty qty = 0;
    Common::Qty maker_remaining = 0;  ///< Maker's leaves after this fill (0 = fully filled).
    Common::Qty taker_remaining = 0;  ///< Taker's leaves after this fill.
};

/// Quantity cancelled from an order.
struct CancelEvent {
    Common::OrderId order_id = Common::kInvalidOrderId;
    Common::ClientId client_id = Common::kInvalidClientId;
    Common::Side side = Common::Side::kBuy;
    Common::Price price = 0;
    Common::Qty canceled_qty = 0;
    Common::Qty remaining_qty = 0;  ///< What is left resting (0 when removed).
    CancelReason reason = CancelReason::kUser;
    /// True when the cancelled quantity came off an order resting in the book
    /// (market-data relevant). False when it is the incoming order's own
    /// remainder (IOC remainder, taker side of self-trade prevention) - the
    /// public feed never saw that quantity, only the owner is told.
    bool resting = false;
};

/// Everything one book operation produced, written into caller-owned buffers.
///
/// The matching engine reuses a single BookEvents across operations (clear()
/// keeps the vectors' capacity), so steady-state matching does no heap
/// allocation.
struct BookEvents {
    std::vector<FillEvent> fills;
    std::vector<CancelEvent> cancels;

    // Outcome of the request itself.
    bool accepted = false;         ///< A new order (or its remainder) rested in the book.
    Common::Qty rested_qty = 0;
    bool modified = false;         ///< An update was applied.
    Common::OrderId modified_order_id = Common::kInvalidOrderId;
    Common::Qty new_qty = 0;
    bool priority_lost = false;    ///< Up-sizing re-queues at the back of the level.
    RejectReason reject = RejectReason::kNone;

    BookEvents() {
        fills.reserve(64);
        cancels.reserve(64);
    }

    void clear() {
        fills.clear();
        cancels.clear();
        accepted = false;
        rested_qty = 0;
        modified = false;
        modified_order_id = Common::kInvalidOrderId;
        new_qty = 0;
        priority_lost = false;
        reject = RejectReason::kNone;
    }

    [[nodiscard]] bool rejected() const noexcept { return reject != RejectReason::kNone; }
};

}  // namespace Exchange
