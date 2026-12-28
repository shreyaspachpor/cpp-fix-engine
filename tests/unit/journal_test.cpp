#include "journal/journal.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>

#include "test_support.h"

namespace exch {
namespace {

using test::kOtherSymbol;
using test::kSymbol;
using test::limit;
using test::market;

std::vector<JournalCommand> read_all(const std::string& path) {
    std::vector<JournalCommand> result;
    Journal::replay(path, [&](const JournalCommand& command) { result.push_back(command); });
    return result;
}

std::string contents(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

void write(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

void write_three_cancels(const std::string& path) {
    Journal journal(path);
    for (const char* id : {"1", "2", "3"}) journal.append(CancelRequest{"A", id, "x"});
    journal.flush();
}

TEST(JournalTest, RoundTripsEveryCommandType) {
    const test::TempFile file;
    const std::string awkward = "a|b\\c\nd\re\\p";
    {
        Journal journal(file.path());
        NewOrderRequest order = limit(awkward, "1", Side::Sell, 7, 10005, TimeInForce::FillOrKill);
        journal.append(JournaledNew{42, order});
        journal.append(CancelRequest{"A", awkward, ""});
        journal.append(ReplaceRequest{"A", "3", "1", 9995, 12});
    }
    const auto commands = read_all(file.path());
    ASSERT_EQ(commands.size(), 3u);
    const auto& order = std::get<JournaledNew>(commands[0]);
    EXPECT_EQ(order.order_id, 42u);
    EXPECT_EQ(order.request.account, awkward);
    EXPECT_EQ(order.request.symbol, kSymbol);
    EXPECT_EQ(order.request.side, Side::Sell);
    EXPECT_EQ(order.request.tif, TimeInForce::FillOrKill);
    EXPECT_EQ(order.request.price, 10005);
    EXPECT_EQ(order.request.quantity, 7);
    EXPECT_EQ(std::get<CancelRequest>(commands[1]).cl_ord_id, awkward);
    EXPECT_EQ(std::get<ReplaceRequest>(commands[2]).quantity, 12);
}

TEST(JournalTest, MissingFileHasNoRecords) {
    const test::TempFile file;
    EXPECT_TRUE(read_all(file.path()).empty());
}

TEST(JournalTest, StopsAtACorruptRecord) {
    const test::TempFile file;
    write_three_cancels(file.path());
    std::string text = contents(file.path());
    text[text.find("|2|") + 1] = '9';
    write(file.path(), text);
    EXPECT_EQ(read_all(file.path()).size(), 1u);
}

TEST(JournalTest, IgnoresATruncatedLastRecord) {
    const test::TempFile file;
    write_three_cancels(file.path());
    const std::string text = contents(file.path());
    write(file.path(), text.substr(0, text.size() - 1));
    EXPECT_EQ(read_all(file.path()).size(), 2u);
}

TEST(JournalTest, AppendingAfterATruncatedTailKeepsTheNewRecords) {
    const test::TempFile file;
    write_three_cancels(file.path());
    const std::string text = contents(file.path());
    write(file.path(), text.substr(0, text.size() - 4));
    {
        Journal journal(file.path());
        journal.append(CancelRequest{"A", "4", "x"});
    }
    const auto commands = read_all(file.path());
    ASSERT_EQ(commands.size(), 3u);
    EXPECT_EQ(std::get<CancelRequest>(commands[2]).cl_ord_id, "4");
    EXPECT_TRUE(std::filesystem::exists(file.path() + ".damaged"));
}

// Trades, rests, replaces and cancels on two symbols from several accounts.
void trade_a_session(Exchange& exchange) {
    exchange.submit(limit("A", "1", Side::Sell, 50, 10010));
    exchange.submit(limit("B", "1", Side::Sell, 30, 10020));
    exchange.submit(limit("C", "1", Side::Buy, 60, 10020));
    exchange.submit(limit("A", "2", Side::Buy, 40, 9990));
    exchange.submit(limit("B", "2", Side::Buy, 40, 9990));
    exchange.replace({"A", "3", "2", 9990, 25});
    exchange.replace({"B", "3", "2", 9995, 45});
    exchange.submit(limit("C", "2", Side::Sell, 100, 9000, TimeInForce::ImmediateOrCancel));
    exchange.submit(limit("C", "3", Side::Buy, 10, 9980, TimeInForce::Day, kOtherSymbol));
    exchange.submit(limit("A", "4", Side::Sell, 4, 9980, TimeInForce::Day, kOtherSymbol));
    exchange.submit(market("B", "4", Side::Sell, 1, kOtherSymbol));
    exchange.submit(limit("B", "5", Side::Buy, 5, 9950, TimeInForce::Day, kOtherSymbol));
    exchange.cancel({"B", "6", "5"});
    // A refused order uses up an order ID that is not journaled; the accepted one after it
    // restores the high-water mark.
    exchange.submit(limit("A", "bad", Side::Buy, 0, 9955));
    exchange.submit(limit("A", "5", Side::Buy, 5, 9955));
    exchange.cancel({"A", "7", "nothing"});
}

void expect_same_book(const Exchange& left, const Exchange& right, const Symbol& symbol) {
    const BookSnapshot a = *left.book(symbol);
    const BookSnapshot b = *right.book(symbol);
    EXPECT_EQ(a.seq, b.seq);
    EXPECT_EQ(a.volume, b.volume);
    EXPECT_EQ(a.last_trade_price, b.last_trade_price);
    for (const auto side : {&BookSnapshot::bids, &BookSnapshot::asks}) {
        ASSERT_EQ((a.*side).size(), (b.*side).size());
        for (std::size_t i = 0; i < (a.*side).size(); ++i) {
            EXPECT_EQ((a.*side)[i].price, (b.*side)[i].price);
            EXPECT_EQ((a.*side)[i].quantity, (b.*side)[i].quantity);
            EXPECT_EQ((a.*side)[i].order_count, (b.*side)[i].order_count);
        }
    }
}

TEST(RecoveryTest, RestoresBooksOrdersPositionsAndIds) {
    const test::TempFile file;
    test::Recorder before;
    Journal journal(file.path());
    Exchange original(test::config(), &before, &journal);
    trade_a_session(original);
    journal.flush();
    const std::string written = contents(file.path());

    test::Recorder after;
    Exchange restored(test::config(), &after, &journal);
    EXPECT_GT(restored.recover(file.path()), 10u);
    journal.flush();
    EXPECT_TRUE(after.events().empty());
    EXPECT_EQ(contents(file.path()), written);

    expect_same_book(original, restored, kSymbol);
    expect_same_book(original, restored, kOtherSymbol);
    for (const char* account : {"A", "B", "C"}) {
        const auto expected = original.open_orders(account);
        const auto actual = restored.open_orders(account);
        ASSERT_EQ(actual.size(), expected.size()) << account;
        for (std::size_t i = 0; i < actual.size(); ++i) {
            EXPECT_EQ(actual[i].order_id, expected[i].order_id);
            EXPECT_EQ(actual[i].cl_ord_id, expected[i].cl_ord_id);
            EXPECT_EQ(actual[i].leaves_qty, expected[i].leaves_qty);
            EXPECT_DOUBLE_EQ(actual[i].avg_px, expected[i].avg_px);
        }
        const AccountView a = original.account(account);
        const AccountView b = restored.account(account);
        ASSERT_EQ(a.positions.size(), b.positions.size());
        for (std::size_t i = 0; i < a.positions.size(); ++i) {
            EXPECT_EQ(a.positions[i].net_qty, b.positions[i].net_qty);
            EXPECT_DOUBLE_EQ(a.positions[i].realized_pnl, b.positions[i].realized_pnl);
            EXPECT_DOUBLE_EQ(a.positions[i].avg_cost, b.positions[i].avg_cost);
            EXPECT_EQ(a.positions[i].open_buy_qty, b.positions[i].open_buy_qty);
        }
    }

    // The next order and trade continue from the same IDs.
    before.clear();
    for (Exchange* exchange : {&original, &restored}) {
        exchange->submit(limit("Z", "1", Side::Sell, 1, 9000));
    }
    ASSERT_FALSE(after.all<TradePrint>().empty());
    EXPECT_EQ(after.all<TradePrint>()[0].trade_id, before.all<TradePrint>()[0].trade_id);
    EXPECT_EQ(after.reports_for("Z")[0].order_id, before.reports_for("Z")[0].order_id);
}

TEST(RecoveryTest, DoesNotApplyRiskLimits) {
    const test::TempFile file;
    {
        Journal journal(file.path());
        Exchange exchange(test::config(), nullptr, &journal);
        exchange.submit(limit("A", "1", Side::Buy, 100, 10000));
    }
    RiskLimits strict;
    strict.max_order_qty = 1;
    Exchange restored(test::config(strict));
    EXPECT_EQ(restored.recover(file.path()), 1u);
    EXPECT_EQ(restored.open_orders("A").size(), 1u);
}

}  // namespace
}  // namespace exch
