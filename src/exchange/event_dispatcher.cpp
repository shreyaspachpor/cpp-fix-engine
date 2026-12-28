#include "exchange/event_dispatcher.h"

#include <cstdio>
#include <exception>
#include <utility>

namespace exch {

EventDispatcher::~EventDispatcher() {
    stop();
}

void EventDispatcher::add_sink(IExchangeListener& sink) {
    sinks_.push_back(&sink);
}

void EventDispatcher::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ || stopping_) return;
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

void EventDispatcher::stop() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A sink cannot join its own thread.
        if (!running_ || thread_.get_id() == std::this_thread::get_id()) return;
        stopping_ = true;
        worker = std::move(thread_);
    }
    wake_.notify_all();
    if (!worker.joinable()) return;
    worker.join();
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    drained_.notify_all();
}

void EventDispatcher::flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!running_ || thread_.get_id() == std::this_thread::get_id()) return;
    const std::uint64_t target = enqueued_;
    drained_.wait(lock, [&] { return delivered_ >= target || !running_; });
}

void EventDispatcher::on_execution(const ExecutionReport& event) {
    enqueue(event);
}

void EventDispatcher::on_cancel_reject(const CancelReject& event) {
    enqueue(event);
}

void EventDispatcher::on_trade(const TradePrint& event) {
    enqueue(event);
}

void EventDispatcher::on_book_delta(const BookDelta& event) {
    enqueue(event);
}

void EventDispatcher::enqueue(Event event) {
    bool was_empty = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // After stop() there is nothing left to deliver to. Events raised by sinks while the
        // queue drains are still delivered.
        if (stopping_ && !running_) return;
        was_empty = pending_.empty();
        pending_.push_back(std::move(event));
        ++enqueued_;
    }
    if (was_empty) wake_.notify_one();
}

void EventDispatcher::run() {
    std::vector<Event> batch;
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        wake_.wait(lock, [this] { return !pending_.empty() || stopping_; });
        if (pending_.empty()) return;
        batch.swap(pending_);
        lock.unlock();
        for (const Event& event : batch) deliver(event);
        lock.lock();
        delivered_ += batch.size();
        batch.clear();
        drained_.notify_all();
    }
}

void EventDispatcher::deliver(const Event& event) {
    for (IExchangeListener* sink : sinks_) {
        // A failing sink must not take down the process or starve the other sinks.
        try {
            std::visit(
                [sink](const auto& value) {
                    using T = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<T, ExecutionReport>) {
                        sink->on_execution(value);
                    } else if constexpr (std::is_same_v<T, CancelReject>) {
                        sink->on_cancel_reject(value);
                    } else if constexpr (std::is_same_v<T, TradePrint>) {
                        sink->on_trade(value);
                    } else {
                        sink->on_book_delta(value);
                    }
                },
                event);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "event sink failed: %s\n", error.what());
        }
    }
}

}  // namespace exch
