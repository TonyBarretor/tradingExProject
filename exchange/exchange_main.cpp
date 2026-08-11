// The whole exchange, running: one matching-engine thread, N simulated client
// threads, lock-free queues between them (Workshop 5/6 homework).
//
//   client threads ──MPSC──▶ matching engine ──SPSC──▶ per-client responses
//        ▲                        │
//        └────────SPSC────────────┘  per-client market-data feeds
//
// Each client fires randomized order flow (limit/IOC/market, cancels,
// modifies, TTLs), consumes its private responses, and rebuilds the public
// book from its market-data feed. On shutdown (timer or Ctrl-C/SIGINT) the
// simulation *verifies itself*: every client's rebuilt book must match the
// engine's book exactly, sequence numbers must be gap-free, and bought
// quantity must equal sold quantity. The binary exits non-zero on any
// violation, so a full run doubles as an integration test.
//
// Usage: exchange_main [num_clients] [run_seconds] [num_tickers]

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "client/market_data_book.h"
#include "common/lf_queue.h"
#include "common/perf_utils.h"
#include "common/types.h"
#include "exchange/market_data/market_data_publisher.h"
#include "exchange/matcher/matching_engine.h"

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
using Exchange::OrderResponse;
using Exchange::OrderType;
using Exchange::RequestType;
using Exchange::ResponseType;

std::atomic<bool> g_stop{false};

void onSignal(int) { g_stop.store(true, std::memory_order_relaxed); }

[[nodiscard]] Nanos nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Measure how many rdtsc ticks elapse per nanosecond so latency stamps can be
/// reported in wall-clock units. (The counter's rate is fixed but
/// machine-specific: CPU base clock on x86, a fixed system counter on ARM.)
[[nodiscard]] double calibrateTicksPerNs() {
    const auto t0 = nowNs();
    const auto c0 = Common::rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto t1 = nowNs();
    const auto c1 = Common::rdtsc();
    return static_cast<double>(c1 - c0) / static_cast<double>(t1 - t0);
}

struct ClientStats {
    std::uint64_t sent = 0;
    std::uint64_t backpressure = 0;  ///< Request-queue-full events.
    std::uint64_t acks = 0;
    std::uint64_t fills = 0;
    std::uint64_t buy_exec_qty = 0;
    std::uint64_t sell_exec_qty = 0;
    std::uint64_t canceled = 0;
    std::uint64_t modified = 0;
    std::uint64_t rejected = 0;
    std::vector<std::uint64_t> latency_ticks;  ///< Submit -> first response, rdtsc ticks.
};

/// One simulated market participant: a thread with its own RNG, its own view
/// of the market (rebuilt from the feed), and randomized order flow.
struct SimClient {
    Common::ClientId id = 0;
    std::size_t num_tickers = 1;
    MatchingEngine::RequestQueue* requests = nullptr;
    std::unique_ptr<Common::SPSCQueue<OrderResponse>> responses;
    std::unique_ptr<Common::SPSCQueue<MarketUpdate>> md_feed;
    std::vector<Trading::MarketDataBook> replicas;  ///< One per ticker.
    ClientStats stats;

    std::mt19937 rng;
    std::vector<std::pair<OrderId, TickerId>> live;  ///< Orders believed resting.
    OrderId next_seq = 1;
    std::uint64_t last_latency_ts = 0;

    void drainQueues() {
        OrderResponse response;
        while (responses->tryPop(&response)) {
            // Latency: first response to each request carries its rdtsc stamp.
            if (response.ts_submit != 0 && response.ts_submit != last_latency_ts) {
                last_latency_ts = response.ts_submit;
                stats.latency_ticks.push_back(Common::rdtsc() - response.ts_submit);
            }
            switch (response.type) {
                case ResponseType::kAccepted:
                    ++stats.acks;
                    live.emplace_back(response.order_id, response.ticker_id);
                    break;
                case ResponseType::kFilled:
                    ++stats.fills;
                    if (response.side == Side::kBuy) stats.buy_exec_qty += response.exec_qty;
                    else stats.sell_exec_qty += response.exec_qty;
                    if (response.leaves_qty == 0) forget(response.order_id);
                    break;
                case ResponseType::kCanceled:
                    ++stats.canceled;
                    if (response.leaves_qty == 0) forget(response.order_id);
                    break;
                case ResponseType::kModified:
                    ++stats.modified;
                    break;
                case ResponseType::kRejected:
                    ++stats.rejected;
                    break;
            }
        }
        MarketUpdate update;
        while (md_feed->tryPop(&update)) replicas[update.ticker_id].apply(update);
    }

    void forget(OrderId order_id) {
        for (auto& entry : live) {
            if (entry.first == order_id) {
                entry = live.back();
                live.pop_back();
                return;
            }
        }
    }

