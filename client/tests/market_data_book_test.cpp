#include "client/market_data_book.h"

#include <memory>
#include <random>
#include <vector>

#include "exchange/matcher/matching_engine.h"
#include "gtest/gtest.h"

namespace {

using Common::Nanos;
using Common::OrderId;
using Common::Price;
using Common::Qty;
using Common::Side;
using Common::TickerId;
using Exchange::MarketDataPublisher;
using Exchange::MarketUpdate;
using Exchange::MatchingEngine;
using Exchange::OrderRequest;
using Exchange::OrderType;
using Exchange::RequestType;
using Exchange::UpdateType;
using Trading::MarketDataBook;

constexpr Nanos kT0 = 1'000'000'000;

MarketUpdate mkUpdate(Common::Seq seq, UpdateType type, OrderId id, Side side, Price price,
                      Qty qty) {
    MarketUpdate u;
    u.seq = seq;
    u.type = type;
    u.side = side;
    u.ticker_id = 0;
    u.order_id = id;
    u.price = price;
    u.qty = qty;
    return u;
}

// ---------------------------------------------------------------------------
// Direct message-application semantics
// ---------------------------------------------------------------------------

TEST(MarketDataBook, RebuildsAggregatesFromOrderByOrderFeed) {
    MarketDataBook book(0);
    book.apply(mkUpdate(1, UpdateType::kAdd, 1, Side::kBuy, 10000, 100));
    book.apply(mkUpdate(2, UpdateType::kAdd, 2, Side::kBuy, 10000, 50));
    book.apply(mkUpdate(3, UpdateType::kAdd, 3, Side::kSell, 10100, 70));

    EXPECT_EQ(book.bestBid(), 10000);
    EXPECT_EQ(book.bestAsk(), 10100);
    EXPECT_EQ(book.qtyAt(Side::kBuy, 10000), 150u);
    EXPECT_EQ(book.numOrders(), 3u);

    // A trade against order 1 shrinks it; the level aggregate follows.
    book.apply(mkUpdate(4, UpdateType::kTrade, 1, Side::kSell, 10000, 30));
    EXPECT_EQ(book.qtyAt(Side::kBuy, 10000), 120u);

    // Trading order 1 to zero removes it.
    book.apply(mkUpdate(5, UpdateType::kTrade, 1, Side::kSell, 10000, 70));
    EXPECT_EQ(book.qtyAt(Side::kBuy, 10000), 50u);
    EXPECT_EQ(book.numOrders(), 2u);

    // Modify is an absolute quantity.
    book.apply(mkUpdate(6, UpdateType::kModify, 2, Side::kBuy, 10000, 10));
    EXPECT_EQ(book.qtyAt(Side::kBuy, 10000), 10u);

    // Cancel removes the order and (here) the whole level.
    book.apply(mkUpdate(7, UpdateType::kCancel, 2, Side::kBuy, 10000, 10));
    EXPECT_EQ(book.bestBid(), Common::kInvalidPrice);
    EXPECT_EQ(book.numOrders(), 1u);
    EXPECT_EQ(book.seqGaps(), 0u);
    EXPECT_EQ(book.unknownOrders(), 0u);
}

TEST(MarketDataBook, DetectsSequenceGaps) {
    MarketDataBook book(0);
    book.apply(mkUpdate(1, UpdateType::kAdd, 1, Side::kBuy, 10000, 100));
    book.apply(mkUpdate(3, UpdateType::kAdd, 2, Side::kBuy, 9900, 100));  // Seq 2 lost.
    EXPECT_EQ(book.seqGaps(), 1u);
    book.apply(mkUpdate(4, UpdateType::kAdd, 3, Side::kBuy, 9800, 100));  // Resynced.
    EXPECT_EQ(book.seqGaps(), 1u);
}

// ---------------------------------------------------------------------------
// End-to-end: replica built from the live feed == the engine's actual book
// ---------------------------------------------------------------------------
//
// This is the Workshop 6 contract: the exchange publishes only events, and a
// subscriber applying them in order reconstructs the book *exactly*. We drive
// the whole pipeline (engine -> publisher -> SPSC queue -> client book) with
// a randomized workload including partial fills, IOC/market orders, STP,
// modifies, TTL expiry and disconnects, then require byte-equal depth.

class FeedEquivalenceTest : public ::testing::Test {
   protected:
    static constexpr std::size_t kTickers = 2;
    static constexpr std::size_t kClients = 3;

    FeedEquivalenceTest() : requests_(1024), md_feed_(1 << 18), md_(kTickers) {
        for (std::size_t c = 0; c < kClients; ++c) {
            response_queues_.push_back(std::make_unique<MatchingEngine::ResponseQueue>(1 << 16));
        }
        std::vector<MatchingEngine::ResponseQueue*> queue_ptrs;
        for (auto& q : response_queues_) queue_ptrs.push_back(q.get());
        md_.addSubscriber(&md_feed_);
        engine_ = std::make_unique<MatchingEngine>(kTickers, 1 << 15, &requests_, queue_ptrs, &md_);
        for (std::size_t t = 0; t < kTickers; ++t) {
            replicas_.emplace_back(static_cast<TickerId>(t));
        }
    }

