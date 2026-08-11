#include "exchange/matcher/array_order_book.h"

#include <algorithm>
#include <cassert>
#include <format>

namespace Exchange {

using Common::ClientId;
using Common::Nanos;
using Common::OrderId;
using Common::Price;
using Common::Qty;
using Common::Side;

ArrayOrderBook::ArrayOrderBook(Common::TickerId ticker, Price base_price, std::size_t num_ticks,
                               std::size_t max_orders)
    : ticker_(ticker),
      base_price_(base_price),
      num_ticks_(num_ticks),
      bid_levels_(num_ticks),
      ask_levels_(num_ticks),
      best_ask_(static_cast<std::int64_t>(num_ticks)),
      pool_(max_orders) {
    // Pre-assign each slot's price once; after this the hot path never
    // computes prices, only indices.
    for (std::size_t i = 0; i < num_ticks_; ++i) {
        const Price p = base_price_ + static_cast<Price>(i);
        bid_levels_[i].price = p;
        ask_levels_[i].price = p;
    }
    orders_.reserve(max_orders);
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

void ArrayOrderBook::add(const NewOrder& order, Nanos now, BookEvents* ev) {
    expireTo(now, ev);

    if (order.qty == 0) {
        ev->reject = RejectReason::kBadQty;
        return;
    }
    if (order.order_id == Common::kInvalidOrderId || orders_.contains(order.order_id)) {
        ev->reject = RejectReason::kDuplicateOrderId;
        return;
    }
    const bool is_market = order.type == OrderType::kMarket;
    if (!is_market && order.price <= 0) {
        ev->reject = RejectReason::kBadPrice;
        return;
    }
    // The array book can only represent prices inside its pre-allocated band.
    if (!is_market && !inBand(order.price)) {
        ev->reject = RejectReason::kPriceOutOfBand;
        return;
    }

    Qty leaves = order.qty;

    // One maker per iteration, mirroring OrderBook::matchAgainst. The level
    // is re-fetched from the cached best index each time because draining a
    // level advances that index.
    while (leaves > 0) {
        PriceLevel* level = nullptr;
        if (order.side == Side::kBuy) {
            if (best_ask_ >= static_cast<std::int64_t>(num_ticks_)) break;  // No asks.
            level = &ask_levels_[static_cast<std::size_t>(best_ask_)];
            if (!(is_market || order.price >= level->price)) break;
        } else {
            if (best_bid_ < 0) break;  // No bids.
            level = &bid_levels_[static_cast<std::size_t>(best_bid_)];
            if (!(is_market || order.price <= level->price)) break;
        }

        assert(level->head != nullptr);
        Order* maker = level->head;

        if (maker->client_id == order.client_id) {
            // Self-trade prevention: decrement-and-cancel (see OrderBook).
            const Qty c = std::min(maker->qty, leaves);
            leaves -= c;
            ev->cancels.push_back(CancelEvent{order.order_id, order.client_id, order.side,
                                              order.price, c, leaves, CancelReason::kSelfTrade,
                                              /*resting=*/false});
            if (c == maker->qty) {
                ev->cancels.push_back(CancelEvent{maker->order_id, maker->client_id, maker->side,
                                                  maker->price, c, 0, CancelReason::kSelfTrade,
                                                  /*resting=*/true});
                removeResting(maker);
            } else {
                maker->qty -= c;
                level->total_qty -= c;
                ev->cancels.push_back(CancelEvent{maker->order_id, maker->client_id, maker->side,
                                                  maker->price, c, maker->qty,
                                                  CancelReason::kSelfTrade, /*resting=*/true});
            }
            continue;
        }

        const Qty fill_qty = std::min(maker->qty, leaves);
        leaves -= fill_qty;
        if (fill_qty == maker->qty) {
            ev->fills.push_back(FillEvent{order.order_id, order.client_id, maker->order_id,
                                          maker->client_id, order.side, maker->price, fill_qty,
                                          /*maker_remaining=*/0, /*taker_remaining=*/leaves});
            removeResting(maker);
        } else {
            maker->qty -= fill_qty;
            level->total_qty -= fill_qty;
            ev->fills.push_back(FillEvent{order.order_id, order.client_id, maker->order_id,
                                          maker->client_id, order.side, maker->price, fill_qty,
                                          maker->qty, /*taker_remaining=*/leaves});
        }
    }
    if (leaves == 0) return;

    if (order.type == OrderType::kLimit) {
        restOrder(order, leaves, ev);
    } else {
        ev->cancels.push_back(CancelEvent{order.order_id, order.client_id, order.side, order.price,
                                          leaves, 0, CancelReason::kIocRemainder,
                                          /*resting=*/false});
    }
}

void ArrayOrderBook::restOrder(const NewOrder& order, Qty leaves, BookEvents* ev) {
    Order* o = pool_.allocate(order.order_id, order.client_id, ticker_, order.side, order.price,
                              leaves, next_priority_++, order.expiry_ns);
    if (o == nullptr) {
        ev->cancels.push_back(CancelEvent{order.order_id, order.client_id, order.side, order.price,
                                          leaves, 0, CancelReason::kPoolExhausted,
                                          /*resting=*/false});
        return;
    }
    const std::int64_t idx = indexOf(order.price);
    if (order.side == Side::kBuy) {
        bid_levels_[static_cast<std::size_t>(idx)].append(o);
        best_bid_ = std::max(best_bid_, idx);  // O(1) best-price maintenance on insert.
    } else {
        ask_levels_[static_cast<std::size_t>(idx)].append(o);
        best_ask_ = std::min(best_ask_, idx);
    }
    orders_.emplace(o->order_id, o);
    client_orders_[o->client_id].insert(o->order_id);
    if (o->expiry_ns > 0) expiries_.emplace(o->expiry_ns, o->order_id);
    ev->accepted = true;
    ev->rested_qty = leaves;
}

// ---------------------------------------------------------------------------
// Cancel / modify / disconnect / TTL (semantics identical to OrderBook)
// ---------------------------------------------------------------------------

void ArrayOrderBook::cancel(OrderId order_id, ClientId client_id, Nanos now, BookEvents* ev) {
    expireTo(now, ev);
    auto it = orders_.find(order_id);
    if (it == orders_.end()) {
        ev->reject = RejectReason::kUnknownOrder;
        return;
    }
    Order* o = it->second;
    if (o->client_id != client_id) {
        ev->reject = RejectReason::kNotOwner;
        return;
    }
    ev->cancels.push_back(CancelEvent{o->order_id, o->client_id, o->side, o->price, o->qty, 0,
                                      CancelReason::kUser, /*resting=*/true});
    removeResting(o);
}

void ArrayOrderBook::update(OrderId order_id, ClientId client_id, Qty new_qty, Nanos now,
                            BookEvents* ev) {
    expireTo(now, ev);
    auto it = orders_.find(order_id);
    if (it == orders_.end()) {
        ev->reject = RejectReason::kUnknownOrder;
        return;
    }
    Order* o = it->second;
    if (o->client_id != client_id) {
        ev->reject = RejectReason::kNotOwner;
        return;
    }
    if (new_qty == 0) {
        ev->cancels.push_back(CancelEvent{o->order_id, o->client_id, o->side, o->price, o->qty, 0,
                                          CancelReason::kUser, /*resting=*/true});
        removeResting(o);
        return;
    }

    if (new_qty <= o->qty) {
        o->level->total_qty -= (o->qty - new_qty);
        o->qty = new_qty;
    } else {
        // Up-size: back of the queue. The level object is a stable vector
        // slot, so unlike the map book it never needs re-creation.
        PriceLevel* level = o->level;
        level->remove(o);
        o->qty = new_qty;
        o->priority = next_priority_++;
        level->append(o);
        ev->priority_lost = true;
    }
    ev->modified = true;
    ev->modified_order_id = o->order_id;
    ev->new_qty = new_qty;
}

std::size_t ArrayOrderBook::disconnect(ClientId client_id, Nanos now, BookEvents* ev) {
    expireTo(now, ev);
    auto it = client_orders_.find(client_id);
    if (it == client_orders_.end()) return 0;
    const std::vector<OrderId> ids(it->second.begin(), it->second.end());
    for (const OrderId id : ids) {
        auto oit = orders_.find(id);
        assert(oit != orders_.end());
        Order* o = oit->second;
        ev->cancels.push_back(CancelEvent{o->order_id, o->client_id, o->side, o->price, o->qty, 0,
                                          CancelReason::kDisconnect, /*resting=*/true});
        removeResting(o);
    }
    return ids.size();
}

void ArrayOrderBook::expireTo(Nanos now, BookEvents* ev) {
    while (!expiries_.empty() && expiries_.top().first <= now) {
        const auto [expiry, order_id] = expiries_.top();
        expiries_.pop();
        auto it = orders_.find(order_id);
        if (it == orders_.end() || it->second->expiry_ns != expiry) continue;
        Order* o = it->second;
        ev->cancels.push_back(CancelEvent{o->order_id, o->client_id, o->side, o->price, o->qty, 0,
                                          CancelReason::kExpired, /*resting=*/true});
        removeResting(o);
    }
}

// ---------------------------------------------------------------------------
// Bookkeeping helpers
// ---------------------------------------------------------------------------

void ArrayOrderBook::removeResting(Order* order) {
    const Side side = order->side;
    const std::int64_t idx = indexOf(order->price);
    order->level->remove(order);
    orders_.erase(order->order_id);
    auto cit = client_orders_.find(order->client_id);
    if (cit != client_orders_.end()) {
        cit->second.erase(order->order_id);
        if (cit->second.empty()) client_orders_.erase(cit);
    }
    pool_.deallocate(order);
    // If the emptied level was the inside of the book, step the cached best
    // index outward to the next populated tick.
    if (side == Side::kBuy) {
        if (idx == best_bid_ && bid_levels_[static_cast<std::size_t>(idx)].empty()) {
            advanceBestBid();
        }
    } else {
        if (idx == best_ask_ && ask_levels_[static_cast<std::size_t>(idx)].empty()) {
            advanceBestAsk();
        }
    }
}

void ArrayOrderBook::advanceBestBid() noexcept {
    while (best_bid_ >= 0 && bid_levels_[static_cast<std::size_t>(best_bid_)].empty()) {
        --best_bid_;
    }
}

void ArrayOrderBook::advanceBestAsk() noexcept {
    while (best_ask_ < static_cast<std::int64_t>(num_ticks_) &&
           ask_levels_[static_cast<std::size_t>(best_ask_)].empty()) {
        ++best_ask_;
    }
}

// ---------------------------------------------------------------------------
// Read-only views
// ---------------------------------------------------------------------------

Price ArrayOrderBook::bestBid() const noexcept {
    return best_bid_ < 0 ? Common::kInvalidPrice
                         : bid_levels_[static_cast<std::size_t>(best_bid_)].price;
}

Price ArrayOrderBook::bestAsk() const noexcept {
    return best_ask_ >= static_cast<std::int64_t>(num_ticks_)
               ? Common::kInvalidPrice
               : ask_levels_[static_cast<std::size_t>(best_ask_)].price;
}

Qty ArrayOrderBook::qtyAt(Side side, Price price) const noexcept {
    if (!inBand(price)) return 0;
    const auto idx = static_cast<std::size_t>(indexOf(price));
    return side == Side::kBuy ? bid_levels_[idx].total_qty : ask_levels_[idx].total_qty;
}

std::vector<LevelView> ArrayOrderBook::depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    out.reserve(max_levels);
    if (side == Side::kBuy) {
        for (std::int64_t i = best_bid_; i >= 0 && out.size() < max_levels; --i) {
            const PriceLevel& level = bid_levels_[static_cast<std::size_t>(i)];
            if (!level.empty()) out.push_back(LevelView{level.price, level.total_qty, level.num_orders});
        }
    } else {
        for (std::int64_t i = best_ask_;
             i < static_cast<std::int64_t>(num_ticks_) && out.size() < max_levels; ++i) {
            const PriceLevel& level = ask_levels_[static_cast<std::size_t>(i)];
            if (!level.empty()) out.push_back(LevelView{level.price, level.total_qty, level.num_orders});
        }
    }
    return out;
}

const Order* ArrayOrderBook::find(OrderId order_id) const noexcept {
    auto it = orders_.find(order_id);
    return it == orders_.end() ? nullptr : it->second;
}

std::string ArrayOrderBook::toString(std::size_t max_levels) const {
    const auto bids = depth(Side::kBuy, max_levels);
    const auto asks = depth(Side::kSell, max_levels);
    std::string out = std::format("ArrayOrderBook[ticker:{}] {} resting orders\n", ticker_,
                                  orders_.size());
    out += std::format("{:>24} | {:<24}\n", "BID", "ASK");
    const std::size_t rows = std::max(bids.size(), asks.size());
    for (std::size_t i = 0; i < rows; ++i) {
        std::string bid_cell;
        std::string ask_cell;
        if (i < bids.size()) {
            bid_cell = std::format("{} @ {} ({})", bids[i].qty,
                                   Common::priceToString(bids[i].price), bids[i].num_orders);
        }
        if (i < asks.size()) {
            ask_cell = std::format("{} @ {} ({})", asks[i].qty,
                                   Common::priceToString(asks[i].price), asks[i].num_orders);
        }
        out += std::format("{:>24} | {:<24}\n", bid_cell, ask_cell);
    }
    return out;
}

}  // namespace Exchange
