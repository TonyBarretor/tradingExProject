#pragma once

#include <cstdint>
#include <format>
#include <string>

#include "common/types.h"
#include "exchange/matcher/book_events.h"
#include "exchange/matcher/order.h"

/// Wire messages between clients and the exchange (the "OUCH side" of the
/// system: order entry in, private acknowledgements out).
///
/// Both structs are plain trivially-copyable PODs so they can travel through
/// the lock-free queues by memcpy. In a networked exchange these would be the
/// payloads of a binary session protocol (Nasdaq OUCH, or FIX for the
/// heavyweight version); here the "network" is a pair of in-process queues,
/// which keeps the architecture identical while staying in one address space.
namespace Exchange {

enum class RequestType : std::uint8_t {
    kNew = 0,
    kCancel = 1,
    kModify = 2,
};

[[nodiscard]] inline std::string toString(RequestType t) {
    switch (t) {
        case RequestType::kNew: return "NEW";
        case RequestType::kCancel: return "CANCEL";
        case RequestType::kModify: return "MODIFY";
    }
    return "?";
}

/// Client -> exchange. One struct covers new/cancel/modify; unused fields are
/// ignored per type (classic fixed-size binary message design).
struct OrderRequest {
    RequestType type = RequestType::kNew;
    OrderType order_type = OrderType::kLimit;  ///< kNew only.
    Common::Side side = Common::Side::kBuy;    ///< kNew only.
    Common::ClientId client_id = Common::kInvalidClientId;
    Common::TickerId ticker_id = Common::kInvalidTickerId;
    Common::OrderId order_id = Common::kInvalidOrderId;  ///< Client-assigned, globally unique.
    Common::Price price = 0;                   ///< kNew + limit/IOC only.
    Common::Qty qty = 0;                       ///< kNew: size; kModify: new size.
    Common::Nanos expiry_ns = 0;               ///< kNew: 0 = GTC, else absolute expiry.
    std::uint64_t ts_submit = 0;               ///< rdtsc at submit; echoed back for latency stats.
};

enum class ResponseType : std::uint8_t {
    kAccepted = 0,  ///< Order (or its remainder) is resting in the book.
    kFilled = 1,    ///< One execution; exec_qty filled at price, leaves_qty remains.
    kCanceled = 2,  ///< Quantity cancelled (see cancel_reason).
    kModified = 3,  ///< Modify applied; qty is the new resting quantity.
    kRejected = 4,  ///< Nothing happened (see reject_reason).
};

[[nodiscard]] inline std::string toString(ResponseType t) {
    switch (t) {
        case ResponseType::kAccepted: return "ACCEPTED";
        case ResponseType::kFilled: return "FILLED";
        case ResponseType::kCanceled: return "CANCELED";
        case ResponseType::kModified: return "MODIFIED";
        case ResponseType::kRejected: return "REJECTED";
    }
    return "?";
}

/// Exchange -> owning client. Private: only the two parties of a trade learn
/// their executions; everyone else sees the anonymous market-data feed.
struct OrderResponse {
    ResponseType type = ResponseType::kAccepted;
    Common::Side side = Common::Side::kBuy;
    CancelReason cancel_reason = CancelReason::kUser;
    RejectReason reject_reason = RejectReason::kNone;
    Common::ClientId client_id = Common::kInvalidClientId;
    Common::TickerId ticker_id = Common::kInvalidTickerId;
    Common::OrderId order_id = Common::kInvalidOrderId;
    Common::Price price = 0;      ///< kFilled: execution price; else order price.
    Common::Qty exec_qty = 0;     ///< kFilled: this execution; kCanceled: qty cancelled.
    Common::Qty leaves_qty = 0;   ///< Remaining resting quantity after this event.
    std::uint64_t ts_submit = 0;  ///< Echo of the request's rdtsc stamp.

    [[nodiscard]] std::string toString() const {
        return std::format("Resp[{} client:{} ticker:{} order:{} {} exec:{} leaves:{} @ {}]",
                           Exchange::toString(type), client_id, ticker_id, order_id,
                           Common::toString(side), exec_qty, leaves_qty,
                           Common::priceToString(price));
    }
};

}  // namespace Exchange
