#include "matching/order_book.h"

#include <gtest/gtest.h>

namespace exch {
namespace {

BookOrder order(OrderId id, Side side, Quantity quantity, Price price,
                TimeInForce tif = TimeInForce::Day, std::uint32_t account = 0) {
    BookOrder result;
    result.order_id = id;
    // By default every order belongs to a different account.
    result.account_key = account != 0 ? account : static_cast<std::uint32_t>(id);
    result.side = side;
    result.tif = tif;
    result.price = price;
    result.quantity = quantity;
    return result;
}

TEST(OrderBookTest, RestsDayOrderThatDoesNotCross) {
    OrderBook book;
    const MatchResult result = book.add(order(1, Side::Buy, 10, 100));
    EXPECT_EQ(result.resting_qty, 10);
    EXPECT_TRUE(result.fills.empty());
    EXPECT_EQ(book.best(Side::Buy), 100);
    EXPECT_EQ(book.best(Side::Sell), 0);
}

TEST(OrderBookTest, FillsBestPriceFirst) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 102));
    book.add(order(2, Side::Sell, 10, 101));
    const MatchResult result = book.add(order(3, Side::Buy, 5, 105));
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].maker_order_id, 2u);
    EXPECT_EQ(result.fills[0].price, 101);
}

TEST(OrderBookTest, FillsOldestOrderFirstAtSamePrice) {
    OrderBook book;
    book.add(order(1, Side::Buy, 10, 100));
    book.add(order(2, Side::Buy, 10, 100));
    const MatchResult result = book.add(order(3, Side::Sell, 15, 100));
    ASSERT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.fills[0].maker_order_id, 1u);
    EXPECT_EQ(result.fills[1].maker_order_id, 2u);
    EXPECT_EQ(result.fills[1].quantity, 5);
}

TEST(OrderBookTest, ReportsLevelStateAfterEachFill) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 101));
    const MatchResult result = book.add(order(3, Side::Buy, 15, 101));
    ASSERT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.fills[0].level_quantity, 10);
    EXPECT_EQ(result.fills[0].level_orders, 1u);
    EXPECT_EQ(result.fills[1].level_quantity, 5);
    EXPECT_EQ(result.fills[1].level_orders, 1u);
}

TEST(OrderBookTest, KeepsPartiallyFilledMakerAtTheFront) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 101));
    book.add(order(3, Side::Buy, 4, 101));
    const MatchResult result = book.add(order(4, Side::Buy, 4, 101));
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].maker_order_id, 1u);
}

TEST(OrderBookTest, SweepsSeveralLevelsAndRestsTheRemainder) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 102));
    book.add(order(3, Side::Sell, 10, 104));
    const MatchResult result = book.add(order(4, Side::Buy, 25, 103));
    EXPECT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.resting_qty, 5);
    EXPECT_EQ(book.best(Side::Buy), 103);
    EXPECT_EQ(book.best(Side::Sell), 104);
}

TEST(OrderBookTest, CancelFromMiddleKeepsTheOthersInOrder) {
    OrderBook book;
    book.add(order(1, Side::Buy, 10, 100));
    book.add(order(2, Side::Buy, 20, 100));
    book.add(order(3, Side::Buy, 30, 100));
    EXPECT_EQ(book.cancel(2), 20);
    EXPECT_EQ(book.level(Side::Buy, 100).quantity, 40);
    const MatchResult result = book.add(order(4, Side::Sell, 40, 100));
    ASSERT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.fills[0].maker_order_id, 1u);
    EXPECT_EQ(result.fills[1].maker_order_id, 3u);
}

TEST(OrderBookTest, CancelOfLastOrderRemovesTheLevel) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    EXPECT_EQ(book.cancel(1), 10);
    EXPECT_EQ(book.cancel(1), 0);
    EXPECT_TRUE(book.depth(Side::Sell, 10).empty());
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBookTest, ReduceKeepsTimePriority) {
    OrderBook book;
    book.add(order(1, Side::Buy, 10, 100));
    book.add(order(2, Side::Buy, 10, 100));
    EXPECT_TRUE(book.reduce(1, 3));
    EXPECT_EQ(book.level(Side::Buy, 100).quantity, 13);
    const MatchResult result = book.add(order(3, Side::Sell, 3, 100));
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].maker_order_id, 1u);
}

TEST(OrderBookTest, ReduceRefusesToRaiseOrEmptyAnOrder) {
    OrderBook book;
    book.add(order(1, Side::Buy, 10, 100));
    EXPECT_FALSE(book.reduce(1, 10));
    EXPECT_FALSE(book.reduce(1, 11));
    EXPECT_FALSE(book.reduce(1, 0));
    EXPECT_FALSE(book.reduce(2, 1));
    EXPECT_EQ(book.level(Side::Buy, 100).quantity, 10);
}

TEST(OrderBookTest, CancelsImmediateOrCancelRemainder) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    const MatchResult result =
        book.add(order(2, Side::Buy, 15, 101, TimeInForce::ImmediateOrCancel));
    EXPECT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.cancelled_qty, 5);
    EXPECT_EQ(result.cancel_reason, CancelReason::ImmediateOrCancelRemainder);
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBookTest, FillOrKillDoesNothingWhenNotFillableInFull) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 103));
    const MatchResult result = book.add(order(3, Side::Buy, 15, 102, TimeInForce::FillOrKill));
    EXPECT_TRUE(result.fills.empty());
    EXPECT_EQ(result.cancelled_qty, 15);
    EXPECT_EQ(result.cancel_reason, CancelReason::FillOrKillNotFillable);
    EXPECT_EQ(book.level(Side::Sell, 101).quantity, 10);
}

TEST(OrderBookTest, FillOrKillFillsAcrossLevels) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 102));
    const MatchResult result = book.add(order(3, Side::Buy, 20, 102, TimeInForce::FillOrKill));
    EXPECT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.cancelled_qty, 0);
}

TEST(OrderBookTest, SelfTradeCancelsTheRestOfTheIncomingOrder) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 102, TimeInForce::Day, 7));
    const MatchResult result = book.add(order(3, Side::Buy, 25, 105, TimeInForce::Day, 7));
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.cancelled_qty, 15);
    EXPECT_EQ(result.cancel_reason, CancelReason::SelfTradePrevention);
    EXPECT_EQ(result.resting_qty, 0);
    EXPECT_EQ(book.level(Side::Sell, 102).quantity, 10);
}

TEST(OrderBookTest, FillOrKillThatWouldHitItsOwnOrderDoesNotTrade) {
    OrderBook book;
    book.add(order(1, Side::Sell, 10, 101));
    book.add(order(2, Side::Sell, 10, 102, TimeInForce::Day, 7));
    const MatchResult result = book.add(order(3, Side::Buy, 15, 105, TimeInForce::FillOrKill, 7));
    EXPECT_TRUE(result.fills.empty());
    EXPECT_EQ(result.cancelled_qty, 15);
    EXPECT_EQ(result.cancel_reason, CancelReason::SelfTradePrevention);
}

TEST(OrderBookTest, DepthListsBestLevelsFirst) {
    OrderBook book;
    book.add(order(1, Side::Buy, 10, 99));
    book.add(order(2, Side::Buy, 10, 100));
    book.add(order(3, Side::Buy, 10, 98));
    const auto levels = book.depth(Side::Buy, 2);
    ASSERT_EQ(levels.size(), 2u);
    EXPECT_EQ(levels[0].price, 100);
    EXPECT_EQ(levels[1].price, 99);
}

}  // namespace
}  // namespace exch
