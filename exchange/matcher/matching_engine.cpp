#include "exchange/matcher/matching_engine.h"

#include <cassert>
#include <chrono>
#include <thread>

namespace Exchange {

using Common::ClientId;
using Common::Nanos;
using Common::TickerId;

namespace {
[[nodiscard]] Nanos nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

MatchingEngine::MatchingEngine(std::size_t num_tickers, std::size_t max_orders_per_ticker,
                               RequestQueue* requests, std::vector<ResponseQueue*> response_queues,
                               MarketDataPublisher* md_publisher)
    : requests_(requests), response_queues_(std::move(response_queues)), md_(md_publisher) {
    books_.reserve(num_tickers);
    for (std::size_t t = 0; t < num_tickers; ++t) {
        books_.push_back(
            std::make_unique<OrderBook>(static_cast<TickerId>(t), max_orders_per_ticker));
    }
}

void MatchingEngine::run(const std::atomic<bool>& stop) {
    // TTL resolution: how often we sweep for expired orders while busy/idle.
    constexpr Nanos kSweepIntervalNs = 1'000'000;  // 1ms
    Nanos last_sweep = nowNs();
    while (!stop.load(std::memory_order_relaxed)) {
        OrderRequest request;
        bool worked = false;
        // Drain in batches so a burst is served back-to-back (amortizes the
        // clock reads and keeps the queue's cache lines hot).
        for (int i = 0; i < 256 && requests_->tryPop(&request); ++i) {
            processRequest(request, nowNs());
            worked = true;
        }
        const Nanos now = nowNs();
        if (now - last_sweep >= kSweepIntervalNs) {
            sweepExpired(now);
            last_sweep = now;
        }
        if (!worked) {
            // A production engine busy-spins on a pinned core to shave the
            // wakeup latency; in a shared simulation we politely yield.
            std::this_thread::yield();
        }
    }
}

void MatchingEngine::processRequest(const OrderRequest& request, Nanos now) {
    ++stats_.requests;
    cur_client_ = request.client_id;
    cur_ts_ = request.ts_submit;

    if (request.ticker_id >= books_.size()) {
        OrderResponse response{};
        response.type = ResponseType::kRejected;
        response.side = request.side;
        response.reject_reason = RejectReason::kUnknownOrder;
        response.client_id = request.client_id;
        response.ticker_id = request.ticker_id;
        response.order_id = request.order_id;
        response.ts_submit = request.ts_submit;
        sendResponse(request.client_id, response);
        ++stats_.rejects;
        return;
    }

    OrderBook& book = *books_[request.ticker_id];
    ev_.clear();
    switch (request.type) {
        case RequestType::kNew: {
            const NewOrder order{request.order_id, request.client_id, request.side, request.price,
                                 request.qty,      request.order_type, request.expiry_ns};
            book.add(order, now, &ev_);
            ++stats_.news;
            break;
        }
        case RequestType::kCancel:
            book.cancel(request.order_id, request.client_id, now, &ev_);
            ++stats_.cancels;
            break;
        case RequestType::kModify:
            book.update(request.order_id, request.client_id, request.qty, now, &ev_);
            ++stats_.modifies;
            break;
    }

    if (ev_.rejected()) {
        OrderResponse response{};
        response.type = ResponseType::kRejected;
        response.side = request.side;
        response.reject_reason = ev_.reject;
        response.client_id = request.client_id;
        response.ticker_id = request.ticker_id;
        response.order_id = request.order_id;
        response.price = request.price;
        response.ts_submit = request.ts_submit;
        sendResponse(request.client_id, response);
        ++stats_.rejects;
        // A reject still may carry TTL expirations from the piggybacked sweep.
    }

    emitFillsAndCancels(request.ticker_id);
    if (!ev_.rejected()) emitRequestOutcome(request);
}

void MatchingEngine::sweepExpired(Nanos now) {
    cur_client_ = Common::kInvalidClientId;  // Expirations answer no in-flight request.
    cur_ts_ = 0;
    for (auto& book : books_) {
        ev_.clear();
        book->expireTo(now, &ev_);
        if (!ev_.cancels.empty()) {
            stats_.ttl_expirations += ev_.cancels.size();
            emitFillsAndCancels(book->ticker());
        }
    }
}

void MatchingEngine::emitFillsAndCancels(TickerId ticker) {
    // Executions: one public (anonymous) trade print + two private reports.
    for (const FillEvent& fill : ev_.fills) {
        MarketUpdate update{};
        update.type = UpdateType::kTrade;
        update.side = fill.aggressor_side;
        update.ticker_id = ticker;
        update.order_id = fill.maker_order_id;  // The resting order that got hit.
        update.price = fill.price;
        update.qty = fill.qty;
        md_->publish(update);
        ++stats_.trades;
        stats_.traded_qty += fill.qty;

        OrderResponse taker{};
        taker.type = ResponseType::kFilled;
        taker.side = fill.aggressor_side;
        taker.client_id = fill.taker_client_id;
        taker.ticker_id = ticker;
        taker.order_id = fill.taker_order_id;
        taker.price = fill.price;
        taker.exec_qty = fill.qty;
        taker.leaves_qty = fill.taker_remaining;
        taker.ts_submit = fill.taker_client_id == cur_client_ ? cur_ts_ : 0;
        sendResponse(fill.taker_client_id, taker);

        OrderResponse maker{};
        maker.type = ResponseType::kFilled;
        maker.side = Common::opposite(fill.aggressor_side);
        maker.client_id = fill.maker_client_id;
        maker.ticker_id = ticker;
        maker.order_id = fill.maker_order_id;
        maker.price = fill.price;
        maker.exec_qty = fill.qty;
        maker.leaves_qty = fill.maker_remaining;
        maker.ts_submit = fill.maker_client_id == cur_client_ ? cur_ts_ : 0;
        sendResponse(fill.maker_client_id, maker);
    }

    // Cancellations: public only if the quantity was resting in the book.
    for (const CancelEvent& cancel : ev_.cancels) {
        if (cancel.resting) {
            MarketUpdate update{};
            update.side = cancel.side;
            update.ticker_id = ticker;
            update.order_id = cancel.order_id;
            update.price = cancel.price;
            if (cancel.remaining_qty == 0) {
                update.type = UpdateType::kCancel;
                update.qty = cancel.canceled_qty;
            } else {
                // Partial cancel (self-trade decrement): publish the new
                // absolute remaining quantity.
                update.type = UpdateType::kModify;
                update.qty = cancel.remaining_qty;
            }
            md_->publish(update);
        }
        OrderResponse response{};
        response.type = ResponseType::kCanceled;
        response.side = cancel.side;
        response.cancel_reason = cancel.reason;
        response.client_id = cancel.client_id;
        response.ticker_id = ticker;
        response.order_id = cancel.order_id;
        response.price = cancel.price;
        response.exec_qty = cancel.canceled_qty;
        response.leaves_qty = cancel.remaining_qty;
        response.ts_submit = cancel.client_id == cur_client_ ? cur_ts_ : 0;
        sendResponse(cancel.client_id, response);
    }
}

void MatchingEngine::emitRequestOutcome(const OrderRequest& request) {
    if (ev_.accepted) {
        MarketUpdate update{};
        update.type = UpdateType::kAdd;
        update.side = request.side;
        update.ticker_id = request.ticker_id;
        update.order_id = request.order_id;
        update.price = request.price;
        update.qty = ev_.rested_qty;
        md_->publish(update);

        OrderResponse response{};
        response.type = ResponseType::kAccepted;
        response.side = request.side;
        response.client_id = request.client_id;
        response.ticker_id = request.ticker_id;
        response.order_id = request.order_id;
        response.price = request.price;
        response.leaves_qty = ev_.rested_qty;
        response.ts_submit = request.ts_submit;
        sendResponse(request.client_id, response);
    }
    if (ev_.modified) {
        const Order* order = books_[request.ticker_id]->find(ev_.modified_order_id);
        assert(order != nullptr);
        MarketUpdate update{};
        update.type = UpdateType::kModify;
        update.side = order->side;
        update.ticker_id = request.ticker_id;
        update.order_id = ev_.modified_order_id;
        update.price = order->price;
        update.qty = ev_.new_qty;
        md_->publish(update);

        OrderResponse response{};
        response.type = ResponseType::kModified;
        response.side = order->side;
        response.client_id = request.client_id;
        response.ticker_id = request.ticker_id;
        response.order_id = ev_.modified_order_id;
        response.price = order->price;
        response.leaves_qty = ev_.new_qty;
        response.ts_submit = request.ts_submit;
        sendResponse(request.client_id, response);
    }
}

void MatchingEngine::sendResponse(ClientId client, const OrderResponse& response) {
    if (client >= response_queues_.size() || response_queues_[client] == nullptr) {
        ++stats_.response_drops;
        return;
    }
    if (!response_queues_[client]->tryPush(response)) ++stats_.response_drops;
}

}  // namespace Exchange
