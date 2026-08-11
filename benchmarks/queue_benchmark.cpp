// Benchmark: lock-free queues vs a mutex-guarded queue.
//
// Measures sustained throughput of moving 64-bit messages between threads:
//
//   spsc      : SPSCQueue, one producer, one consumer (wait-free ring buffer)
//   mutex     : std::mutex + std::deque with the same tryPush/tryPop shape
//   mpsc-N    : MPSCQueue with N producers, one consumer (order-entry shape)
//
// Build & run:  bazel run --config=opt //benchmarks:queue_benchmark

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

#include "common/lf_queue.h"

namespace {

/// The baseline: identical interface, protected by a lock.
class MutexQueue {
   public:
    explicit MutexQueue(std::size_t capacity) : capacity_(capacity) {}

    [[nodiscard]] bool tryPush(std::uint64_t v) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (items_.size() >= capacity_) return false;
        items_.push_back(v);
        return true;
    }

    [[nodiscard]] bool tryPop(std::uint64_t* out) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (items_.empty()) return false;
        *out = items_.front();
        items_.pop_front();
        return true;
    }

   private:
    std::mutex mutex_;
    std::deque<std::uint64_t> items_;
    std::size_t capacity_;
};

[[nodiscard]] double nowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

template <typename Queue>
double runSpscStyle(Queue& queue, std::uint64_t count) {
    const double t0 = nowSec();
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < count; ++i) {
            while (!queue.tryPush(i)) {}
        }
    });
    std::uint64_t received = 0;
    std::uint64_t value = 0;
    std::uint64_t checksum = 0;
    while (received < count) {
        if (queue.tryPop(&value)) {
            checksum += value;
            ++received;
        }
    }
    producer.join();
    const double dt = nowSec() - t0;
    if (checksum != count * (count - 1) / 2) {
        std::fputs("ERROR: checksum mismatch\n", stdout);
        std::exit(1);
    }
    return dt;
}

double runMpsc(unsigned producers, std::uint64_t total) {
    Common::MPSCQueue<std::uint64_t> queue(1 << 14);
    const std::uint64_t per_producer = total / producers;
    const double t0 = nowSec();
    std::vector<std::thread> threads;
    for (unsigned p = 0; p < producers; ++p) {
        threads.emplace_back([&queue, per_producer] {
            for (std::uint64_t i = 0; i < per_producer; ++i) {
                while (!queue.tryPush(i)) {}
            }
        });
    }
    std::uint64_t received = 0;
    std::uint64_t value = 0;
    while (received < per_producer * producers) {
        if (queue.tryPop(&value)) ++received;
    }
    for (auto& t : threads) t.join();
    return nowSec() - t0;
}

void report(const std::string& name, std::uint64_t count, double seconds) {
    std::fputs(std::format("{:<10} {:>12} msgs in {:>7.3f}s = {:>7.1f} M msgs/s\n", name, count,
                           seconds, static_cast<double>(count) / seconds / 1e6)
                   .c_str(),
               stdout);
}

}  // namespace

int main() {
    std::fputs("Queue benchmark - inter-thread message throughput\n", stdout);
    std::fputs("Run with --config=opt or the numbers are meaningless.\n\n", stdout);

    {
        constexpr std::uint64_t kCount = 20'000'000;
        Common::SPSCQueue<std::uint64_t> queue(1 << 14);
        report("spsc", kCount, runSpscStyle(queue, kCount));
    }
    {
        constexpr std::uint64_t kCount = 2'000'000;  // The mutex is slow; keep the run short.
        MutexQueue queue(1 << 14);
        report("mutex", kCount, runSpscStyle(queue, kCount));
    }
    for (const unsigned producers : {1u, 2u, 4u}) {
        constexpr std::uint64_t kCount = 8'000'000;
        report(std::format("mpsc-{}", producers), kCount, runMpsc(producers, kCount));
    }
    return 0;
}
