#include "exchange/matcher/matching_engine.h"

#include <memory>
#include <vector>

#include "gtest/gtest.h"

namespace {

using Common::Nanos;
using Common::OrderId;
using Common::Price;
using Common::Qty;
using Common::Side;
using Exchange::CancelReason;
using Exchange::MarketDataPublisher;
using Exchange::MarketUpdate;
using Exchange::MatchingEngine;
using Exchange::OrderRequest;
using Exchange::OrderResponse;
using Exchange::OrderType;
using Exchange::RejectReason;
using Exchange::RequestType;
using Exchange::ResponseType;
using Exchange::UpdateType;

constexpr Nanos kT0 = 1'000'000'000;

class EngineFixture : public ::testing::Test {
   protected:
    static constexpr std::size_t kClients = 3;

    EngineFixture() : requests_(1024), md_feed_(1 << 14), md_(2) {
        for (std::size_t c = 0; c < kClients; ++c) {
            response_queues_.push_back(std::make_unique<MatchingEngine::ResponseQueue>(1 << 12));
        }
        std::vector<MatchingEngine::ResponseQueue*> queue_ptrs;
        for (auto& q : response_queues_) queue_ptrs.push_back(q.get());
        md_.addSubscriber(&md_feed_);
        engine_ = std::make_unique<MatchingEngine>(2, 1024, &requests_, queue_ptrs, &md_);
    }

    static OrderRequest newOrder(OrderId id, Common::ClientId client, Side side, Price price,
                                 Qty qty, OrderType type = OrderType::kLimit,
                                 Common::TickerId ticker = 0, Nanos expiry = 0) {
        OrderRequest r;
        r.type = RequestType::kNew;
        r.order_type = type;
        r.side = side;
        r.client_id = client;
        r.ticker_id = ticker;
        r.order_id = id;
        r.price = price;
        r.qty = qty;
        r.expiry_ns = expiry;
        r.ts_submit = 777;
        return r;
    }

    static OrderRequest cancelOrder(OrderId id, Common::ClientId client,
                                    Common::TickerId ticker = 0) {
        OrderRequest r;
        r.type = RequestType::kCancel;
        r.client_id = client;
        r.ticker_id = ticker;
        r.order_id = id;
        r.ts_submit = 777;
        return r;
    }

    static OrderRequest modifyOrder(OrderId id, Common::ClientId client, Qty new_qty,
                                    Common::TickerId ticker = 0) {
        OrderRequest r;
        r.type = RequestType::kModify;
        r.client_id = client;
        r.ticker_id = ticker;
        r.order_id = id;
        r.qty = new_qty;
        r.ts_submit = 777;
        return r;
    }

    std::vector<OrderResponse> drainResponses(Common::ClientId client) {
        std::vector<OrderResponse> out;
        OrderResponse r;
        while (response_queues_[client]->tryPop(&r)) out.push_back(r);
        return out;
    }

    std::vector<MarketUpdate> drainMd() {
        std::vector<MarketUpdate> out;
        MarketUpdate u;
        while (md_feed_.tryPop(&u)) out.push_back(u);
        return out;
    }

    MatchingEngine::RequestQueue requests_;
    Common::SPSCQueue<MarketUpdate> md_feed_;
    MarketDataPublisher md_;
    std::vector<std::unique_ptr<MatchingEngine::ResponseQueue>> response_queues_;
    std::unique_ptr<MatchingEngine> engine_;
};

TEST_F(EngineFixture, NewOrderIsAcknowledgedAndPublished) {
    engine_->processRequest(newOrder(1, 0, Side::kBuy, 10000, 100), kT0);

    const auto responses = drainResponses(0);
    ASSERT_EQ(responses.size(), 1u);
    EXPECT_EQ(responses[0].type, ResponseType::kAccepted);
    EXPECT_EQ(responses[0].order_id, 1u);
    EXPECT_EQ(responses[0].leaves_qty, 100u);
    EXPECT_EQ(responses[0].ts_submit, 777u);  // Latency stamp echoed back.

    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].type, UpdateType::kAdd);
    EXPECT_EQ(updates[0].seq, 1u);
    EXPECT_EQ(updates[0].order_id, 1u);
    EXPECT_EQ(updates[0].qty, 100u);
}

