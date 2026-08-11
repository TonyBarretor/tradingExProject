#include "exchange/matcher/order_book.h"

#include <string>

#include "gtest/gtest.h"

namespace {

using Common::kInvalidPrice;
using Common::Nanos;
using Common::OrderId;
using Common::Price;
using Common::Qty;
using Common::Side;
using Exchange::BookEvents;
using Exchange::CancelReason;
using Exchange::NewOrder;
using Exchange::OrderBook;
using Exchange::OrderType;
using Exchange::RejectReason;

constexpr Nanos kT0 = 1'000'000'000;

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

class OrderBookTest : public ::testing::Test {
   protected:
    OrderBook book_{0, 1024};
    BookEvents ev_;

    void add(const NewOrder& n, Nanos now = kT0) {
        ev_.clear();
        book_.add(n, now, &ev_);
    }
    void cancel(OrderId id, Common::ClientId client, Nanos now = kT0) {
        ev_.clear();
        book_.cancel(id, client, now, &ev_);
    }
    void update(OrderId id, Common::ClientId client, Qty qty, Nanos now = kT0) {
        ev_.clear();
        book_.update(id, client, qty, now, &ev_);
    }
};

// ---------------------------------------------------------------------------
// Resting, BBO, rejects
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, RestingOrdersEstablishBestBidAndAsk) {
    add(mk(1, 1, Side::kBuy, 10000, 100));
    EXPECT_TRUE(ev_.accepted);
    EXPECT_EQ(ev_.rested_qty, 100u);
    add(mk(2, 1, Side::kSell, 10100, 50));
    add(mk(3, 2, Side::kBuy, 9900, 20));

    EXPECT_EQ(book_.bestBid(), 10000);
    EXPECT_EQ(book_.bestAsk(), 10100);
    EXPECT_EQ(book_.qtyAt(Side::kBuy, 10000), 100u);
    EXPECT_EQ(book_.qtyAt(Side::kBuy, 9900), 20u);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10100), 50u);
    EXPECT_EQ(book_.numOrders(), 3u);
    ASSERT_NE(book_.find(1), nullptr);
    EXPECT_EQ(book_.find(1)->qty, 100u);
}

TEST_F(OrderBookTest, EmptyBookHasInvalidBBO) {
    EXPECT_EQ(book_.bestBid(), kInvalidPrice);
    EXPECT_EQ(book_.bestAsk(), kInvalidPrice);
}

TEST_F(OrderBookTest, RejectsZeroQty) {
    add(mk(1, 1, Side::kBuy, 10000, 0));
    EXPECT_EQ(ev_.reject, RejectReason::kBadQty);
    EXPECT_EQ(book_.numOrders(), 0u);
}

TEST_F(OrderBookTest, RejectsNonPositiveLimitPrice) {
    add(mk(1, 1, Side::kBuy, 0, 10));
    EXPECT_EQ(ev_.reject, RejectReason::kBadPrice);
    add(mk(2, 1, Side::kSell, -100, 10));
    EXPECT_EQ(ev_.reject, RejectReason::kBadPrice);
}

TEST_F(OrderBookTest, RejectsDuplicateOrderId) {
    add(mk(7, 1, Side::kBuy, 10000, 10));
    add(mk(7, 1, Side::kBuy, 9900, 10));
    EXPECT_EQ(ev_.reject, RejectReason::kDuplicateOrderId);
    EXPECT_EQ(book_.numOrders(), 1u);
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, ExactCrossFillsBothSidesCompletely) {
    add(mk(1, 1, Side::kSell, 10000, 100));
    add(mk(2, 2, Side::kBuy, 10000, 100));

    ASSERT_EQ(ev_.fills.size(), 1u);
    const auto& f = ev_.fills[0];
    EXPECT_EQ(f.taker_order_id, 2u);
    EXPECT_EQ(f.taker_client_id, 2u);
    EXPECT_EQ(f.maker_order_id, 1u);
    EXPECT_EQ(f.maker_client_id, 1u);
    EXPECT_EQ(f.aggressor_side, Side::kBuy);
    EXPECT_EQ(f.price, 10000);
    EXPECT_EQ(f.qty, 100u);
    EXPECT_EQ(f.maker_remaining, 0u);
    EXPECT_EQ(f.taker_remaining, 0u);
    EXPECT_FALSE(ev_.accepted);  // Nothing rested.
    EXPECT_EQ(book_.numOrders(), 0u);
    EXPECT_EQ(book_.bestBid(), kInvalidPrice);
    EXPECT_EQ(book_.bestAsk(), kInvalidPrice);
}

