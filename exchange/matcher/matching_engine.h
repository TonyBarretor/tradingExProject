#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "common/lf_queue.h"
#include "common/types.h"
#include "exchange/market_data/market_data_publisher.h"
#include "exchange/matcher/order_book.h"
#include "exchange/order_server/order_messages.h"

namespace Exchange {

struct MatchingEngineStats {
    std::uint64_t requests = 0;
    std::uint64_t news = 0;
    std::uint64_t cancels = 0;
    std::uint64_t modifies = 0;
    std::uint64_t rejects = 0;
    std::uint64_t trades = 0;          ///< Number of executions (fill prints).
    std::uint64_t traded_qty = 0;      ///< Total shares traded.
    std::uint64_t ttl_expirations = 0;
    std::uint64_t response_drops = 0;  ///< Responses lost to a full client queue.
};

/// The heart of the exchange: consumes the order-entry stream, mutates the
/// books, and emits private responses plus the public market-data feed.
///
/// Threading model (Workshop 5/6): the engine is a *single* thread that owns
/// every book outright. All client threads funnel requests through one MPSC
/// lock-free queue; the engine fans results out through per-client SPSC
/// queues. So the only synchronization in the whole exchange is inside the
/// queues - the matching logic itself needs no locks at all.
///
/// Why not a read-write lock on the book instead? Quiz answer from Workshop 6:
/// readers would starve the writer (or vice versa), lock handoff is not FIFO
/// so fairness across clients dies, and every client blocks whenever the
/// writer is in. Serializing through one thread gives determinism (a total
/// order of requests = reproducible book) and bounded latency; consumers get
/// their own snapshot of events via the feed instead of reading shared state.
class MatchingEngine {
   public:
    using RequestQueue = Common::MPSCQueue<OrderRequest>;
    using ResponseQueue = Common::SPSCQueue<OrderResponse>;

    /// `response_queues[client_id]` is that client's private response stream.
    MatchingEngine(std::size_t num_tickers, std::size_t max_orders_per_ticker,
                   RequestQueue* requests, std::vector<ResponseQueue*> response_queues,
                   MarketDataPublisher* md_publisher);

    /// Thread entry point: drain requests, sweep TTLs when idle, until `stop`
    /// becomes true. (Cooperative cancellation via an atomic flag - the same
    /// pattern std::jthread's stop_token automates, spelled out portably
    /// because Apple's libc++ still ships jthread/stop_token as experimental.)
    void run(const std::atomic<bool>& stop);

    /// Apply one request synchronously (also the unit-test entry point -
    /// tests drive the engine deterministically without threads).
    void processRequest(const OrderRequest& request, Common::Nanos now);

    /// Cancel TTL-expired orders across all books.
    void sweepExpired(Common::Nanos now);

    [[nodiscard]] const OrderBook& book(Common::TickerId ticker) const { return *books_[ticker]; }
    [[nodiscard]] const MatchingEngineStats& stats() const noexcept { return stats_; }

   private:
    void emitFillsAndCancels(Common::TickerId ticker);  ///< Translate ev_ -> md + responses.
    void emitRequestOutcome(const OrderRequest& request);
    void sendResponse(Common::ClientId client, const OrderResponse& response);

    std::vector<std::unique_ptr<OrderBook>> books_;  ///< Indexed by TickerId.
    RequestQueue* requests_;
    std::vector<ResponseQueue*> response_queues_;    ///< Indexed by ClientId.
    MarketDataPublisher* md_;
    BookEvents ev_;  ///< Reused across requests: no allocation in steady state.
    MatchingEngineStats stats_;

    /// Context of the request currently being processed, used to echo the
    /// latency stamp only onto the *requester's* responses (a maker being
    /// filled by someone else's order gets ts 0 - that fill is not a
    /// round-trip of any request the maker just sent).
    Common::ClientId cur_client_ = Common::kInvalidClientId;
    std::uint64_t cur_ts_ = 0;
};

}  // namespace Exchange