    void drainFeedIntoReplicas() {
        MarketUpdate u;
        while (md_feed_.tryPop(&u)) replicas_[u.ticker_id].apply(u);
    }

    void drainAndDiscardResponses() {
        Exchange::OrderResponse r;
        for (auto& q : response_queues_) {
            while (q->tryPop(&r)) {
            }
        }
    }

    void expectReplicaMatchesEngine() {
        for (std::size_t t = 0; t < kTickers; ++t) {
            const auto& engine_book = engine_->book(static_cast<TickerId>(t));
            const auto& replica = replicas_[t];
            ASSERT_EQ(replica.numOrders(), engine_book.numOrders()) << "ticker " << t;
            for (const Side side : {Side::kBuy, Side::kSell}) {
                const auto expect = engine_book.depth(side, 100000);
                const auto got = replica.depth(side, 100000);
                ASSERT_EQ(got.size(), expect.size()) << "ticker " << t;
                for (std::size_t i = 0; i < expect.size(); ++i) {
                    ASSERT_EQ(got[i].price, expect[i].price) << "ticker " << t;
                    ASSERT_EQ(got[i].qty, expect[i].qty) << "ticker " << t;
                    ASSERT_EQ(got[i].num_orders, expect[i].num_orders) << "ticker " << t;
                }
            }
        }
    }

    MatchingEngine::RequestQueue requests_;
    Common::SPSCQueue<MarketUpdate> md_feed_;
    MarketDataPublisher md_;
    std::vector<std::unique_ptr<MatchingEngine::ResponseQueue>> response_queues_;
    std::unique_ptr<MatchingEngine> engine_;
    std::vector<MarketDataBook> replicas_;
};

TEST_F(FeedEquivalenceTest, ReplicaTracksEngineThroughRandomizedWorkload) {
    constexpr int kSteps = 30000;
    std::mt19937 rng(13);
    std::vector<std::pair<OrderId, Common::ClientId>> issued;
    OrderId next_id = 1;
    Nanos now = kT0;

    for (int step = 0; step < kSteps; ++step) {
        now += static_cast<Nanos>(rng() % 2000);
        const std::uint32_t roll = rng() % 100;
        OrderRequest r;
        r.ts_submit = 1;

        if (roll < 60 || issued.empty()) {
            r.type = RequestType::kNew;
            r.client_id = rng() % kClients;
            r.ticker_id = rng() % kTickers;
            r.order_id = next_id;
            r.side = (rng() % 2 == 0) ? Side::kBuy : Side::kSell;
            const std::uint32_t type_roll = rng() % 100;
            r.order_type = OrderType::kLimit;
            if (type_roll < 8) r.order_type = OrderType::kMarket;
            else if (type_roll < 20) r.order_type = OrderType::kIoc;
            r.price = r.order_type == OrderType::kMarket
                          ? 0
                          : 9000 + static_cast<Price>(rng() % 2000);
            r.qty = 1 + (rng() % 200);
            if (r.order_type == OrderType::kLimit && rng() % 12 == 0) {
                r.expiry_ns = now + static_cast<Nanos>(1 + rng() % 40000);
            }
            issued.emplace_back(next_id, r.client_id);
            ++next_id;
        } else if (roll < 80) {
            const auto& [id, owner] = issued[rng() % issued.size()];
            r.type = RequestType::kCancel;
            r.order_id = id;
            r.client_id = owner;
            r.ticker_id = rng() % kTickers;  // May be the wrong book: reject, fine.
        } else if (roll < 95) {
            const auto& [id, owner] = issued[rng() % issued.size()];
            r.type = RequestType::kModify;
            r.order_id = id;
            r.client_id = owner;
            r.ticker_id = rng() % kTickers;
            r.qty = rng() % 250;
        } else {
            now += static_cast<Nanos>(rng() % 60000);
            engine_->sweepExpired(now);
            drainFeedIntoReplicas();
            drainAndDiscardResponses();
            continue;
        }

        engine_->processRequest(r, now);
        if (step % 64 == 0) {
            drainFeedIntoReplicas();
            drainAndDiscardResponses();
        }
        if (step % 5000 == 0) {
            drainFeedIntoReplicas();
            expectReplicaMatchesEngine();
        }
    }

    drainFeedIntoReplicas();
    drainAndDiscardResponses();
    expectReplicaMatchesEngine();
    for (const auto& replica : replicas_) {
        EXPECT_EQ(replica.seqGaps(), 0u);
        EXPECT_EQ(replica.unknownOrders(), 0u);
    }
    EXPECT_GT(engine_->stats().trades, 100u);  // The workload actually traded.
    EXPECT_EQ(md_.totalDrops(), 0u);           // Queue was sized for the run.
}

}  // namespace
