#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

#include "matching/order_book.h"

namespace exch {
namespace {

// The simplest possible book: one vector in arrival order, searched linearly.
class NaiveBook {
public:
    MatchResult add(BookOrder taker) {
        MatchResult result;
        if (taker.tif == TimeInForce::FillOrKill) {
            NaiveBook trial = *this;
            BookOrder probe = taker;
            probe.tif = TimeInForce::ImmediateOrCancel;
            const MatchResult outcome = trial.add(probe);
            if (outcome.cancelled_qty > 0) {
                result.cancelled_qty = taker.quantity;
                result.cancel_reason = outcome.cancel_reason == CancelReason::SelfTradePrevention
                                           ? CancelReason::SelfTradePrevention
                                           : CancelReason::FillOrKillNotFillable;
                return result;
            }
        }
        while (taker.quantity > 0) {
            const auto best = best_match(taker);
            if (best == orders_.end()) break;
            if (best->account_key == taker.account_key) {
                result.cancel_reason = CancelReason::SelfTradePrevention;
                break;
            }
            const Quantity traded = std::min(taker.quantity, best->quantity);
            const OrderId maker_id = best->order_id;
            const Price price = best->price;
            const Side side = best->side;
            taker.quantity -= traded;
            best->quantity -= traded;
            if (best->quantity == 0) orders_.erase(best);
            const BookLevel after = level(side, price);
            result.fills.push_back({maker_id, price, traded, after.quantity, after.order_count});
        }
        if (taker.quantity == 0) return result;
        if (result.cancel_reason == CancelReason::None && taker.tif != TimeInForce::Day) {
            result.cancel_reason = CancelReason::ImmediateOrCancelRemainder;
        }
        if (result.cancel_reason != CancelReason::None) {
            result.cancelled_qty = taker.quantity;
        } else {
            orders_.push_back(taker);
            result.resting_qty = taker.quantity;
        }
        return result;
    }

    Quantity cancel(OrderId id) {
        const auto found = find(id);
        if (found == orders_.end()) return 0;
        const Quantity quantity = found->quantity;
        orders_.erase(found);
        return quantity;
    }

    bool reduce(OrderId id, Quantity quantity) {
        const auto found = find(id);
        if (found == orders_.end() || quantity <= 0 || quantity >= found->quantity) return false;
        found->quantity = quantity;
        return true;
    }

    [[nodiscard]] BookLevel level(Side side, Price price) const {
        BookLevel result{price, 0, 0};
        for (const BookOrder& order : orders_) {
            if (order.side != side || order.price != price) continue;
            result.quantity += order.quantity;
            ++result.order_count;
        }
        return result;
    }

private:
    using Iterator = std::vector<BookOrder>::iterator;

    Iterator find(OrderId id) {
        return std::find_if(orders_.begin(), orders_.end(),
                            [id](const BookOrder& order) { return order.order_id == id; });
    }

    // Best price, then earliest arrival.
    Iterator best_match(const BookOrder& taker) {
        const bool buying = taker.side == Side::Buy;
        auto best = orders_.end();
        for (auto it = orders_.begin(); it != orders_.end(); ++it) {
            if (it->side == taker.side) continue;
            if (buying ? it->price > taker.price : it->price < taker.price) continue;
            if (best == orders_.end() ||
                (buying ? it->price < best->price : it->price > best->price)) {
                best = it;
            }
        }
        return best;
    }

    std::vector<BookOrder> orders_;
};

void expect_same(const MatchResult& actual, const MatchResult& expected) {
    ASSERT_EQ(actual.fills.size(), expected.fills.size());
    for (std::size_t i = 0; i < actual.fills.size(); ++i) {
        EXPECT_EQ(actual.fills[i].maker_order_id, expected.fills[i].maker_order_id);
        EXPECT_EQ(actual.fills[i].price, expected.fills[i].price);
        EXPECT_EQ(actual.fills[i].quantity, expected.fills[i].quantity);
        EXPECT_EQ(actual.fills[i].level_quantity, expected.fills[i].level_quantity);
        EXPECT_EQ(actual.fills[i].level_orders, expected.fills[i].level_orders);
    }
    EXPECT_EQ(actual.resting_qty, expected.resting_qty);
    EXPECT_EQ(actual.cancelled_qty, expected.cancelled_qty);
    EXPECT_EQ(actual.cancel_reason, expected.cancel_reason);
}

TEST(OrderBookModelTest, MatchesNaiveBookOnRandomOperations) {
    constexpr Price kLow = 95;
    constexpr Price kHigh = 105;
    for (unsigned seed = 1; seed <= 20; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 random(seed);
        const auto pick = [&random](int low, int high) {
            return std::uniform_int_distribution<int>(low, high)(random);
        };
        OrderBook book;
        NaiveBook naive;
        OrderId next_id = 1;

        for (int step = 0; step < 1000; ++step) {
            SCOPED_TRACE("step " + std::to_string(step));
            const int action = pick(0, 9);
            const auto target = static_cast<OrderId>(pick(1, static_cast<int>(next_id)));
            if (action < 6) {
                BookOrder order;
                order.order_id = next_id++;
                order.account_key = static_cast<std::uint32_t>(pick(1, 5));
                order.side = pick(0, 1) == 0 ? Side::Buy : Side::Sell;
                order.tif = static_cast<TimeInForce>(std::max(0, pick(-5, 2)));
                order.price = pick(kLow, kHigh);
                order.quantity = pick(1, 50);
                expect_same(book.add(order), naive.add(order));
            } else if (action < 8) {
                EXPECT_EQ(book.cancel(target), naive.cancel(target));
            } else {
                const Quantity quantity = pick(1, 30);
                EXPECT_EQ(book.reduce(target, quantity), naive.reduce(target, quantity));
            }
            for (Price price = kLow; price <= kHigh; ++price) {
                for (const Side side : {Side::Buy, Side::Sell}) {
                    const BookLevel actual = book.level(side, price);
                    const BookLevel expected = naive.level(side, price);
                    ASSERT_EQ(actual.quantity, expected.quantity);
                    ASSERT_EQ(actual.order_count, expected.order_count);
                }
            }
            if (book.best(Side::Buy) != 0 && book.best(Side::Sell) != 0) {
                // Only self-trade prevention could leave a crossed book, and it does not rest.
                ASSERT_LT(book.best(Side::Buy), book.best(Side::Sell));
            }
            if (::testing::Test::HasFailure()) return;
        }
    }
}

}  // namespace
}  // namespace exch