    void sendRandomRequest() {
        OrderRequest r;
        r.client_id = id;
        const std::uint32_t roll = rng() % 100;
        if (roll < 60 || live.empty()) {
            r.type = RequestType::kNew;
            r.ticker_id = static_cast<TickerId>(rng() % num_tickers);
            r.order_id = (static_cast<OrderId>(id) + 1) << 40 | next_seq++;
            r.side = (rng() % 2 == 0) ? Side::kBuy : Side::kSell;
            const std::uint32_t type_roll = rng() % 100;
            r.order_type = OrderType::kLimit;
            if (type_roll < 8) r.order_type = OrderType::kMarket;
            else if (type_roll < 20) r.order_type = OrderType::kIoc;
            // Prices random-walk around $100.00 so both sides keep meeting.
            r.price = r.order_type == OrderType::kMarket
                          ? 0
                          : 10000 + static_cast<Price>(rng() % 200) - 100;
            r.qty = 1 + (rng() % 100);
            if (r.order_type == OrderType::kLimit && rng() % 10 == 0) {
                r.expiry_ns = nowNs() + 1'000'000 + static_cast<Nanos>(rng() % 100'000'000);
            }
        } else if (roll < 85) {
            const auto& [order_id, ticker] = live[rng() % live.size()];
            r.type = RequestType::kCancel;
            r.order_id = order_id;
            r.ticker_id = ticker;
        } else {
            const auto& [order_id, ticker] = live[rng() % live.size()];
            r.type = RequestType::kModify;
            r.order_id = order_id;
            r.ticker_id = ticker;
            r.qty = 1 + (rng() % 150);
        }
        r.ts_submit = Common::rdtsc();
        if (requests->tryPush(r)) ++stats.sent;
        else ++stats.backpressure;
    }

    void run(const std::atomic<bool>& stop) {
        rng.seed(id * 7919 + 17);
        while (!stop.load(std::memory_order_relaxed)) {
            drainQueues();
            sendRandomRequest();
            // Pace the flow so the run is a simulation, not a saturation test.
            std::this_thread::sleep_for(std::chrono::microseconds(30 + rng() % 120));
        }
    }
};

