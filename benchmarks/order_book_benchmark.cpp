// Benchmark: sorted-map order book vs tick-indexed array order book.
//
// Runs identical randomized op streams (generated once per workload, replayed
// into each implementation) and reports per-operation latency measured with
// rdtsc, plus throughput. Three workloads isolate the paths that matter:
//
//   insert : non-crossing limit orders only - the pure "rest an order" path
//   mixed  : adds + cancels + modifies of live orders - the maintenance path
//   match  : tightly crossing flow - the matching/execution path
//
// The two books also cross-check each other: both must produce identical fill
// and cancel counts for the same stream (a lightweight echo of the full
// differential test in exchange/matcher/tests).
//
// Build & run:  bazel run --config=opt //benchmarks:order_book_benchmark
// (Run the opt config - fastbuild numbers are meaningless.)

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <format>
#include <random>
#include <string>
#include <vector>

#include "common/perf_utils.h"
#include "common/types.h"
#include "exchange/matcher/array_order_book.h"
#include "exchange/matcher/order_book.h"

namespace {

using Common::Nanos;
using Common::OrderId;
using Common::Price;
using Common::Qty;
using Common::Side;
using Exchange::ArrayOrderBook;
using Exchange::BookEvents;
using Exchange::NewOrder;
using Exchange::OrderBook;
using Exchange::OrderType;

constexpr Price kBase = 5000;
constexpr std::size_t kTicks = 10000;   // Band [5000, 15000), mid = 10000.
constexpr Price kMid = 10000;
constexpr std::size_t kPoolSize = 1 << 18;
constexpr Nanos kT0 = 1'000'000'000;

struct Op {
    enum class Kind : std::uint8_t { kAdd, kCancel, kModify } kind = Kind::kAdd;
    OrderId order_id = 0;
    Common::ClientId client = 1;
    Side side = Side::kBuy;
    Price price = 0;
    Qty qty = 0;
    OrderType type = OrderType::kLimit;
};

/// Deterministic op streams; both books replay the exact same one.
std::vector<Op> generate(const std::string& workload, std::size_t count, std::uint32_t seed) {
    std::vector<Op> ops;
    ops.reserve(count);
    std::mt19937 rng(seed);
    std::vector<OrderId> live;
    OrderId next_id = 1;

    for (std::size_t i = 0; i < count; ++i) {
        Op op;
        const std::uint32_t roll = rng() % 100;
        if (workload == "insert") {
            // Never crosses: bids strictly below mid, asks strictly above.
            op.kind = Op::Kind::kAdd;
            op.side = (rng() % 2 == 0) ? Side::kBuy : Side::kSell;
            const Price offset = 1 + static_cast<Price>(rng() % 2000);
            op.price = op.side == Side::kBuy ? kMid - offset : kMid + offset;
        } else if (workload == "mixed") {
            if (roll < 45 || live.empty()) {
                op.kind = Op::Kind::kAdd;
                op.side = (rng() % 2 == 0) ? Side::kBuy : Side::kSell;
                const Price offset = 1 + static_cast<Price>(rng() % 500);
                op.price = op.side == Side::kBuy ? kMid - offset : kMid + offset;
            } else if (roll < 80) {
                op.kind = Op::Kind::kCancel;
                op.order_id = live[rng() % live.size()];
            } else {
                op.kind = Op::Kind::kModify;
                op.order_id = live[rng() % live.size()];
                op.qty = 1 + (rng() % 150);
            }
        } else {  // "match": both sides land on top of each other around mid.
            op.kind = Op::Kind::kAdd;
            op.side = (rng() % 2 == 0) ? Side::kBuy : Side::kSell;
            op.price = kMid + static_cast<Price>(rng() % 10) - 5;
            // Alternate clients so self-trade prevention rarely bites.
            op.client = 1 + static_cast<Common::ClientId>(i % 2);
        }
        if (op.kind == Op::Kind::kAdd) {
            op.order_id = next_id++;
            op.qty = 1 + (rng() % 100);
            live.push_back(op.order_id);
            if (live.size() > 4096) {  // Keep the live set bounded & realistic.
                live[rng() % live.size()] = live.back();
                live.pop_back();
            }
        }
        ops.push_back(op);
    }
    return ops;
}

struct RunResult {
    std::uint64_t fills = 0;
    std::uint64_t cancels = 0;
    std::uint64_t total_ticks = 0;
    std::vector<std::uint64_t> samples;
};

template <typename Book>
RunResult replay(Book& book, const std::vector<Op>& ops) {
    RunResult result;
    result.samples.reserve(ops.size());
    BookEvents ev;
    for (const Op& op : ops) {
        ev.clear();
        const auto start = Common::rdtsc();
        switch (op.kind) {
            case Op::Kind::kAdd: {
                NewOrder n;
                n.order_id = op.order_id;
                n.client_id = op.client;
                n.side = op.side;
                n.price = op.price;
                n.qty = op.qty;
                n.type = op.type;
                book.add(n, kT0, &ev);
                break;
            }
            case Op::Kind::kCancel:
                book.cancel(op.order_id, op.client, kT0, &ev);
                break;
            case Op::Kind::kModify:
                book.update(op.order_id, op.client, op.qty, kT0, &ev);
                break;
        }
        const auto ticks = Common::rdtsc() - start;
        result.total_ticks += ticks;
        result.samples.push_back(ticks);
        result.fills += ev.fills.size();
        result.cancels += ev.cancels.size();
    }
    return result;
}

std::uint64_t percentile(std::vector<std::uint64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    return sorted[static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1))];
}

void report(const std::string& workload, const std::string& impl, RunResult& result) {
    std::sort(result.samples.begin(), result.samples.end());
    const double mean =
        static_cast<double>(result.total_ticks) / static_cast<double>(result.samples.size());
    std::fputs(std::format("{:<8} {:<16} ops={:<8} fills={:<8} mean={:<8.0f} p50={:<7} p99={:<8} max={}\n",
                           workload, impl, result.samples.size(), result.fills, mean,
                           percentile(result.samples, 0.50), percentile(result.samples, 0.99),
                           result.samples.back())
                   .c_str(),
               stdout);
}

}  // namespace

int main() {
    constexpr std::size_t kOps = 300'000;
    std::fputs("Order book benchmark - per-op latency in rdtsc ticks (lower is better)\n", stdout);
    std::fputs("Run with --config=opt or the numbers are meaningless.\n\n", stdout);

    for (const std::string workload : {"insert", "mixed", "match"}) {
        const auto ops = generate(workload, kOps, 42);

        OrderBook map_book(0, kPoolSize);
        auto map_result = replay(map_book, ops);

        ArrayOrderBook array_book(0, kBase, kTicks, kPoolSize);
        auto array_result = replay(array_book, ops);

        // The implementations must agree on what happened, or the numbers
        // compare different work.
        if (map_result.fills != array_result.fills ||
            map_result.cancels != array_result.cancels) {
            std::fputs(std::format("ERROR: divergence on '{}': map fills={} cancels={} vs array fills={} cancels={}\n",
                                   workload, map_result.fills, map_result.cancels,
                                   array_result.fills, array_result.cancels)
                           .c_str(),
                       stdout);
            return 1;
        }

        report(workload, "map_book", map_result);
        report(workload, "array_book", array_result);
        std::fputs("\n", stdout);
    }
    std::fputs("Both implementations produced identical fills/cancels on every workload.\n",
               stdout);
    return 0;
}
