#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <thread>

#include "test_support.h"

namespace exch {
namespace {

constexpr int kThreads = 4;
constexpr int kAccounts = 6;
constexpr int kRequestsPerThread = 3000;

std::string account_name(int index) {
    return "ACC" + std::to_string(index);
}

void trade_randomly(Exchange& exchange, const std::vector<Instrument>& instruments, int thread) {
    std::mt19937 random(static_cast<unsigned>(thread) + 1);
    const auto pick = [&random](int low, int high) {
        return std::uniform_int_distribution<int>(low, high)(random);
    };
    std::vector<std::pair<AccountId, ClOrdId>> sent;
    for (int i = 0; i < kRequestsPerThread; ++i) {
        const ClOrdId id = std::to_string(thread) + "-" + std::to_string(i);
        const int action = pick(0, 9);
        if (action < 7 || sent.empty()) {
            NewOrderRequest request;
            request.account = account_name(pick(0, kAccounts - 1));
            request.cl_ord_id = id;
            request.symbol =
                instruments[static_cast<std::size_t>(pick(0, 3)) % instruments.size()].symbol;
            request.side = pick(0, 1) == 0 ? Side::Buy : Side::Sell;
            request.type = pick(0, 9) == 0 ? OrderType::Market : OrderType::Limit;
            request.tif = static_cast<TimeInForce>(std::max(0, pick(-6, 2)));
            request.price = 10000 + 5 * pick(-10, 10);
            request.quantity = pick(1, 100);
            exchange.submit(request);
            sent.emplace_back(request.account, id);
        } else {
            const auto& [account, original] =
                sent[static_cast<std::size_t>(pick(0, static_cast<int>(sent.size()) - 1))];
            if (action < 9) {
                exchange.cancel({account, id, original});
            } else {
                exchange.replace({account, id, original, 10000 + 5 * pick(-10, 10), pick(1, 200)});
            }
        }
        if (i % 100 == 0) {
            static_cast<void>(exchange.account(account_name(pick(0, kAccounts - 1))));
            static_cast<void>(exchange.open_orders(account_name(pick(0, kAccounts - 1))));
        }
    }
}

using Levels = std::map<Price, std::pair<Quantity, std::uint32_t>>;

Levels levels_of(const std::vector<BookLevel>& book) {
    Levels result;
    for (const BookLevel& level : book) {
        result[level.price] = {level.quantity, level.order_count};
    }
    return result;
}

TEST(ConcurrencyTest, InvariantsHoldAfterRandomTradingOnSeveralThreads) {
    ExchangeConfig config = test::config();
    config.instruments.push_back(test::instrument("DEF"));
    test::Recorder recorder;
    Exchange exchange(config, &recorder);

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] { trade_randomly(exchange, config.instruments, i); });
    }
    for (std::thread& thread : threads) thread.join();
    ASSERT_FALSE(recorder.all<TradePrint>().empty());

    std::set<TradeId> trade_ids;
    for (const TradePrint& trade : recorder.all<TradePrint>()) {
        EXPECT_TRUE(trade_ids.insert(trade.trade_id).second);
    }

    std::map<Symbol, Levels> bids;
    std::map<Symbol, Levels> asks;
    std::map<Symbol, SeqNum> seq;
    for (const BookDelta& delta : recorder.all<BookDelta>()) {
        ASSERT_EQ(delta.seq, ++seq[delta.symbol]) << delta.symbol;
        Levels& side = (delta.side == Side::Buy ? bids : asks)[delta.symbol];
        if (delta.quantity == 0) {
            side.erase(delta.price);
        } else {
            side[delta.price] = {delta.quantity, delta.order_count};
        }
    }

    for (const Instrument& instrument : config.instruments) {
        const Symbol& symbol = instrument.symbol;
        SCOPED_TRACE(symbol);
        const BookSnapshot book = *exchange.book(symbol, 1000);
        EXPECT_EQ(book.seq, seq[symbol]);
        EXPECT_EQ(levels_of(book.bids), bids[symbol]);
        EXPECT_EQ(levels_of(book.asks), asks[symbol]);
        if (!book.bids.empty() && !book.asks.empty()) {
            EXPECT_LT(book.bids[0].price, book.asks[0].price);
        }

        Quantity net = 0;
        Quantity reserved_buy = 0;
        Quantity reserved_sell = 0;
        Quantity open_buy = 0;
        Quantity open_sell = 0;
        for (int i = 0; i < kAccounts; ++i) {
            for (const PositionView& position : exchange.account(account_name(i)).positions) {
                if (position.symbol != symbol) continue;
                net += position.net_qty;
                reserved_buy += position.open_buy_qty;
                reserved_sell += position.open_sell_qty;
            }
            for (const OrderView& order : exchange.open_orders(account_name(i))) {
                if (order.symbol != symbol) continue;
                (order.side == Side::Buy ? open_buy : open_sell) += order.leaves_qty;
            }
        }
        Quantity bid_depth = 0;
        Quantity ask_depth = 0;
        for (const BookLevel& level : book.bids) bid_depth += level.quantity;
        for (const BookLevel& level : book.asks) ask_depth += level.quantity;
        EXPECT_EQ(net, 0);
        EXPECT_EQ(open_buy, bid_depth);
        EXPECT_EQ(open_sell, ask_depth);
        EXPECT_EQ(reserved_buy, bid_depth);
        EXPECT_EQ(reserved_sell, ask_depth);
    }
}

}  // namespace
}  // namespace exch
