#include <gtest/gtest.h>

#include <thread>

#include "test_support.h"

namespace exch {
namespace {

using test::kOtherSymbol;
using test::kSymbol;
using test::limit;
using test::market;
using Trace = std::vector<std::string>;

class ExchangeTest : public ::testing::Test {
protected:
    RequestResult buy(const AccountId& account, const ClOrdId& id, Quantity quantity,
                      Price price = 10000, TimeInForce tif = TimeInForce::Day) {
        return exchange_.submit(limit(account, id, Side::Buy, quantity, price, tif));
    }
    RequestResult sell(const AccountId& account, const ClOrdId& id, Quantity quantity,
                       Price price = 10000, TimeInForce tif = TimeInForce::Day) {
        return exchange_.submit(limit(account, id, Side::Sell, quantity, price, tif));
    }
    ExecutionReport last_report(const AccountId& account) {
        return recorder_.reports_for(account).back();
    }

    test::Recorder recorder_;
    Exchange exchange_{test::config(), &recorder_};
};

TEST_F(ExchangeTest, EmitsNewThenDeltaForARestingOrder) {
    buy("A", "1", 10);
    EXPECT_EQ(recorder_.trace(), (Trace{"NEW A", "DELTA BUY 10000 10"}));
    const ExecutionReport report = last_report("A");
    EXPECT_EQ(report.cum_qty, 0);
    EXPECT_EQ(report.leaves_qty, 10);
    EXPECT_EQ(report.status, OrderStatus::New);
}

TEST_F(ExchangeTest, EmitsTakerMakerPrintAndDeltaForEachFill) {
    sell("M", "1", 5, 10000);
    sell("N", "1", 5, 10005);
    recorder_.clear();
    buy("T", "1", 12, 10005);
    EXPECT_EQ(recorder_.trace(),
              (Trace{"NEW T", "TRADE T", "TRADE M", "PRINT", "DELTA SELL 10000 0", "TRADE T",
                     "TRADE N", "PRINT", "DELTA SELL 10005 0", "DELTA BUY 10005 2"}));
}

TEST_F(ExchangeTest, ReportsAveragePriceAndQuantitiesAsOfEachFill) {
    sell("M", "1", 10, 10000);
    sell("M", "2", 30, 10100);
    buy("T", "1", 50, 10100);
    const auto reports = recorder_.reports_for("T");
    ASSERT_EQ(reports.size(), 3u);
    EXPECT_EQ(reports[1].last_qty, 10);
    EXPECT_EQ(reports[1].cum_qty, 10);
    EXPECT_EQ(reports[1].leaves_qty, 40);
    EXPECT_DOUBLE_EQ(reports[1].avg_px, 100.0);
    EXPECT_EQ(reports[1].status, OrderStatus::PartiallyFilled);
    EXPECT_EQ(reports[2].last_px, 10100);
    EXPECT_EQ(reports[2].cum_qty, 40);
    EXPECT_EQ(reports[2].leaves_qty, 10);
    EXPECT_DOUBLE_EQ(reports[2].avg_px, 100.75);
}

TEST_F(ExchangeTest, DeltaSequenceIncrementsByOne) {
    sell("M", "1", 10);
    buy("T", "1", 4);
    exchange_.cancel({"M", "c", "1"});
    SeqNum expected = 0;
    for (const BookDelta& delta : recorder_.all<BookDelta>()) EXPECT_EQ(delta.seq, ++expected);
    EXPECT_EQ(exchange_.book(kSymbol)->seq, expected);
}

TEST_F(ExchangeTest, RefusesNonPositiveOrOversizedQuantity) {
    EXPECT_EQ(buy("A", "1", 0).reason, RejectReason::InvalidQuantity);
    EXPECT_EQ(buy("A", "2", -5).reason, RejectReason::InvalidQuantity);
    EXPECT_EQ(buy("A", "3", kMaxQuantity + 1).reason, RejectReason::InvalidQuantity);
    const ExecutionReport report = last_report("A");
    EXPECT_EQ(report.exec_type, ExecType::Rejected);
    EXPECT_EQ(report.leaves_qty, 0);
}

TEST_F(ExchangeTest, RefusesNonPositiveOrOffTickPrice) {
    EXPECT_EQ(buy("A", "1", 1, 0).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(buy("A", "2", 1, -10000).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(buy("A", "3", 1, 10001).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(buy("A", "4", 1, kMaxPrice + 5).reason, RejectReason::InvalidPrice);
}

TEST_F(ExchangeTest, RefusesUnknownSymbol) {
    const RequestResult result =
        exchange_.submit(limit("A", "1", Side::Buy, 1, 10000, TimeInForce::Day, "NOPE"));
    EXPECT_EQ(result.reason, RejectReason::UnknownSymbol);
    EXPECT_FALSE(exchange_.book("NOPE").has_value());
}

TEST_F(ExchangeTest, RefusesDuplicateClOrdIdPerAccount) {
    EXPECT_TRUE(buy("A", "1", 1).accepted);
    EXPECT_EQ(buy("A", "1", 1).reason, RejectReason::DuplicateClOrdId);
    EXPECT_TRUE(buy("B", "1", 1).accepted);
}

TEST_F(ExchangeTest, AcceptsAConcurrentDuplicateOnTwoSymbolsExactlyOnce) {
    for (int i = 0; i < 200; ++i) {
        const std::string id = std::to_string(i);
        RequestResult first;
        RequestResult second;
        std::thread one([&] { first = exchange_.submit(limit("A", id, Side::Buy, 1, 9500)); });
        std::thread two([&] {
            second = exchange_.submit(
                limit("A", id, Side::Buy, 1, 9500, TimeInForce::Day, kOtherSymbol));
        });
        one.join();
        two.join();
        ASSERT_NE(first.accepted, second.accepted);
    }
    EXPECT_EQ(exchange_.open_orders("A").size(), 200u);
}

TEST_F(ExchangeTest, MarketOrderSweepsAndCancelsItsRemainder) {
    sell("M", "1", 5, 10000);
    sell("M", "2", 5, 10500);
    exchange_.submit(market("T", "1", Side::Buy, 20));
    const ExecutionReport report = last_report("T");
    EXPECT_EQ(report.exec_type, ExecType::Cancelled);
    EXPECT_EQ(report.cancel_reason, CancelReason::ImmediateOrCancelRemainder);
    EXPECT_EQ(report.cum_qty, 10);
    EXPECT_EQ(report.leaves_qty, 0);
    EXPECT_EQ(report.price, 0);
    EXPECT_TRUE(exchange_.book(kSymbol)->bids.empty());
}

TEST_F(ExchangeTest, SelfTradeCancelsTheTakerAndKeepsTheMaker) {
    sell("A", "1", 10);
    buy("A", "2", 10);
    const ExecutionReport report = last_report("A");
    EXPECT_EQ(report.cancel_reason, CancelReason::SelfTradePrevention);
    EXPECT_EQ(report.cl_ord_id, "2");
    EXPECT_EQ(exchange_.open_orders("A").size(), 1u);
    EXPECT_EQ(exchange_.account("A").positions[0].open_buy_qty, 0);
}

TEST_F(ExchangeTest, CancelReportsBothIdsThenTheDelta) {
    buy("A", "1", 10);
    recorder_.clear();
    ASSERT_TRUE(exchange_.cancel({"A", "c1", "1"}).accepted);
    EXPECT_EQ(recorder_.trace(), (Trace{"CANCELLED A", "DELTA BUY 10000 0"}));
    const ExecutionReport report = last_report("A");
    EXPECT_EQ(report.cl_ord_id, "c1");
    EXPECT_EQ(report.orig_cl_ord_id, "1");
    EXPECT_EQ(report.leaves_qty, 0);
}

TEST_F(ExchangeTest, CancelOfClosedOrderIsRefused) {
    buy("A", "1", 10);
    sell("B", "1", 10);
    EXPECT_EQ(exchange_.cancel({"A", "c1", "1"}).reason, RejectReason::OrderClosed);
    EXPECT_EQ(recorder_.all<CancelReject>().back().status, OrderStatus::Filled);
}

TEST_F(ExchangeTest, CancelOfAnotherAccountsOrderIsUnknown) {
    buy("A", "1", 10);
    EXPECT_EQ(exchange_.cancel({"B", "c1", "1"}).reason, RejectReason::UnknownOrder);
    EXPECT_EQ(recorder_.all<CancelReject>().back().order_id, 0u);
    EXPECT_EQ(exchange_.open_orders("A").size(), 1u);
}

TEST_F(ExchangeTest, CancelRequestIdIsConsumed) {
    buy("A", "1", 10);
    exchange_.cancel({"A", "c1", "1"});
    EXPECT_EQ(buy("A", "c1", 1).reason, RejectReason::DuplicateClOrdId);
    EXPECT_EQ(exchange_.cancel({"A", "c1", "1"}).reason, RejectReason::DuplicateClOrdId);
}

TEST_F(ExchangeTest, ReplaceMovesTheOrderToTheNewIdAndKeepsTheOldOneResolving) {
    buy("A", "1", 10);
    ASSERT_TRUE(exchange_.replace({"A", "2", "1", 10005, 20}).accepted);
    EXPECT_EQ(exchange_.find_order("A", "1")->cl_ord_id, "2");
    EXPECT_EQ(exchange_.find_order("A", "2")->order_qty, 20);
    ASSERT_TRUE(exchange_.cancel({"A", "c", "1"}).accepted);
    EXPECT_EQ(last_report("A").orig_cl_ord_id, "2");
}

TEST_F(ExchangeTest, ReplaceWithLowerQuantityKeepsPriority) {
    buy("A", "1", 10);
    buy("B", "1", 10);
    exchange_.replace({"A", "2", "1", 10000, 5});
    sell("S", "1", 5);
    EXPECT_EQ(exchange_.find_order("A", "2")->status, OrderStatus::Filled);
    EXPECT_EQ(exchange_.find_order("B", "1")->cum_qty, 0);
}

TEST_F(ExchangeTest, ReplaceWithHigherQuantityLosesPriority) {
    buy("A", "1", 10);
    buy("B", "1", 10);
    exchange_.replace({"A", "2", "1", 10000, 11});
    sell("S", "1", 5);
    EXPECT_EQ(exchange_.find_order("A", "2")->cum_qty, 0);
    EXPECT_EQ(exchange_.find_order("B", "1")->cum_qty, 5);
}

TEST_F(ExchangeTest, ReplaceThatCrossesTradesAfterReplacedAndTheOldLevel) {
    sell("M", "1", 5, 10005);
    buy("A", "1", 10, 9995);
    recorder_.clear();
    exchange_.replace({"A", "2", "1", 10005, 10});
    EXPECT_EQ(recorder_.trace(), (Trace{"REPLACED A", "DELTA BUY 9995 0", "TRADE A", "TRADE M",
                                        "PRINT", "DELTA SELL 10005 0", "DELTA BUY 10005 5"}));
    const auto reports = recorder_.reports_for("A");
    EXPECT_EQ(reports.front().cl_ord_id, "2");
    EXPECT_EQ(reports.front().orig_cl_ord_id, "1");
    EXPECT_EQ(reports.front().leaves_qty, 10);
}

TEST_F(ExchangeTest, ReplaceQuantityIsTheTotalIncludingFills) {
    buy("A", "1", 10);
    sell("B", "1", 4);
    EXPECT_EQ(exchange_.replace({"A", "2", "1", 10000, 4}).reason,
              RejectReason::QuantityBelowFilled);
    ASSERT_TRUE(exchange_.replace({"A", "3", "1", 10000, 7}).accepted);
    EXPECT_EQ(exchange_.find_order("A", "3")->leaves_qty, 3);
    EXPECT_EQ(exchange_.book(kSymbol)->bids[0].quantity, 3);
}

TEST_F(ExchangeTest, RefusedReplaceLeavesTheOriginalUntouched) {
    RiskLimits limits;
    limits.max_position = 20;
    test::Recorder recorder;
    Exchange exchange(test::config(limits), &recorder);
    exchange.submit(limit("A", "1", Side::Buy, 10, 10000));
    exchange.submit(limit("B", "1", Side::Buy, 10, 10000));

    EXPECT_EQ(exchange.replace({"A", "2", "1", 10000, 21}).reason, RejectReason::MaxPosition);
    EXPECT_EQ(exchange.replace({"A", "3", "1", 10001, 10}).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(exchange.replace({"A", "4", "1", 12000, 10}).reason,
              RejectReason::PriceOutsideCircuit);
    const auto reject = recorder.all<CancelReject>().front();
    EXPECT_TRUE(reject.is_replace);
    EXPECT_EQ(reject.status, OrderStatus::New);

    const auto order = exchange.find_order("A", "1");
    EXPECT_EQ(order->cl_ord_id, "1");
    EXPECT_EQ(order->leaves_qty, 10);
    EXPECT_EQ(order->price, 10000);
    EXPECT_EQ(exchange.account("A").positions[0].open_buy_qty, 10);
    // Still first in the queue.
    exchange.submit(limit("S", "1", Side::Sell, 10, 10000));
    EXPECT_EQ(exchange.find_order("A", "1")->status, OrderStatus::Filled);
}

TEST_F(ExchangeTest, TracksProfitAcrossAPositionThatCrossesZero) {
    buy("T", "1", 10, 10000);
    sell("M", "1", 10, 10000);
    sell("T", "2", 15, 10200);
    buy("M", "2", 15, 10200);
    const AccountView view = exchange_.account("T");
    ASSERT_EQ(view.positions.size(), 1u);
    EXPECT_EQ(view.positions[0].net_qty, -5);
    EXPECT_DOUBLE_EQ(view.positions[0].avg_cost, 102.0);
    EXPECT_DOUBLE_EQ(view.realized_pnl, 20.0);
    EXPECT_DOUBLE_EQ(view.unrealized_pnl, 0.0);
    EXPECT_DOUBLE_EQ(exchange_.account("M").realized_pnl, -20.0);
}

TEST_F(ExchangeTest, AveragesCostAndMarksToTheLastTrade) {
    sell("M", "1", 10, 10000);
    buy("T", "1", 10, 10000);
    sell("M", "2", 30, 10400);
    buy("T", "2", 30, 10400);
    const PositionView position = exchange_.account("T").positions[0];
    EXPECT_DOUBLE_EQ(position.avg_cost, 103.0);
    EXPECT_DOUBLE_EQ(position.mark_price, 104.0);
    EXPECT_DOUBLE_EQ(position.unrealized_pnl, 40.0);
}

TEST_F(ExchangeTest, CountsRequestsAndTrades) {
    sell("M", "1", 10);
    buy("T", "1", 10);
    buy("T", "1", 10);
    exchange_.cancel({"T", "c", "nothing"});
    exchange_.replace({"T", "r", "nothing", 10000, 1});
    const EngineStats stats = exchange_.stats();
    EXPECT_EQ(stats.orders, 3u);
    EXPECT_EQ(stats.cancels, 1u);
    EXPECT_EQ(stats.replaces, 1u);
    EXPECT_EQ(stats.rejects, 3u);
    EXPECT_EQ(stats.trades, 1u);
    EXPECT_GT(stats.latency_p50_ns, 0u);
    EXPECT_GE(stats.latency_p99_ns, stats.latency_p50_ns);
}

}  // namespace
}  // namespace exch