[[nodiscard]] std::uint64_t percentile(std::vector<std::uint64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    const auto idx = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1));
    return sorted[idx];
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t num_clients = argc > 1 ? std::strtoul(argv[1], nullptr, 10) : 4;
    const std::size_t run_seconds = argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 5;
    const std::size_t num_tickers = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 2;

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    std::fputs(std::format("cpp-trading-exchange | {} clients, {} tickers, {}s (Ctrl-C stops early)\n",
                           num_clients, num_tickers, run_seconds)
                   .c_str(),
               stdout);
    const double ticks_per_ns = calibrateTicksPerNs();

    // --- Wire the exchange -------------------------------------------------
    MatchingEngine::RequestQueue requests(1 << 16);
    MarketDataPublisher publisher(num_tickers);
    std::vector<std::unique_ptr<SimClient>> clients;
    std::vector<MatchingEngine::ResponseQueue*> response_queues;
    for (std::size_t c = 0; c < num_clients; ++c) {
        auto client = std::make_unique<SimClient>();
        client->id = static_cast<Common::ClientId>(c);
        client->num_tickers = num_tickers;
        client->requests = &requests;
        client->responses = std::make_unique<Common::SPSCQueue<OrderResponse>>(1 << 16);
        client->md_feed = std::make_unique<Common::SPSCQueue<MarketUpdate>>(1 << 18);
        for (std::size_t t = 0; t < num_tickers; ++t) {
            client->replicas.emplace_back(static_cast<TickerId>(t));
        }
        response_queues.push_back(client->responses.get());
        publisher.addSubscriber(client->md_feed.get());
        clients.push_back(std::move(client));
    }
    MatchingEngine engine(num_tickers, 1 << 17, &requests, response_queues, &publisher);

    // --- Run ---------------------------------------------------------------
    // Cooperative cancellation via atomic flags + explicit join. std::jthread
    // with a stop_token (Workshop 5) is the tidier C++20 spelling of exactly
    // this pattern, but Apple's libc++ still gates jthread/stop_token behind
    // -fexperimental-library, so we spell it out portably.
    std::atomic<bool> engine_stop{false};
    std::atomic<bool> clients_stop{false};
    std::thread engine_thread([&engine, &engine_stop] { engine.run(engine_stop); });
    std::vector<std::thread> client_threads;
    client_threads.reserve(num_clients);
    for (auto& client : clients) {
        client_threads.emplace_back(
            [&client, &clients_stop] { client->run(clients_stop); });
    }

    const auto t_start = std::chrono::steady_clock::now();
    std::size_t last_printed_sec = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto elapsed = std::chrono::steady_clock::now() - t_start;
        const auto sec = static_cast<std::size_t>(
            std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
        if (sec >= run_seconds) break;
        if (sec > last_printed_sec) {
            last_printed_sec = sec;
            const auto& s = engine.stats();
            const auto& book = engine.book(0);
            std::fputs(std::format("[t+{:>2}s] requests={} trades={} traded_qty={} | T0 bbo {} / {} | md_published={}\n",
                                   sec, s.requests, s.trades, s.traded_qty,
                                   Common::priceToString(book.bestBid()),
                                   Common::priceToString(book.bestAsk()), publisher.published())
                           .c_str(),
                       stdout);
        }
    }

    // --- Shutdown: clients first, engine drains the tail, then everything
    // is single-threaded and we can verify. -------------------------------
    clients_stop.store(true, std::memory_order_relaxed);
    for (auto& t : client_threads) t.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // Engine drains the queue.
    engine_stop.store(true, std::memory_order_relaxed);
    engine_thread.join();
    for (auto& client : clients) client->drainQueues();  // Tail of both feeds.

    // --- Report ------------------------------------------------------------
    const auto& s = engine.stats();
    std::fputs("\n================ FINAL REPORT ================\n", stdout);
    std::fputs(std::format("engine   : requests={} news={} cancels={} modifies={} rejects={}\n",
                           s.requests, s.news, s.cancels, s.modifies, s.rejects)
                   .c_str(),
               stdout);
    std::fputs(std::format("matching : trades={} traded_qty={} ttl_expirations={}\n", s.trades,
                           s.traded_qty, s.ttl_expirations)
                   .c_str(),
               stdout);
    std::fputs(std::format("md feed  : published={} dropped={} | response_drops={}\n",
                           publisher.published(), publisher.totalDrops(), s.response_drops)
                   .c_str(),
               stdout);
    for (std::size_t t = 0; t < num_tickers; ++t) {
        std::fputs(engine.book(static_cast<TickerId>(t)).toString(3).c_str(), stdout);
    }

    std::vector<std::uint64_t> all_latencies;
    std::uint64_t total_buy = 0;
    std::uint64_t total_sell = 0;
    for (const auto& client : clients) {
        const auto& cs = client->stats;
        total_buy += cs.buy_exec_qty;
        total_sell += cs.sell_exec_qty;
        all_latencies.insert(all_latencies.end(), cs.latency_ticks.begin(),
                             cs.latency_ticks.end());
        std::fputs(std::format("client {} : sent={} acks={} fills={} canceled={} modified={} rejected={} backpressure={}\n",
                               client->id, cs.sent, cs.acks, cs.fills, cs.canceled, cs.modified,
                               cs.rejected, cs.backpressure)
                       .c_str(),
                   stdout);
    }
    std::sort(all_latencies.begin(), all_latencies.end());
    const auto to_us = [ticks_per_ns](std::uint64_t ticks) {
        return static_cast<double>(ticks) / ticks_per_ns / 1000.0;
    };
    if (!all_latencies.empty()) {
        std::fputs(std::format("latency  : order->response over {} samples: p50={:.1f}us p90={:.1f}us p99={:.1f}us max={:.1f}us\n",
                               all_latencies.size(), to_us(percentile(all_latencies, 0.50)),
                               to_us(percentile(all_latencies, 0.90)),
                               to_us(percentile(all_latencies, 0.99)),
                               to_us(all_latencies.back()))
                       .c_str(),
                   stdout);
    }

    // --- Self-verification -------------------------------------------------
    bool ok = true;

    // 1. Conservation: every execution reported a buy and a sell of equal size.
    if (total_buy != s.traded_qty || total_sell != s.traded_qty) {
        ok = false;
        std::fputs(std::format("FAIL conservation: buy_exec={} sell_exec={} traded={}\n",
                               total_buy, total_sell, s.traded_qty)
                       .c_str(),
               stdout);
    }

    // 2. Every client rebuilt the exact book from the public feed alone.
    const bool feed_intact = publisher.totalDrops() == 0;
    for (const auto& client : clients) {
        for (std::size_t t = 0; t < num_tickers; ++t) {
            const auto& replica = client->replicas[t];
            if (replica.seqGaps() != 0 || replica.unknownOrders() != 0) {
                ok = false;
                std::fputs(std::format("FAIL client {} ticker {}: seq_gaps={} unknown_orders={}\n",
                                       client->id, t, replica.seqGaps(), replica.unknownOrders())
                               .c_str(),
                           stdout);
            }
            if (!feed_intact) continue;  // Dropped feed cannot promise equality.
            const auto& engine_book = engine.book(static_cast<TickerId>(t));
            for (const Side side : {Side::kBuy, Side::kSell}) {
                const auto expect = engine_book.depth(side, 1u << 20);
                const auto got = replica.depth(side, 1u << 20);
                if (expect.size() != got.size() ||
                    !std::equal(expect.begin(), expect.end(), got.begin())) {
                    ok = false;
                    std::fputs(std::format("FAIL client {} ticker {}: rebuilt book != engine book\n",
                                           client->id, t)
                                   .c_str(),
                               stdout);
                    break;
                }
            }
        }
    }

    std::fputs(ok ? "VERIFY: PASS - all client replicas match the engine book, flow conserved\n"
                  : "VERIFY: FAIL\n",
               stdout);
    return ok ? 0 : 1;
}
