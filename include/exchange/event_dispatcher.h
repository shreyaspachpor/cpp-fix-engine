#pragma once

#include <condition_variable>
#include <mutex>
#include <thread>
#include <variant>
#include <vector>

#include "exchange/events.h"

namespace exch {

// Moves event delivery off the matching path: callbacks append to a queue and a
// single background thread fans events out to the sinks in arrival order.
// Sinks may take locks, do I/O and call Exchange.
class EventDispatcher final : public IExchangeListener {
public:
    EventDispatcher() = default;
    ~EventDispatcher() override;
    EventDispatcher(const EventDispatcher&) = delete;
    EventDispatcher& operator=(const EventDispatcher&) = delete;

    // Not owned. Call before start().
    void add_sink(IExchangeListener& sink);

    void start();
    void stop();   // drains the queue, then joins; idempotent
    void flush();  // blocks until everything queued before the call is delivered

    void on_execution(const ExecutionReport& event) override;
    void on_cancel_reject(const CancelReject& event) override;
    void on_trade(const TradePrint& event) override;
    void on_book_delta(const BookDelta& event) override;

private:
    using Event = std::variant<ExecutionReport, CancelReject, TradePrint, BookDelta>;

    void enqueue(Event event);
    void run();
    void deliver(const Event& event);

    std::vector<IExchangeListener*> sinks_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable drained_;
    std::vector<Event> pending_;
    std::uint64_t enqueued_ = 0;
    std::uint64_t delivered_ = 0;
    bool running_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace exch
