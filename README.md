# cpp-trading-exchange

A trading exchange built from scratch in modern C++ (C++26): a price-time-priority
matching engine with two interchangeable limit-order-book implementations, lock-free
messaging between threads, an ITCH-style market-data feed that clients use to rebuild
the book, and a self-verifying multithreaded simulation - all with zero heap
allocation on the matching hot path.

Built during the Open Avenues Build Fellowship *C++ Systems for Finance* project,
led by Victor Song (Citadel Securities).

## What it does

- **Central limit order book** with price-time priority: limit / IOC / market orders,
  partial fills, cancel, modify (down-size keeps queue priority, up-size loses it),
  per-order TTL, self-trade prevention (decrement-and-cancel), cancel-on-disconnect.
- **Two book implementations, one behavior**: a sorted-map book (`std::map` of price
  levels, no price-band assumptions) and a tick-indexed array book (O(1) hot path,
  the HFT-style design). A 25,000-operation randomized differential test holds both
  to *field-identical* event streams.
- **Single-threaded matching engine** fed by a lock-free MPSC order-entry queue,
  answering through per-client lock-free SPSC queues - the only synchronization in
  the exchange lives inside the queues.
- **Order-by-order market data** (Nasdaq ITCH model): anonymous add/modify/cancel/trade
  events with per-ticker gap-free sequence numbers. A client-side `MarketDataBook`
  reconstructs the full book from the feed alone, and tests prove the replica equals
  the engine's book exactly.
- **No heap allocation while matching**: orders live in a pre-allocated `MemPool`
  (placement new + free-list) and double as intrusive FIFO nodes of their price level.
- **Self-verifying simulation**: `exchange_main` runs the whole exchange (N client
  threads x M tickers), then checks conservation (bought == sold), feed integrity
  (zero sequence gaps), and that every client's rebuilt book matches the engine's -
  it exits non-zero on any violation.

## Architecture

```mermaid
flowchart LR
    subgraph Clients["client threads (one per participant)"]
        C1["client 0<br/>orders + own book replica"]
        C2["client 1"]
        C3["client N"]
    end

    subgraph Engine["matching engine (single thread)"]
        ME["matching engine"]
        OB0["OrderBook ticker 0"]
        OB1["OrderBook ticker 1"]
        ME --> OB0
        ME --> OB1
    end

    MDP["market-data publisher<br/>per-ticker seq numbers"]

    C1 -- "MPSC lock-free queue<br/>(order entry, OUCH-style)" --> ME
    C2 -- " " --> ME
    C3 -- " " --> ME
    ME -- "SPSC queue per client<br/>(private responses)" --> C1
    ME --> MDP
    MDP -- "SPSC queue per subscriber<br/>(public feed, ITCH-style)" --> C1
    MDP --> C2
    MDP --> C3
```

Order lifecycle for an aggressive buy that partially fills and rests:

```mermaid
sequenceDiagram
    participant T as Taker client
    participant Q as MPSC order queue
    participant E as Matching engine
    participant M as Maker client
    participant F as Market-data feed
    T->>Q: NEW buy 100 @ 101 (ts=rdtsc)
    Q->>E: dequeue
    E->>E: match vs best ask (price-time priority)
    E->>F: TRADE 60 @ 101 (anonymous)
    E-->>T: FILLED 60, leaves 40
    E-->>M: FILLED 60, leaves 0
    E->>F: ADD buy 40 @ 101
    E-->>T: ACCEPTED, resting 40
    Note over F: every subscriber applies the events<br/>and reconstructs the identical book
```

## Layout

```
common/            shared low-latency building blocks
  mem_pool.h         fixed-capacity object pool (placement new + LIFO free list)
  lf_queue.h         lock-free SPSC ring buffer + MPSC (Vyukov) queue,
                     cache-line padded against false sharing
  perf_utils.h       rdtsc hardware timestamp counter
  time_utils.h       wall-clock helpers
exchange/
  matcher/           order.h, price_level.h, book_events.h
                     order_book.{h,cpp}        sorted-map book
                     array_order_book.{h,cpp}  tick-indexed array book
                     matching_engine.{h,cpp}   request loop + event fan-out
  order_server/      order_messages.h          OUCH-style request/response PODs
  market_data/       market_update.h           ITCH-style feed messages
                     market_data_publisher.h   per-subscriber fan-out + seq numbers
  exchange_main.cpp  the full exchange, multithreaded, self-verifying
client/              market_data_book.h        rebuilds the book from the feed
benchmarks/          order_book_benchmark.cpp  map vs array, rdtsc percentiles
                     queue_benchmark.cpp       lock-free vs mutex throughput
examples/            container_benchmark, thread_example (course warm-ups)
```

