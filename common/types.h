#pragma once

#include <cstdint>
#include <format>
#include <limits>
#include <string>

/// Core type aliases and constants shared across the exchange.
///
/// All prices are integer *ticks* (1 tick = $0.01). Using integers instead of
/// floating point makes prices exact (no 0.1 + 0.2 != 0.3 surprises), makes
/// comparisons total and fast, and lets a tick-indexed order book turn a price
/// into an array index with one subtraction.
namespace Common {

using OrderId = std::uint64_t;   ///< Unique per order across the exchange run.
using ClientId = std::uint32_t;  ///< Identifies a trading client (session).
using TickerId = std::uint32_t;  ///< Identifies an instrument (0-based, dense).
using Price = std::int64_t;      ///< Integer ticks. 1 tick = $0.01.
using Qty = std::uint32_t;       ///< Shares/contracts.
using Seq = std::uint64_t;       ///< Monotonic sequence number.
using Nanos = std::int64_t;      ///< Nanoseconds since epoch (steady clock).

inline constexpr OrderId kInvalidOrderId = 0;
inline constexpr ClientId kInvalidClientId = std::numeric_limits<ClientId>::max();
inline constexpr TickerId kInvalidTickerId = std::numeric_limits<TickerId>::max();
inline constexpr Price kInvalidPrice = std::numeric_limits<Price>::min();

/// Side of an order: buyers bid, sellers ask.
enum class Side : std::uint8_t { kBuy = 0, kSell = 1 };

[[nodiscard]] inline constexpr Side opposite(Side s) noexcept {
    return s == Side::kBuy ? Side::kSell : Side::kBuy;
}

[[nodiscard]] inline std::string toString(Side s) {
    return s == Side::kBuy ? "BUY" : "SELL";
}

/// Render an integer tick price as dollars, e.g. 10150 -> "$101.50".
[[nodiscard]] inline std::string priceToString(Price p) {
    if (p == kInvalidPrice) return "$-";
    return std::format("${}.{:02}", p / 100, p % 100);
}

}  // namespace Common
