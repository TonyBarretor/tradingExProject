#pragma once

#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "exchange/market_data/market_update.h"
#include "exchange/matcher/price_level.h"

/// Client-side code: what a market participant runs, as opposed to what the
/// exchange runs.
namespace Trading {

/// Rebuilds the limit order book from the public order-by-order feed.
///
/// This is Workshop 6's homework in one class: the exchange never sends its
/// book to anyone - it sends *events* (add/modify/cancel/trade), and every
/// participant maintains its own replica by applying them in sequence. If the
/// replica is right, its aggregated depth is byte-for-byte the exchange's
/// book (client_test proves exactly that against the engine).
///
/// The client tracks anonymous orders by id and aggregates per price level.
/// It also verifies feed integrity: per-ticker sequence numbers must arrive
/// gap-free, or the book can no longer be trusted (production response: run
/// the snapshot+replay bootstrap; here we count the gap and resync).
class MarketDataBook {
   public:
    explicit MarketDataBook(Common::TickerId ticker) : ticker_(ticker) {}

    void apply(const Exchange::MarketUpdate& update) {
        assert(update.ticker_id == ticker_);
        if (update.seq != expected_seq_) {
            ++seq_gaps_;               // Data loss detected...
            expected_seq_ = update.seq;  // ...resync so later gaps are still visible.
        }
        ++expected_seq_;

        using Exchange::UpdateType;
        switch (update.type) {
            case UpdateType::kAdd: {
                orders_.emplace(update.order_id,
                                MdOrder{update.side, update.price, update.qty});
                auto& level = levelFor(update.side, update.price);
                level.first += update.qty;
                ++level.second;
                break;
            }
            case UpdateType::kModify: {
                auto it = orders_.find(update.order_id);
                if (it == orders_.end()) { ++unknown_orders_; return; }
                MdOrder& order = it->second;
                auto& level = levelFor(order.side, order.price);
                level.first += update.qty;
                level.first -= order.qty;
                order.qty = update.qty;
                break;
            }
            case UpdateType::kCancel: {
                removeOrder(update.order_id, /*expect_qty=*/update.qty);
                break;
            }
            case UpdateType::kTrade: {
                // Trade prints reference the *resting* (maker) order; the
                // aggressor never rested, so only the maker's qty shrinks.
                auto it = orders_.find(update.order_id);
                if (it == orders_.end()) { ++unknown_orders_; return; }
                MdOrder& maker = it->second;
                auto& level = levelFor(maker.side, maker.price);
                level.first -= update.qty;
                maker.qty -= update.qty;
                if (maker.qty == 0) {
                    --level.second;
                    eraseLevelIfEmpty(maker.side, maker.price);
                    orders_.erase(it);
                }
                break;
            }
            case UpdateType::kClear: {
                bids_.clear();
                asks_.clear();
                orders_.clear();
                break;
            }
        }
    }

    [[nodiscard]] Common::Price bestBid() const noexcept {
        return bids_.empty() ? Common::kInvalidPrice : bids_.begin()->first;
    }
    [[nodiscard]] Common::Price bestAsk() const noexcept {
        return asks_.empty() ? Common::kInvalidPrice : asks_.begin()->first;
    }
    [[nodiscard]] Common::Qty qtyAt(Common::Side side, Common::Price price) const noexcept {
        if (side == Common::Side::kBuy) {
            auto it = bids_.find(price);
            return it == bids_.end() ? 0 : it->second.first;
        }
        auto it = asks_.find(price);
        return it == asks_.end() ? 0 : it->second.first;
    }

    /// Aggregated depth, best first - same shape as the exchange books return,
    /// so tests can compare them directly.
    [[nodiscard]] std::vector<Exchange::LevelView> depth(Common::Side side,
                                                         std::size_t max_levels) const {
        std::vector<Exchange::LevelView> out;
        out.reserve(max_levels);
        if (side == Common::Side::kBuy) {
            for (const auto& [price, agg] : bids_) {
                if (out.size() == max_levels) break;
                out.push_back(Exchange::LevelView{price, agg.first, agg.second});
            }
        } else {
            for (const auto& [price, agg] : asks_) {
                if (out.size() == max_levels) break;
                out.push_back(Exchange::LevelView{price, agg.first, agg.second});
            }
        }
        return out;
    }

    [[nodiscard]] std::size_t numOrders() const noexcept { return orders_.size(); }
    [[nodiscard]] std::uint64_t seqGaps() const noexcept { return seq_gaps_; }
    [[nodiscard]] std::uint64_t unknownOrders() const noexcept { return unknown_orders_; }
    [[nodiscard]] Common::TickerId ticker() const noexcept { return ticker_; }

   private:
    struct MdOrder {
        Common::Side side;
        Common::Price price;
        Common::Qty qty;
    };
    /// (total qty, order count) per price.
    using LevelAgg = std::pair<Common::Qty, std::uint32_t>;

    [[nodiscard]] LevelAgg& levelFor(Common::Side side, Common::Price price) {
        return side == Common::Side::kBuy ? bids_[price] : asks_[price];
    }

    void eraseLevelIfEmpty(Common::Side side, Common::Price price) {
        if (side == Common::Side::kBuy) {
            auto it = bids_.find(price);
            if (it != bids_.end() && it->second.second == 0) bids_.erase(it);
        } else {
            auto it = asks_.find(price);
            if (it != asks_.end() && it->second.second == 0) asks_.erase(it);
        }
    }

    void removeOrder(Common::OrderId order_id, Common::Qty expect_qty) {
        auto it = orders_.find(order_id);
        if (it == orders_.end()) { ++unknown_orders_; return; }
        const MdOrder& order = it->second;
        assert(order.qty == expect_qty);
        (void)expect_qty;
        auto& level = levelFor(order.side, order.price);
        level.first -= order.qty;
        --level.second;
        eraseLevelIfEmpty(order.side, order.price);
        orders_.erase(it);
    }

    Common::TickerId ticker_;
    std::map<Common::Price, LevelAgg, std::greater<Common::Price>> bids_;
    std::map<Common::Price, LevelAgg, std::less<Common::Price>> asks_;
    std::unordered_map<Common::OrderId, MdOrder> orders_;
    Common::Seq expected_seq_ = 1;
    std::uint64_t seq_gaps_ = 0;
    std::uint64_t unknown_orders_ = 0;
};

}  // namespace Trading