## Build, test, run

Requires [Bazel](https://bazel.build) (`brew install bazel`) and a C++26-capable
compiler (recent Apple clang / clang 17+ / gcc 14+).

```bash
bazel build //...                                    # build everything
bazel test //...                                     # run all 50+ tests
bazel run --config=opt //exchange:exchange_main      # run the exchange (4 clients, 5s)
bazel run --config=opt //exchange:exchange_main -- 8 10 2   # 8 clients, 10s, 2 tickers
bazel run --config=opt //benchmarks:order_book_benchmark
bazel run --config=opt //benchmarks:queue_benchmark
bazel coverage //...                                 # line coverage report
bazel build --config=asan //... && bazel test --config=asan //...   # AddressSanitizer
```

`exchange_main` prints a per-second ticker, then a final report with latency
percentiles and a `VERIFY: PASS/FAIL` line - it is simultaneously the demo and an
integration test (non-zero exit on failure). Ctrl-C (SIGINT) stops it cleanly.

## Design decisions

### Order book data structure - the central tradeoff

| Design | best bid/ask | add | cancel | match | memory | verdict |
|---|---|---|---|---|---|---|
| naive sorted `vector` / `list` | O(1) | O(n) | O(n) | O(1) | tight | insert/cancel too slow |
| heap / `priority_queue` | O(1) | O(log n) | **O(n)** - no handle to interior orders | O(log n) | tight | cancels dominate real flow; disqualified |
| **sorted map of price levels** (this repo's default) | O(1) | O(log L) | O(1)* | O(1) per fill | one node per *level* | clean baseline, no price-band assumptions |
| **tick-indexed array** (this repo's fast book) | O(1) cached | O(1) | O(1) | O(1) per fill | O(price band), wasted if sparse | fastest for liquid tick-dense instruments |

\* O(1) unlink via the order's intrusive links + id hashmap; the map node is only
touched when a level empties.

Both books share the canonical fast-LOB skeleton: a price-level layer, an intrusive
doubly-linked FIFO per level (time priority *is* the list order), an
`OrderId -> Order*` hashmap so cancels never search, cached best-price accessors,
and pool-allocated orders. The only fork is the price layer - tree vs array - which
is exactly the tradeoff the benchmark quantifies.

### Threading: one writer, no locks on the book

All mutations are serialized through a single engine thread; clients communicate
only via lock-free queues. A reader-writer lock on the book was rejected
deliberately: readers starve the writer, lock handoff is not FIFO so client
fairness dies, and every reader sees the book mid-flight. One writer gives
determinism (same request sequence => same book, reproducible in tests) and lets
readers get *consistent* state from the feed instead of racing the matcher.
Consequences quantified in `queue_benchmark`: the SPSC ring moves ~5x more
messages/s than a mutex queue in this environment.

### Lock-free queues and false sharing

The SPSC ring buffer's two indices are written by different threads. If they share
a 64-byte cache line, every write invalidates the other core's line and the line
ping-pongs on each operation - a "lock-free" queue quietly slower than a mutex.
The indices are therefore padded onto separate lines (explicit pad bytes, not
`alignas`, to avoid forcing over-aligned heap allocation on every containing
object). Capacities are powers of two so `index % size` becomes `index & mask`.
The MPSC order-entry queue is Vyukov's bounded design: producers claim a cell with
one CAS, then publish it via the cell's own sequence number.

### Memory pool

`new`/`delete` on the hot path means allocator locks and unpredictable tail
latency. Every `Order` comes from a pre-allocated `MemPool`: allocation is a
free-list pop + placement new, deallocation an explicit destructor call + push.
LIFO reuse hands back cache-warm slots. Pool exhaustion is a *reject*, not a
crash - the engine cancels the remainder with an explicit reason.

### Market data model (why clients rebuild the book)

Following Nasdaq's split: **OUCH** = private order entry (here: the MPSC request
queue + per-client response queues), **ITCH** = public order-by-order market data
(here: the publisher's per-subscriber SPSC queues). The exchange never ships its
book to anyone; it ships *events*, and every participant folds them into a local
replica - `client/market_data_book.h` is that feed handler. Sequence numbers are
per-ticker and gap-free; a gap means data loss, which in production triggers the
snapshot + buffered-replay bootstrap (Workshop 6), and in this repo is counted,
surfaced, and asserted zero in tests.

### Semantics worth spelling out

- Executions price at the **maker's** limit (price improvement goes to the taker).
- **Modify**: down-size keeps queue position; up-size re-queues at the back
  (new size = new risk), same order id.
- **Self-trade prevention**, decrement-and-cancel: the smaller quantity is
  cancelled from both of the client's orders, the larger keeps its remainder, no
  trade prints, and time priority is never bypassed.
- **TTL**: expiry entries live in a lazy min-heap; expired orders are swept before
  any matching, so a dead order can never trade.
- **Market orders** are IOC with no price limit; they never rest.

## Benchmark results

Sample run in this repo's CI container (x86-64, `--config=opt`, rdtsc ticks;
absolute numbers are machine-specific - re-run on your hardware):

```
workload  impl            ops      fills     mean   p50    p99
insert    map_book        300000   0         474    362    3760
insert    array_book      300000   0         271    168    3348
mixed     map_book        300000   0         321    278    830
mixed     array_book      300000   0         230    174    764
match     map_book        300000   125849    344    268    1032
match     array_book      300000   125849    289    218    892
```

The array book is ~1.5-2x faster at the median across workloads - and both
implementations produced byte-identical fills on every stream (checked at runtime).

```
spsc      20000000 msgs   48.3 M msgs/s
mutex      2000000 msgs    8.7 M msgs/s
mpsc-1     8000000 msgs   19.3 M msgs/s
mpsc-2     8000000 msgs   13.0 M msgs/s
mpsc-4     8000000 msgs    9.1 M msgs/s
```

MPSC throughput *decreasing* with producer count is the CAS-contention lesson in
one table: more writers on one cache line = more coherence traffic per message.

A 4-client, 2-ticker, 4-second simulation in the same container processed ~108k
requests producing ~30k trades with zero queue drops, and every client replica
matched the engine book at shutdown (`VERIFY: PASS`).

## Testing

- **Unit tests** per component (pool, both queues, both books, engine, client book):
  49 tests including multi-threaded stress for SPSC/MPSC.
- **Differential test**: 25k randomized ops (adds, cancels, modifies, TTL jumps,
  disconnects, STP-heavy two-client flow) replayed into both book implementations;
  every emitted event must match field-for-field, plus periodic full-depth equality.
- **Feed-equivalence test**: 30k randomized requests through the engine; a replica
  built *only* from the public feed must equal the engine's book exactly, with zero
  sequence gaps.
- **Self-verifying simulation**: `exchange_main` asserts conservation, feed
  integrity, and replica equality on every run.
- **Coverage** (gcov, order-book suites): `order_book.cpp` 96%,
  `array_order_book.cpp` 94%, `mem_pool.h` 93%, `lf_queue.h` 98% - above the
  project's 80% bar. `bazel coverage //...` reproduces this.

## Limitations and future work

- **In-process "network"**: clients are threads and queues stand in for TCP (OUCH)
  and UDP multicast (ITCH). The message design already matches the real split, so
  swapping queues for sockets would not change the engine.
- **No snapshot service**: subscribers must join from the start of the stream; the
  mid-day bootstrap (snapshot at seq S + buffered replay) is designed but not built.
- **Array book band is fixed** at construction; a production book re-centers the
  band on drift.
- **Modify cannot change price** (cancel + new order covers it), matching the
  course scope.
- Natural extensions: trading strategies on top of `MarketDataBook` (market maker,
  momentum), risk checks at order entry (fat-finger limits, position caps), binary
  wire encoding + real sockets.

## Acknowledgments

Built as the capstone for Open Avenues' *C++ Systems for Finance: Build a Trading
Exchange from Scratch* Build Fellowship, led by Victor Song - starting from the
course skeleton (Bazel setup, `perf_utils`/`time_utils`, container benchmark).