TEST_F(OrderBookTest, ExecutionHappensAtMakerPrice) {
    // Maker bid at $101.00; aggressive sell at $100.00 executes at 101 - the
    // taker asked for "100 or better" and price-time priority gives it 101.
    add(mk(1, 1, Side::kBuy, 10100, 50));
    add(mk(2, 2, Side::kSell, 10000, 50));
    ASSERT_EQ(ev_.fills.size(), 1u);
    EXPECT_EQ(ev_.fills[0].price, 10100);
    EXPECT_EQ(ev_.fills[0].aggressor_side, Side::kSell);
}

TEST_F(OrderBookTest, PartialFillRestsTheRemainder) {
    add(mk(1, 1, Side::kSell, 10000, 30));
    add(mk(2, 2, Side::kBuy, 10000, 100));

    ASSERT_EQ(ev_.fills.size(), 1u);
    EXPECT_EQ(ev_.fills[0].qty, 30u);
    EXPECT_EQ(ev_.fills[0].taker_remaining, 70u);
    EXPECT_TRUE(ev_.accepted);
    EXPECT_EQ(ev_.rested_qty, 70u);
    EXPECT_EQ(book_.bestBid(), 10000);
    EXPECT_EQ(book_.qtyAt(Side::kBuy, 10000), 70u);
    EXPECT_EQ(book_.bestAsk(), kInvalidPrice);
}

TEST_F(OrderBookTest, TimePriorityFillsOldestFirst) {
    add(mk(1, 1, Side::kSell, 10000, 40));  // First in line.
    add(mk(2, 2, Side::kSell, 10000, 40));  // Behind.
    add(mk(3, 3, Side::kBuy, 10000, 60));

    ASSERT_EQ(ev_.fills.size(), 2u);
    EXPECT_EQ(ev_.fills[0].maker_order_id, 1u);  // Oldest maker fills first...
    EXPECT_EQ(ev_.fills[0].qty, 40u);
    EXPECT_EQ(ev_.fills[1].maker_order_id, 2u);  // ...then the next in queue.
    EXPECT_EQ(ev_.fills[1].qty, 20u);
    EXPECT_EQ(ev_.fills[1].maker_remaining, 20u);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10000), 20u);
}

TEST_F(OrderBookTest, PricePrioritySweepsBestLevelsFirst) {
    add(mk(1, 1, Side::kSell, 10200, 10));
    add(mk(2, 1, Side::kSell, 10000, 10));  // Best ask.
    add(mk(3, 1, Side::kSell, 10100, 10));
    add(mk(4, 2, Side::kBuy, 10200, 25));   // Crosses all three.

    ASSERT_EQ(ev_.fills.size(), 3u);
    EXPECT_EQ(ev_.fills[0].price, 10000);  // Best price first.
    EXPECT_EQ(ev_.fills[1].price, 10100);
    EXPECT_EQ(ev_.fills[2].price, 10200);
    EXPECT_EQ(ev_.fills[2].qty, 5u);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10200), 5u);
    EXPECT_EQ(book_.bestAsk(), 10200);
}

TEST_F(OrderBookTest, MarketOrderIgnoresPriceAndNeverRests) {
    add(mk(1, 1, Side::kSell, 10000, 10));
    add(mk(2, 1, Side::kSell, 99999, 10));  // Absurd price still reachable by market order.
    add(mk(3, 2, Side::kBuy, 0, 30, OrderType::kMarket));

    ASSERT_EQ(ev_.fills.size(), 2u);
    EXPECT_EQ(ev_.fills[0].price, 10000);
    EXPECT_EQ(ev_.fills[1].price, 99999);
    // Remainder (10) cancelled, not rested.
    ASSERT_EQ(ev_.cancels.size(), 1u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kIocRemainder);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 10u);
    EXPECT_FALSE(ev_.cancels[0].resting);
    EXPECT_FALSE(ev_.accepted);
    EXPECT_EQ(book_.numOrders(), 0u);
}

