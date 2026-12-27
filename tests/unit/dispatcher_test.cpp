#include <gtest/gtest.h>

#include "exchange/event_dispatcher.h"
#include "test_support.h"

namespace exch {
namespace {

using test::limit;

TEST(EventDispatcherTest, DeliversEventsInArrivalOrderToEverySink) {
    test::Recorder direct;
    test::Recorder first;
    test::Recorder second;
    EventDispatcher dispatcher;
    dispatcher.add_sink(first);
    dispatcher.add_sink(second);
    dispatcher.start();

    Exchange queued(test::config(), &dispatcher);
    Exchange immediate(test::config(), &direct);
    for (Exchange* exchange : {&queued, &immediate}) {
        for (int i = 0; i < 200; ++i) {
            const Side side = i % 2 == 0 ? Side::Buy : Side::Sell;
            exchange->submit(
                limit(side == Side::Buy ? "B" : "S", std::to_string(i), side, 1 + i % 3, 10000));
        }
    }
    dispatcher.flush();
    EXPECT_EQ(first.trace(), direct.trace());
    EXPECT_EQ(second.trace(), direct.trace());
}

TEST(EventDispatcherTest, StopDrainsTheQueueAndCanBeRepeated) {
    test::Recorder sink;
    EventDispatcher dispatcher;
    dispatcher.add_sink(sink);
    dispatcher.start();
    for (int i = 0; i < 1000; ++i) dispatcher.on_trade(TradePrint{});
    dispatcher.stop();
    dispatcher.stop();
    dispatcher.flush();
    EXPECT_EQ(sink.events().size(), 1000u);
}

TEST(EventDispatcherTest, SinkMayCallTheExchange) {
    struct Responder final : IExchangeListener {
        Exchange* exchange = nullptr;
        void on_execution(const ExecutionReport& report) override {
            if (report.account == "A") {
                exchange->submit(limit("B", report.cl_ord_id, Side::Sell, 1, 10000));
            }
        }
    } responder;
    EventDispatcher dispatcher;
    Exchange exchange(test::config(), &dispatcher);
    responder.exchange = &exchange;
    dispatcher.add_sink(responder);
    dispatcher.start();
    exchange.submit(limit("A", "1", Side::Buy, 1, 10000));
    dispatcher.flush();
    dispatcher.stop();
    EXPECT_EQ(exchange.find_order("A", "1")->status, OrderStatus::Filled);
}

}  // namespace
}  // namespace exch
