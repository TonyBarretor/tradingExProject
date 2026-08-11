#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "common/lf_queue.h"
#include "common/types.h"
#include "exchange/market_data/market_update.h"

namespace Exchange {

/// Fans the market-data stream out to every subscriber.
///
/// Design (Workshop 6): one SPSC queue *per subscriber*, all written by the
/// single matching-engine thread. Per-subscriber SPSC keeps every path
/// lock-free and wait-free - a slow consumer can never block the engine or
/// other subscribers; it can only fall behind on its own queue.
///
/// When a subscriber's queue is full the update is *dropped for that
/// subscriber* and counted. The subscriber notices the sequence gap and knows
/// its book is no longer trustworthy - in a production UDP-multicast feed
/// this is precisely when a client re-bootstraps: request a snapshot, buffer
/// the live feed, replay past the snapshot's sequence number.
///
/// Sequence numbers are per-ticker and gap-free from 1, assigned here on the
/// engine thread so the numbering is a total order of the book's events.
class MarketDataPublisher {
   public:
    using SubscriberQueue = Common::SPSCQueue<MarketUpdate>;

    explicit MarketDataPublisher(std::size_t num_tickers) : next_seq_(num_tickers, 1) {}

    /// Register a subscriber queue. Must happen before publishing starts
    /// (subscribers are wired at exchange startup; late joiners would use the
    /// snapshot+replay bootstrap described above, out of scope here).
    void addSubscriber(SubscriberQueue* queue) {
        subscribers_.push_back(queue);
        drops_.push_back(0);
    }

    /// Engine thread only. Stamps the per-ticker sequence and fans out.
    void publish(MarketUpdate update) {
        update.seq = next_seq_[update.ticker_id]++;
        for (std::size_t i = 0; i < subscribers_.size(); ++i) {
            if (!subscribers_[i]->tryPush(update)) ++drops_[i];
        }
        ++published_;
    }

    [[nodiscard]] std::uint64_t published() const noexcept { return published_; }
    [[nodiscard]] std::uint64_t drops(std::size_t subscriber) const noexcept {
        return drops_[subscriber];
    }
    [[nodiscard]] std::uint64_t totalDrops() const noexcept {
        std::uint64_t total = 0;
        for (const auto d : drops_) total += d;
        return total;
    }
    [[nodiscard]] std::size_t numSubscribers() const noexcept { return subscribers_.size(); }

   private:
    std::vector<SubscriberQueue*> subscribers_;
    std::vector<std::uint64_t> drops_;      ///< Per-subscriber dropped updates.
    std::vector<Common::Seq> next_seq_;     ///< Per-ticker next sequence number.
    std::uint64_t published_ = 0;
};

}  // namespace Exchange