TEST_F(OrderBookTest, MarketOrderOnEmptyBookCancelsInFull) {
    add(mk(1, 1, Side::kBuy, 0, 50, OrderType::kMarket));
    EXPECT_TRUE(ev_.fills.empty());
    ASSERT_EQ(ev_.cancels.size(), 1u);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 50u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kIocRemainder);
}

TEST_F(OrderBookTest, IocFillsWhatItCanAndCancelsTheRest) {
    add(mk(1, 1, Side::kSell, 10000, 30));
    add(mk(2, 2, Side::kBuy, 10000, 100, OrderType::kIoc));

    ASSERT_EQ(ev_.fills.size(), 1u);
    EXPECT_EQ(ev_.fills[0].qty, 30u);
    ASSERT_EQ(ev_.cancels.size(), 1u);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 70u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kIocRemainder);
    EXPECT_FALSE(ev_.accepted);
    EXPECT_EQ(book_.numOrders(), 0u);
}

// ---------------------------------------------------------------------------
// Cancel
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, CancelRemovesRestingOrder) {
    add(mk(1, 1, Side::kBuy, 10000, 100));
    add(mk(2, 1, Side::kBuy, 9900, 50));
    cancel(1, 1);

    ASSERT_EQ(ev_.cancels.size(), 1u);
    EXPECT_EQ(ev_.cancels[0].order_id, 1u);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 100u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kUser);
    EXPECT_TRUE(ev_.cancels[0].resting);
    EXPECT_EQ(book_.bestBid(), 9900);  // BBO fell back to the next level.
    EXPECT_EQ(book_.numOrders(), 1u);
}

TEST_F(OrderBookTest, CancelUnknownOrderRejects) {
    cancel(42, 1);
    EXPECT_EQ(ev_.reject, RejectReason::kUnknownOrder);
}

TEST_F(OrderBookTest, CancelByNonOwnerRejects) {
    add(mk(1, 1, Side::kBuy, 10000, 100));
    cancel(1, 2);
    EXPECT_EQ(ev_.reject, RejectReason::kNotOwner);
    EXPECT_EQ(book_.numOrders(), 1u);  // Order untouched.
}

// ---------------------------------------------------------------------------
// Modify: down-size keeps time priority, up-size loses it
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, DownsizeKeepsQueuePriority) {
    add(mk(1, 1, Side::kSell, 10000, 100));  // Front of queue.
    add(mk(2, 2, Side::kSell, 10000, 100));
    update(1, 1, 50);
    EXPECT_TRUE(ev_.modified);
    EXPECT_FALSE(ev_.priority_lost);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10000), 150u);

    add(mk(3, 3, Side::kBuy, 10000, 50));
    ASSERT_EQ(ev_.fills.size(), 1u);
    EXPECT_EQ(ev_.fills[0].maker_order_id, 1u);  // Still first in line.
}

TEST_F(OrderBookTest, UpsizeMovesToBackOfQueue) {
    add(mk(1, 1, Side::kSell, 10000, 100));
    add(mk(2, 2, Side::kSell, 10000, 100));
    update(1, 1, 150);  // More size = new risk: back of the queue.
    EXPECT_TRUE(ev_.modified);
    EXPECT_TRUE(ev_.priority_lost);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10000), 250u);

    add(mk(3, 3, Side::kBuy, 10000, 100));
    ASSERT_EQ(ev_.fills.size(), 1u);
    EXPECT_EQ(ev_.fills[0].maker_order_id, 2u);  // Order 2 now has priority.
}

TEST_F(OrderBookTest, ModifyToZeroCancels) {
    add(mk(1, 1, Side::kBuy, 10000, 100));
    update(1, 1, 0);
    ASSERT_EQ(ev_.cancels.size(), 1u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kUser);
    EXPECT_EQ(book_.numOrders(), 0u);
}

TEST_F(OrderBookTest, ModifyUnknownOrNotOwnerRejects) {
    update(9, 1, 10);
    EXPECT_EQ(ev_.reject, RejectReason::kUnknownOrder);
    add(mk(1, 1, Side::kBuy, 10000, 100));
    update(1, 2, 10);
    EXPECT_EQ(ev_.reject, RejectReason::kNotOwner);
}