TEST_F(EngineFixture, TradeNotifiesBothClientsAndPrintsAnonymously) {
    engine_->processRequest(newOrder(1, 0, Side::kSell, 10000, 60), kT0);
    engine_->processRequest(newOrder(2, 1, Side::kBuy, 10000, 100), kT0);

    // Maker (client 0): ACCEPTED then FILLED with nothing left.
    const auto maker = drainResponses(0);
    ASSERT_EQ(maker.size(), 2u);
    EXPECT_EQ(maker[0].type, ResponseType::kAccepted);
    EXPECT_EQ(maker[1].type, ResponseType::kFilled);
    EXPECT_EQ(maker[1].exec_qty, 60u);
    EXPECT_EQ(maker[1].leaves_qty, 0u);
    EXPECT_EQ(maker[1].side, Side::kSell);

    // Taker (client 1): FILLED first, then ACCEPTED for the resting remainder.
    const auto taker = drainResponses(1);
    ASSERT_EQ(taker.size(), 2u);
    EXPECT_EQ(taker[0].type, ResponseType::kFilled);
    EXPECT_EQ(taker[0].exec_qty, 60u);
    EXPECT_EQ(taker[0].leaves_qty, 40u);
    EXPECT_EQ(taker[1].type, ResponseType::kAccepted);
    EXPECT_EQ(taker[1].leaves_qty, 40u);

    // Public feed: ADD (maker), TRADE, ADD (taker remainder) - anonymous, and
    // gap-free sequence numbers.
    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 3u);
    EXPECT_EQ(updates[0].type, UpdateType::kAdd);
    EXPECT_EQ(updates[1].type, UpdateType::kTrade);
    EXPECT_EQ(updates[1].order_id, 1u);  // The resting order that traded.
    EXPECT_EQ(updates[1].qty, 60u);
    EXPECT_EQ(updates[1].side, Side::kBuy);  // Aggressor side.
    EXPECT_EQ(updates[2].type, UpdateType::kAdd);
    EXPECT_EQ(updates[2].qty, 40u);
    for (std::size_t i = 0; i < updates.size(); ++i) EXPECT_EQ(updates[i].seq, i + 1);

    EXPECT_EQ(engine_->stats().trades, 1u);
    EXPECT_EQ(engine_->stats().traded_qty, 60u);
}

TEST_F(EngineFixture, CancelRoundTrip) {
    engine_->processRequest(newOrder(1, 0, Side::kBuy, 10000, 100), kT0);
    engine_->processRequest(cancelOrder(1, 0), kT0);

    const auto responses = drainResponses(0);
    ASSERT_EQ(responses.size(), 2u);
    EXPECT_EQ(responses[1].type, ResponseType::kCanceled);
    EXPECT_EQ(responses[1].exec_qty, 100u);
    EXPECT_EQ(responses[1].cancel_reason, CancelReason::kUser);

    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[1].type, UpdateType::kCancel);
    EXPECT_EQ(updates[1].order_id, 1u);
}

TEST_F(EngineFixture, ModifyRoundTripPublishesAbsoluteQty) {
    engine_->processRequest(newOrder(1, 0, Side::kSell, 10100, 100), kT0);
    engine_->processRequest(modifyOrder(1, 0, 40), kT0);

    const auto responses = drainResponses(0);
    ASSERT_EQ(responses.size(), 2u);
    EXPECT_EQ(responses[1].type, ResponseType::kModified);
    EXPECT_EQ(responses[1].leaves_qty, 40u);
    EXPECT_EQ(responses[1].side, Side::kSell);
    EXPECT_EQ(responses[1].price, 10100);

    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[1].type, UpdateType::kModify);
    EXPECT_EQ(updates[1].qty, 40u);
    EXPECT_EQ(updates[1].price, 10100);
}

