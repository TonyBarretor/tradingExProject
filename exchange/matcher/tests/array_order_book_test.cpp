#include "exchange/matcher/array_order_book.h"

#include <cstdint>
#include <random>
#include <vector>

#include "exchange/matcher/order_book.h"
#include "gtest/gtest.h"

namespace {

using Common::kInvalidPrice;
using Common::Nanos;
using Common::OrderId;
using Common::Price;
using Common::Qty;
using Common::Side;
using Exchange::ArrayOrderBook;
using Exchange::BookEvents;
using Exchange::CancelReason;
using Exchange::NewOrder;
using Exchange::OrderBook;
using Exchange::OrderType;
using Exchange::RejectReason;

constexpr Nanos kT0 = 1'000'000'000;
constexpr Price kBase = 9000;
constexpr std::size_t kTicks = 2000;  // Band: [9000, 11000)

NewOrder mk(OrderId id, Common::ClientId client, Side side, Price price, Qty qty,
            OrderType type = OrderType::kLimit, Nanos expiry = 0) {
    NewOrder n;
    n.order_id = id;
    n.client_id = client;
    n.side = side;
    n.price = price;
    n.qty = qty;
    n.type = type;
    n.expiry_ns = expiry;
    return n;
}

// ---------------------------------------------------------------------------
// Band handling (the array book's one behavioral difference)
// ---------------------------------------------------------------------------

TEST(ArrayOrderBook, RejectsPricesOutsideTheBand) {
    ArrayOrderBook book(0, kBase, kTicks, 128);
    BookEvents ev;

    ev.clear();
    book.add(mk(1, 1, Side::kBuy, kBase - 1, 10), kT0, &ev);
    EXPECT_EQ(ev.reject, RejectReason::kPriceOutOfBand);

    ev.clear();
    book.add(mk(2, 1, Side::kBuy, kBase + static_cast<Price>(kTicks), 10), kT0, &ev);
    EXPECT_EQ(ev.reject, RejectReason::kPriceOutOfBand);

    // Band edges are valid.
    ev.clear();
    book.add(mk(3, 1, Side::kBuy, kBase, 10), kT0, &ev);
    EXPECT_TRUE(ev.accepted);
    ev.clear();
    book.add(mk(4, 1, Side::kSell, kBase + static_cast<Price>(kTicks) - 1, 10), kT0, &ev);
    EXPECT_TRUE(ev.accepted);
}

TEST(ArrayOrderBook, MarketOrdersNeedNoBandCheck) {
    ArrayOrderBook book(0, kBase, kTicks, 128);
    BookEvents ev;
    ev.clear();
    book.add(mk(1, 1, Side::kSell, 10000, 25), kT0, &ev);
    ev.clear();
    book.add(mk(2, 2, Side::kBuy, 0, 25, OrderType::kMarket), kT0, &ev);
    ASSERT_EQ(ev.fills.size(), 1u);
    EXPECT_EQ(ev.fills[0].price, 10000);
}

TEST(ArrayOrderBook, BestPointersWalkAcrossEmptyTicks) {
    ArrayOrderBook book(0, kBase, kTicks, 128);
    BookEvents ev;
    ev.clear();
    book.add(mk(1, 1, Side::kBuy, 10000, 10), kT0, &ev);
    ev.clear();
    book.add(mk(2, 1, Side::kBuy, 9500, 10), kT0, &ev);  // 500 empty ticks between.
    EXPECT_EQ(book.bestBid(), 10000);

    ev.clear();
    book.cancel(1, 1, kT0, &ev);
    EXPECT_EQ(book.bestBid(), 9500);  // Walked down across the gap.

    ev.clear();
    book.cancel(2, 1, kT0, &ev);
    EXPECT_EQ(book.bestBid(), kInvalidPrice);
}

TEST(ArrayOrderBook, ValidationAndViews) {
    ArrayOrderBook book(0, kBase, kTicks, 128);
    BookEvents ev;

    ev.clear();
    book.add(mk(1, 1, Side::kBuy, 10000, 0), kT0, &ev);  // Zero qty.
    EXPECT_EQ(ev.reject, RejectReason::kBadQty);
    ev.clear();
    book.add(mk(2, 1, Side::kBuy, -5, 10), kT0, &ev);  // Non-positive price.
    EXPECT_EQ(ev.reject, RejectReason::kBadPrice);
    ev.clear();
    book.add(mk(3, 1, Side::kBuy, 0, 10, OrderType::kMarket), kT0, &ev);  // Empty book.
    ASSERT_EQ(ev.cancels.size(), 1u);
    EXPECT_EQ(ev.cancels[0].reason, CancelReason::kIocRemainder);

    ev.clear();
    book.add(mk(4, 1, Side::kBuy, 10000, 25), kT0, &ev);
    ev.clear();
    book.add(mk(5, 2, Side::kSell, 10100, 30), kT0, &ev);
    EXPECT_EQ(book.qtyAt(Side::kBuy, 10000), 25u);
    EXPECT_EQ(book.qtyAt(Side::kBuy, 4000), 0u);  // Out of band: nothing there.
    ASSERT_NE(book.find(4), nullptr);
    EXPECT_EQ(book.find(999), nullptr);

    const auto bids = book.depth(Side::kBuy, 5);
    ASSERT_EQ(bids.size(), 1u);
    EXPECT_EQ(bids[0].qty, 25u);
    const std::string s = book.toString();
    EXPECT_NE(s.find("$100.00"), std::string::npos);
    EXPECT_NE(s.find("$101.00"), std::string::npos);

    ev.clear();
    EXPECT_EQ(book.disconnect(42, kT0, &ev), 0u);  // Unknown client.

    // Modify down/up hits the level-total and requeue paths.
    ev.clear();
    book.update(4, 1, 10, kT0, &ev);
    EXPECT_TRUE(ev.modified);
    EXPECT_FALSE(ev.priority_lost);
    ev.clear();
    book.update(4, 1, 60, kT0, &ev);
    EXPECT_TRUE(ev.priority_lost);
    EXPECT_EQ(book.qtyAt(Side::kBuy, 10000), 60u);
}

// ---------------------------------------------------------------------------
// Differential test: the array book must behave *identically* to the map book
// ---------------------------------------------------------------------------
//
// Same randomized op stream into both implementations; after every operation
// the emitted events must match field-for-field and the books must agree on
// best bid/ask; periodically the full depth is compared. Any divergence in
// matching, STP, TTL, modify-priority or disconnect semantics fails here.

void expectSameEvents(const BookEvents& a, const BookEvents& b, int step) {
    ASSERT_EQ(a.reject, b.reject) << "step " << step;
    ASSERT_EQ(a.accepted, b.accepted) << "step " << step;
    ASSERT_EQ(a.rested_qty, b.rested_qty) << "step " << step;
    ASSERT_EQ(a.modified, b.modified) << "step " << step;
    ASSERT_EQ(a.new_qty, b.new_qty) << "step " << step;
    ASSERT_EQ(a.priority_lost, b.priority_lost) << "step " << step;

    ASSERT_EQ(a.fills.size(), b.fills.size()) << "step " << step;
    for (std::size_t i = 0; i < a.fills.size(); ++i) {
        const auto& fa = a.fills[i];
        const auto& fb = b.fills[i];
        ASSERT_EQ(fa.taker_order_id, fb.taker_order_id) << "step " << step;
        ASSERT_EQ(fa.maker_order_id, fb.maker_order_id) << "step " << step;
        ASSERT_EQ(fa.taker_client_id, fb.taker_client_id) << "step " << step;
        ASSERT_EQ(fa.maker_client_id, fb.maker_client_id) << "step " << step;
        ASSERT_EQ(fa.aggressor_side, fb.aggressor_side) << "step " << step;
        ASSERT_EQ(fa.price, fb.price) << "step " << step;
        ASSERT_EQ(fa.qty, fb.qty) << "step " << step;
        ASSERT_EQ(fa.maker_remaining, fb.maker_remaining) << "step " << step;
        ASSERT_EQ(fa.taker_remaining, fb.taker_remaining) << "step " << step;
    }
    ASSERT_EQ(a.cancels.size(), b.cancels.size()) << "step " << step;
    for (std::size_t i = 0; i < a.cancels.size(); ++i) {
        const auto& ca = a.cancels[i];
        const auto& cb = b.cancels[i];
        ASSERT_EQ(ca.order_id, cb.order_id) << "step " << step;
        ASSERT_EQ(ca.client_id, cb.client_id) << "step " << step;
        ASSERT_EQ(ca.side, cb.side) << "step " << step;
        ASSERT_EQ(ca.price, cb.price) << "step " << step;
        ASSERT_EQ(ca.canceled_qty, cb.canceled_qty) << "step " << step;
        ASSERT_EQ(ca.remaining_qty, cb.remaining_qty) << "step " << step;
        ASSERT_EQ(ca.reason, cb.reason) << "step " << step;
        ASSERT_EQ(ca.resting, cb.resting) << "step " << step;
    }
}

void expectSameDepth(const OrderBook& map_book, const ArrayOrderBook& array_book, int step) {
    for (const Side side : {Side::kBuy, Side::kSell}) {
        const auto da = map_book.depth(side, 10000);
        const auto db = array_book.depth(side, 10000);
        ASSERT_EQ(da.size(), db.size()) << "step " << step;
        for (std::size_t i = 0; i < da.size(); ++i) {
            ASSERT_EQ(da[i].price, db[i].price) << "step " << step;
            ASSERT_EQ(da[i].qty, db[i].qty) << "step " << step;
            ASSERT_EQ(da[i].num_orders, db[i].num_orders) << "step " << step;
        }
    }
}

TEST(ArrayOrderBookDifferential, RandomizedOpsMatchMapBookExactly) {
    constexpr int kSteps = 25000;
    OrderBook map_book(0, 1 << 15);
    ArrayOrderBook array_book(0, kBase, kTicks, 1 << 15);
    BookEvents ev_map;
    BookEvents ev_array;

    std::mt19937 rng(20260810);
    std::vector<std::pair<OrderId, Common::ClientId>> issued;  // For cancel/modify targets.
    OrderId next_id = 1;
    Nanos now = kT0;

    for (int step = 0; step < kSteps; ++step) {
        now += static_cast<Nanos>(rng() % 2000);
        const std::uint32_t roll = rng() % 100;

        ev_map.clear();
        ev_array.clear();

        if (roll < 55 || issued.empty()) {
            // New order. Two clients only, tight band => frequent crossing and
            // frequent self-trade prevention.
            const Common::ClientId client = 1 + (rng() % 2);
            const Side side = (rng() % 2 == 0) ? Side::kBuy : Side::kSell;
            const Price price = kBase + static_cast<Price>(rng() % kTicks);
            const Qty qty = 1 + (rng() % 200);
            OrderType type = OrderType::kLimit;
            const std::uint32_t type_roll = rng() % 100;
            if (type_roll < 10) type = OrderType::kMarket;
            else if (type_roll < 25) type = OrderType::kIoc;
            Nanos expiry = 0;
            if (type == OrderType::kLimit && rng() % 10 == 0) {
                expiry = now + static_cast<Nanos>(1 + rng() % 50000);  // Short TTL.
            }
            const NewOrder n = mk(next_id, client, side, type == OrderType::kMarket ? 0 : price,
                                  qty, type, expiry);
            issued.emplace_back(next_id, client);
            ++next_id;
            map_book.add(n, now, &ev_map);
            array_book.add(n, now, &ev_array);
        } else if (roll < 75) {
            // Cancel a random previously-issued order - may be gone (reject)
            // or owned by the other client (reject); both must agree.
            const auto& [id, owner] = issued[rng() % issued.size()];
            const Common::ClientId as_client = (rng() % 4 == 0) ? 3 - owner : owner;
            map_book.cancel(id, as_client, now, &ev_map);
            array_book.cancel(id, as_client, now, &ev_array);
        } else if (roll < 90) {
            // Modify to a random new quantity (0 = cancel, bigger = requeue).
            const auto& [id, owner] = issued[rng() % issued.size()];
            const Qty new_qty = rng() % 300;
            map_book.update(id, owner, new_qty, now, &ev_map);
            array_book.update(id, owner, new_qty, now, &ev_array);
        } else if (roll < 95) {
            // Explicit TTL sweep after a time jump.
            now += static_cast<Nanos>(rng() % 100000);
            map_book.expireTo(now, &ev_map);
            array_book.expireTo(now, &ev_array);
        } else {
            // Cancel-on-disconnect for one client.
            const Common::ClientId client = 1 + (rng() % 2);
            (void)map_book.disconnect(client, now, &ev_map);
            (void)array_book.disconnect(client, now, &ev_array);
        }

        expectSameEvents(ev_map, ev_array, step);
        ASSERT_EQ(map_book.bestBid(), array_book.bestBid()) << "step " << step;
        ASSERT_EQ(map_book.bestAsk(), array_book.bestAsk()) << "step " << step;
        ASSERT_EQ(map_book.numOrders(), array_book.numOrders()) << "step " << step;
        if (step % 500 == 0) expectSameDepth(map_book, array_book, step);
    }
    expectSameDepth(map_book, array_book, kSteps);
}

}  // namespace