// ---------------------------------------------------------------------------
// TTL
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, ExpiredOrderIsCancelledOnSweep) {
    add(mk(1, 1, Side::kBuy, 10000, 100, OrderType::kLimit, kT0 + 500));
    add(mk(2, 1, Side::kBuy, 9900, 100));  // GTC.

    ev_.clear();
    book_.expireTo(kT0 + 499, &ev_);  // Not yet.
    EXPECT_TRUE(ev_.cancels.empty());

    ev_.clear();
    book_.expireTo(kT0 + 500, &ev_);  // Exactly at expiry: gone.
    ASSERT_EQ(ev_.cancels.size(), 1u);
    EXPECT_EQ(ev_.cancels[0].order_id, 1u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kExpired);
    EXPECT_EQ(book_.numOrders(), 1u);
    EXPECT_EQ(book_.bestBid(), 9900);
}

TEST_F(OrderBookTest, ExpiredOrderCannotBeFilled) {
    add(mk(1, 1, Side::kSell, 10000, 100, OrderType::kLimit, kT0 + 500));
    // A crossing order arriving after expiry must not trade with the corpse:
    // add() sweeps TTLs before matching.
    add(mk(2, 2, Side::kBuy, 10000, 100), kT0 + 1000);
    EXPECT_TRUE(ev_.fills.empty());
    ASSERT_EQ(ev_.cancels.size(), 1u);  // The expiry cancel, piggybacked.
    EXPECT_EQ(ev_.cancels[0].order_id, 1u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kExpired);
    EXPECT_TRUE(ev_.accepted);  // The buy rested instead of trading.
    EXPECT_EQ(book_.bestBid(), 10000);
}

TEST_F(OrderBookTest, CancelledOrderExpiryEntryIsIgnored) {
    add(mk(1, 1, Side::kBuy, 10000, 100, OrderType::kLimit, kT0 + 500));
    cancel(1, 1);
    ev_.clear();
    book_.expireTo(kT0 + 1000, &ev_);  // Stale heap entry: no double cancel.
    EXPECT_TRUE(ev_.cancels.empty());
}

// ---------------------------------------------------------------------------
// Self-trade prevention: decrement-and-cancel
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, StpEqualQuantitiesCancelBoth) {
    add(mk(1, 1, Side::kSell, 10000, 100));
    add(mk(2, 1, Side::kBuy, 10000, 100));  // Same client crosses itself.

    EXPECT_TRUE(ev_.fills.empty());  // No trade prints.
    ASSERT_EQ(ev_.cancels.size(), 2u);
    // Taker portion (never rested).
    EXPECT_EQ(ev_.cancels[0].order_id, 2u);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 100u);
    EXPECT_EQ(ev_.cancels[0].reason, CancelReason::kSelfTrade);
    EXPECT_FALSE(ev_.cancels[0].resting);
    // Resting order fully cancelled.
    EXPECT_EQ(ev_.cancels[1].order_id, 1u);
    EXPECT_EQ(ev_.cancels[1].canceled_qty, 100u);
    EXPECT_TRUE(ev_.cancels[1].resting);
    EXPECT_EQ(ev_.cancels[1].remaining_qty, 0u);
    EXPECT_EQ(book_.numOrders(), 0u);
}

TEST_F(OrderBookTest, StpSmallerTakerDecrementsRestingOrder) {
    add(mk(1, 1, Side::kSell, 10000, 100));
    add(mk(2, 1, Side::kBuy, 10000, 30));

    EXPECT_TRUE(ev_.fills.empty());
    ASSERT_EQ(ev_.cancels.size(), 2u);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 30u);   // Taker fully cancelled.
    EXPECT_EQ(ev_.cancels[0].remaining_qty, 0u);
    EXPECT_EQ(ev_.cancels[1].order_id, 1u);        // Resting decremented, keeps its spot.
    EXPECT_EQ(ev_.cancels[1].canceled_qty, 30u);
    EXPECT_EQ(ev_.cancels[1].remaining_qty, 70u);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10000), 70u);
    EXPECT_EQ(book_.numOrders(), 1u);
}