TEST_F(EngineFixture, SelfTradePreventionEmitsNoTradePrint) {
    engine_->processRequest(newOrder(1, 0, Side::kSell, 10000, 100), kT0);
    engine_->processRequest(newOrder(2, 0, Side::kBuy, 10000, 100), kT0);

    const auto responses = drainResponses(0);
    ASSERT_EQ(responses.size(), 3u);  // ACCEPTED + two CANCELED (taker + resting).
    EXPECT_EQ(responses[1].type, ResponseType::kCanceled);
    EXPECT_EQ(responses[1].cancel_reason, CancelReason::kSelfTrade);
    EXPECT_EQ(responses[2].type, ResponseType::kCanceled);
    EXPECT_EQ(responses[2].cancel_reason, CancelReason::kSelfTrade);

    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 2u);  // ADD then CANCEL - never a TRADE.
    EXPECT_EQ(updates[1].type, UpdateType::kCancel);
    EXPECT_EQ(engine_->stats().trades, 0u);
}

TEST_F(EngineFixture, UnknownTickerAndDuplicateIdAreRejected) {
    OrderRequest bad = newOrder(1, 0, Side::kBuy, 10000, 10);
    bad.ticker_id = 9;
    engine_->processRequest(bad, kT0);
    auto responses = drainResponses(0);
    ASSERT_EQ(responses.size(), 1u);
    EXPECT_EQ(responses[0].type, ResponseType::kRejected);
    EXPECT_EQ(responses[0].ts_submit, 777u);

    engine_->processRequest(newOrder(5, 0, Side::kBuy, 10000, 10), kT0);
    engine_->processRequest(newOrder(5, 0, Side::kBuy, 9900, 10), kT0);
    responses = drainResponses(0);
    ASSERT_EQ(responses.size(), 2u);
    EXPECT_EQ(responses[1].type, ResponseType::kRejected);
    EXPECT_EQ(responses[1].reject_reason, RejectReason::kDuplicateOrderId);
    EXPECT_EQ(engine_->stats().rejects, 2u);
}

TEST_F(EngineFixture, TtlSweepCancelsExpiredOrdersAcrossBooks) {
    engine_->processRequest(
        newOrder(1, 0, Side::kBuy, 10000, 10, OrderType::kLimit, 0, kT0 + 100), kT0);
    engine_->processRequest(
        newOrder(2, 1, Side::kSell, 10100, 10, OrderType::kLimit, 1, kT0 + 100), kT0);
    (void)drainResponses(0);
    (void)drainResponses(1);
    (void)drainMd();

    engine_->sweepExpired(kT0 + 1000);

    const auto c0 = drainResponses(0);
    ASSERT_EQ(c0.size(), 1u);
    EXPECT_EQ(c0[0].type, ResponseType::kCanceled);
    EXPECT_EQ(c0[0].cancel_reason, CancelReason::kExpired);
    const auto c1 = drainResponses(1);
    ASSERT_EQ(c1.size(), 1u);
    EXPECT_EQ(c1[0].cancel_reason, CancelReason::kExpired);

    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 2u);  // One CANCEL per ticker stream.
    EXPECT_EQ(engine_->stats().ttl_expirations, 2u);
    EXPECT_EQ(engine_->book(0).numOrders(), 0u);
    EXPECT_EQ(engine_->book(1).numOrders(), 0u);
}

TEST_F(EngineFixture, TickersHaveIndependentBooksAndSequences) {
    engine_->processRequest(newOrder(1, 0, Side::kBuy, 10000, 10, OrderType::kLimit, 0), kT0);
    engine_->processRequest(newOrder(2, 1, Side::kBuy, 20000, 10, OrderType::kLimit, 1), kT0);

    EXPECT_EQ(engine_->book(0).bestBid(), 10000);
    EXPECT_EQ(engine_->book(1).bestBid(), 20000);

    const auto updates = drainMd();
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[0].ticker_id, 0u);
    EXPECT_EQ(updates[0].seq, 1u);
    EXPECT_EQ(updates[1].ticker_id, 1u);
    EXPECT_EQ(updates[1].seq, 1u);  // Per-ticker sequences both start at 1.
}

}  // namespace
