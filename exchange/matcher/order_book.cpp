#include "exchange/matcher/order_book.h"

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

OrderBook::OrderBook(Common::TickerId ticker, std::size_t max_orders)
    : pool_(max_orders), ticker_(ticker) {
    orders_.reserve(max_orders);
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

template <typename OppositeMap, typename CrossFn>
Qty OrderBook::matchAgainst(OppositeMap& opposite, const NewOrder& order, Qty leaves,
                            CrossFn crosses, BookEvents* ev) {
    // One maker per iteration. We re-fetch begin() every time because filling
    // the last order of a level erases that level from the map.
    while (leaves > 0) {
        auto it = opposite.begin();
        if (it == opposite.end()) break;          // Opposite side empty.
        PriceLevel& level = it->second;
        if (!crosses(level.price)) break;         // Best opposite price no longer crosses.

        assert(level.head != nullptr);            // Invariant: no empty levels in the map.
        Order* maker = level.head;                // Time priority: always the head.

        if (maker->client_id == order.client_id) {
            // Self-trade prevention, decrement-and-cancel: the smaller
            // quantity is cancelled from both orders, the larger keeps its
            // remainder, and no trade prints. Time priority is respected -
            // we do not skip past our own order to trade with someone behind it.
            const Qty c = std::min(maker->qty, leaves);
            leaves -= c;
            ev->cancels.push_back(CancelEvent{order.order_id, order.client_id, order.side,
                                              order.price, c, leaves, CancelReason::kSelfTrade,
                                              /*resting=*/false});
            if (c == maker->qty) {
                ev->cancels.push_back(CancelEvent{maker->order_id, maker->client_id, maker->side,
                                                  maker->price, c, 0, CancelReason::kSelfTrade,
                                                  /*resting=*/true});
                removeResting(maker);             // May erase the level; loop re-fetches begin().
            } else {
                maker->qty -= c;
                level.total_qty -= c;
                ev->cancels.push_back(CancelEvent{maker->order_id, maker->client_id, maker->side,
                                                  maker->price, c, maker->qty,
                                                  CancelReason::kSelfTrade, /*resting=*/true});
            }
            continue;
        }

        // Normal fill. Execution happens at the maker's price: the taker asked
        // for "this price or better" and the book hands it the best available.
        const Qty fill_qty = std::min(maker->qty, leaves);
        leaves -= fill_qty;
        if (fill_qty == maker->qty) {
            ev->fills.push_back(FillEvent{order.order_id, order.client_id, maker->order_id,
                                          maker->client_id, order.side, maker->price, fill_qty,
                                          /*maker_remaining=*/0, /*taker_remaining=*/leaves});
            removeResting(maker);
        } else {
            maker->qty -= fill_qty;
            level.total_qty -= fill_qty;
            ev->fills.push_back(FillEvent{order.order_id, order.client_id, maker->order_id,
                                          maker->client_id, order.side, maker->price, fill_qty,
                                          maker->qty, /*taker_remaining=*/leaves});
        }
    }
    return leaves;
}

void OrderBook::add(const NewOrder& order, Nanos now, BookEvents* ev) {
    expireTo(now, ev);  // Expired orders must not trade.

    // Validation.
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

    // Match while the order crosses the opposite side.
    Qty leaves = order.qty;
    if (order.side == Side::kBuy) {
        leaves = matchAgainst(
            asks_, order, leaves,
            [&](Price level_price) { return is_market || order.price >= level_price; }, ev);
    } else {
        leaves = matchAgainst(
            bids_, order, leaves,
            [&](Price level_price) { return is_market || order.price <= level_price; }, ev);
    }
    if (leaves == 0) return;

    // Remainder: rest it (limit) or cancel it (IOC / market never rest).
    if (order.type == OrderType::kLimit) {
        restOrder(order, leaves, ev);
    } else {
        ev->cancels.push_back(CancelEvent{order.order_id, order.client_id, order.side, order.price,
                                          leaves, 0, CancelReason::kIocRemainder,
                                          /*resting=*/false});
    }
}

void OrderBook::restOrder(const NewOrder& order, Qty leaves, BookEvents* ev) {
    Order* o = pool_.allocate(order.order_id, order.client_id, ticker_, order.side, order.price,
                              leaves, next_priority_++, order.expiry_ns);
    if (o == nullptr) {
        // Book at capacity. Any fills above already happened, so this is a
        // cancel of the remainder rather than a reject of the whole request.
        ev->cancels.push_back(CancelEvent{order.order_id, order.client_id, order.side, order.price,
                                          leaves, 0, CancelReason::kPoolExhausted,
                                          /*resting=*/false});
        return;
    }
    levelFor(order.side, order.price)->append(o);
    orders_.emplace(o->order_id, o);
    client_orders_[o->client_id].insert(o->order_id);
    if (o->expiry_ns > 0) expiries_.emplace(o->expiry_ns, o->order_id);
    ev->accepted = true;
    ev->rested_qty = leaves;
}

// ---------------------------------------------------------------------------
// Cancel / modify / disconnect / TTL
// ---------------------------------------------------------------------------

void OrderBook::cancel(OrderId order_id, ClientId client_id, Nanos now, BookEvents* ev) {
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

void OrderBook::update(OrderId order_id, ClientId client_id, Qty new_qty, Nanos now,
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
    if (new_qty == 0) {  // Modify-to-zero is a cancel.
        ev->cancels.push_back(CancelEvent{o->order_id, o->client_id, o->side, o->price, o->qty, 0,
                                          CancelReason::kUser, /*resting=*/true});
        removeResting(o);
        return;
    }

    if (new_qty <= o->qty) {
        // Down-size in place: the order keeps its spot in the queue. Reducing
        // exposure never jumps anyone else's priority.
        o->level->total_qty -= (o->qty - new_qty);
        o->qty = new_qty;
    } else {
        // Up-size: more quantity at the same price is *new* interest, so the
        // order goes to the back of its level's queue.
        PriceLevel* level = o->level;
        level->remove(o);
        o->qty = new_qty;
        o->priority = next_priority_++;
        if (level->empty()) {
            eraseLevelIfEmpty(o->side, o->price);
            levelFor(o->side, o->price)->append(o);  // Level was erased; recreate.
        } else {
            level->append(o);
        }
        ev->priority_lost = true;
    }
    ev->modified = true;
    ev->modified_order_id = o->order_id;
    ev->new_qty = new_qty;
}

std::size_t OrderBook::disconnect(ClientId client_id, Nanos now, BookEvents* ev) {
    expireTo(now, ev);
    auto it = client_orders_.find(client_id);
    if (it == client_orders_.end()) return 0;
    // Copy the ids: removeResting() mutates the set we are iterating.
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

void OrderBook::expireTo(Nanos now, BookEvents* ev) {
    while (!expiries_.empty() && expiries_.top().first <= now) {
        const auto [expiry, order_id] = expiries_.top();
        expiries_.pop();
        auto it = orders_.find(order_id);
        // Lazy deletion: the order may have filled or cancelled since we
        // queued this entry - order ids are never reused, so a hit with a
        // matching expiry is definitely the same order.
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

void OrderBook::removeResting(Order* order) {
    const Side side = order->side;
    const Price price = order->price;
    order->level->remove(order);
    orders_.erase(order->order_id);
    auto cit = client_orders_.find(order->client_id);
    if (cit != client_orders_.end()) {
        cit->second.erase(order->order_id);
        if (cit->second.empty()) client_orders_.erase(cit);
    }
    pool_.deallocate(order);
    eraseLevelIfEmpty(side, price);
}

PriceLevel* OrderBook::levelFor(Side side, Price price) {
    if (side == Side::kBuy) {
        auto [it, inserted] = bids_.try_emplace(price);
        if (inserted) it->second.price = price;
        return &it->second;
    }
    auto [it, inserted] = asks_.try_emplace(price);
    if (inserted) it->second.price = price;
    return &it->second;
}

void OrderBook::eraseLevelIfEmpty(Side side, Price price) {
    if (side == Side::kBuy) {
        auto it = bids_.find(price);
        if (it != bids_.end() && it->second.empty()) bids_.erase(it);
    } else {
        auto it = asks_.find(price);
        if (it != asks_.end() && it->second.empty()) asks_.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Read-only views
// ---------------------------------------------------------------------------

Price OrderBook::bestBid() const noexcept {
    return bids_.empty() ? Common::kInvalidPrice : bids_.begin()->first;
}

Price OrderBook::bestAsk() const noexcept {
    return asks_.empty() ? Common::kInvalidPrice : asks_.begin()->first;
}

Qty OrderBook::qtyAt(Side side, Price price) const noexcept {
    if (side == Side::kBuy) {
        auto it = bids_.find(price);
        return it == bids_.end() ? 0 : it->second.total_qty;
    }
    auto it = asks_.find(price);
    return it == asks_.end() ? 0 : it->second.total_qty;
}

std::vector<LevelView> OrderBook::depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    out.reserve(max_levels);
    if (side == Side::kBuy) {
        for (const auto& [price, level] : bids_) {
            if (out.size() == max_levels) break;
            out.push_back(LevelView{price, level.total_qty, level.num_orders});
        }
    } else {
        for (const auto& [price, level] : asks_) {
            if (out.size() == max_levels) break;
            out.push_back(LevelView{price, level.total_qty, level.num_orders});
        }
    }
    return out;
}

const Order* OrderBook::find(OrderId order_id) const noexcept {
    auto it = orders_.find(order_id);
    return it == orders_.end() ? nullptr : it->second;
}

std::string OrderBook::toString(std::size_t max_levels) const {
    const auto bids = depth(Side::kBuy, max_levels);
    const auto asks = depth(Side::kSell, max_levels);
    std::string out = std::format("OrderBook[ticker:{}] {} resting orders\n", ticker_,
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