TEST_F(OrderBookTest, StpLargerTakerContinuesToOtherMakers) {
    add(mk(1, 1, Side::kSell, 10000, 30));   // Own order at the front.
    add(mk(2, 2, Side::kSell, 10000, 100));  // Someone else behind.
    add(mk(3, 1, Side::kBuy, 10000, 80));    // Client 1 crosses.

    // STP with own order first (time priority respected: no skipping ahead),
    // then a real fill with client 2 for the remainder.
    ASSERT_EQ(ev_.cancels.size(), 2u);
    EXPECT_EQ(ev_.cancels[0].order_id, 3u);
    EXPECT_EQ(ev_.cancels[0].canceled_qty, 30u);
    EXPECT_EQ(ev_.cancels[0].remaining_qty, 50u);  // Taker keeps its remainder...
    EXPECT_EQ(ev_.cancels[1].order_id, 1u);        // ...own resting order gone.
    ASSERT_EQ(ev_.fills.size(), 1u);
    EXPECT_EQ(ev_.fills[0].maker_order_id, 2u);
    EXPECT_EQ(ev_.fills[0].qty, 50u);
    EXPECT_EQ(ev_.fills[0].maker_remaining, 50u);
    EXPECT_EQ(book_.qtyAt(Side::kSell, 10000), 50u);
}

// ---------------------------------------------------------------------------
// Cancel-on-disconnect
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, DisconnectCancelsOnlyThatClientsOrders) {
    add(mk(1, 1, Side::kBuy, 10000, 10));
    add(mk(2, 1, Side::kSell, 10200, 20));
    add(mk(3, 2, Side::kBuy, 9900, 30));

    ev_.clear();
    const std::size_t n = book_.disconnect(1, kT0, &ev_);
    EXPECT_EQ(n, 2u);
    EXPECT_EQ(ev_.cancels.size(), 2u);
    for (const auto& c : ev_.cancels) {
        EXPECT_EQ(c.client_id, 1u);
        EXPECT_EQ(c.reason, CancelReason::kDisconnect);
    }
    EXPECT_EQ(book_.numOrders(), 1u);
    ASSERT_NE(book_.find(3), nullptr);  // Client 2 untouched.

    ev_.clear();
    EXPECT_EQ(book_.disconnect(99, kT0, &ev_), 0u);  // Unknown client: no-op.
}

// ---------------------------------------------------------------------------
// Capacity
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, PoolExhaustionCancelsRemainderInsteadOfCrashing) {
    OrderBook tiny(0, 2);
    BookEvents ev;
    ev.clear();
    tiny.add(mk(1, 1, Side::kBuy, 10000, 10), kT0, &ev);
    ev.clear();
    tiny.add(mk(2, 1, Side::kBuy, 9900, 10), kT0, &ev);
    ev.clear();
    tiny.add(mk(3, 1, Side::kBuy, 9800, 10), kT0, &ev);  // No slot left.
    EXPECT_FALSE(ev.accepted);
    ASSERT_EQ(ev.cancels.size(), 1u);
    EXPECT_EQ(ev.cancels[0].reason, CancelReason::kPoolExhausted);
    EXPECT_EQ(tiny.numOrders(), 2u);
}

// ---------------------------------------------------------------------------
// Views
// ---------------------------------------------------------------------------

TEST_F(OrderBookTest, DepthReturnsBestFirstWithAggregates) {
    add(mk(1, 1, Side::kBuy, 10000, 10));
    add(mk(2, 2, Side::kBuy, 10000, 15));
    add(mk(3, 1, Side::kBuy, 9900, 5));
    add(mk(4, 1, Side::kSell, 10100, 7));

    const auto bids = book_.depth(Side::kBuy, 10);
    ASSERT_EQ(bids.size(), 2u);
    EXPECT_EQ(bids[0].price, 10000);
    EXPECT_EQ(bids[0].qty, 25u);
    EXPECT_EQ(bids[0].num_orders, 2u);
    EXPECT_EQ(bids[1].price, 9900);

    const auto asks = book_.depth(Side::kSell, 1);
    ASSERT_EQ(asks.size(), 1u);
    EXPECT_EQ(asks[0].price, 10100);

    const std::string s = book_.toString();
    EXPECT_NE(s.find("BID"), std::string::npos);
    EXPECT_NE(s.find("$101.00"), std::string::npos);
}

}  // namespace
