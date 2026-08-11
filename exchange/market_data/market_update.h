#pragma once

#include <cstdint>
#include <format>
#include <string>

#include "common/types.h"

/// Public market-data messages (the "ITCH side" of the system).
///
/// The exchange publishes an *order-by-order* feed, like Nasdaq ITCH: every
/// add, modify, cancel and trade of every (anonymous) resting order. That is
/// enough for any subscriber to reconstruct the entire limit order book -
/// which is exactly what Trading::MarketDataBook does, and what every trading
/// firm's feed handler does in production.
///
/// Messages carry a per-ticker sequence number. A subscriber that observes a
/// gap knows it lost data and must recover (in a real UDP-multicast feed:
/// request a snapshot, buffer the live stream, replay past the snapshot
/// sequence - Workshop 6's bootstrap algorithm). In-process our queues do not
/// reorder, so a gap can only mean the publisher dropped on a full queue.
namespace Exchange {

enum class UpdateType : std::uint8_t {
    kAdd = 0,     ///< Order rested: order_id/side/price/qty describe it.
    kModify = 1,  ///< Resting order's qty is now `qty` (down-size in place; up-size re-queues).
    kCancel = 2,  ///< Resting order fully removed.
    kTrade = 3,   ///< qty traded at price against resting order_id; side = aggressor side.
    kClear = 4,   ///< Book reset (start of stream).
};

[[nodiscard]] inline std::string toString(UpdateType t) {
    switch (t) {
        case UpdateType::kAdd: return "ADD";
        case UpdateType::kModify: return "MODIFY";
        case UpdateType::kCancel: return "CANCEL";
        case UpdateType::kTrade: return "TRADE";
        case UpdateType::kClear: return "CLEAR";
    }
    return "?";
}

struct MarketUpdate {
    Common::Seq seq = 0;  ///< Per-ticker, gap-free from 1. Gap => data loss.
    UpdateType type = UpdateType::kAdd;
    Common::Side side = Common::Side::kBuy;
    Common::TickerId ticker_id = Common::kInvalidTickerId;
    Common::OrderId order_id = Common::kInvalidOrderId;  ///< kTrade: the *resting* (maker) order.
    Common::Price price = 0;
    Common::Qty qty = 0;

    [[nodiscard]] std::string toString() const {
        return std::format("Md[#{} {} ticker:{} order:{} {} {} @ {}]", seq,
                           Exchange::toString(type), ticker_id, order_id, Common::toString(side),
                           qty, Common::priceToString(price));
    }
};

}  // namespace Exchange
