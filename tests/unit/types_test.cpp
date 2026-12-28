#include "common/types.h"

#include <gtest/gtest.h>

#include <limits>

namespace exch {
namespace {

TEST(PriceFromDoubleTest, ConvertsTwoDecimalPrices) {
    Price price = 0;
    ASSERT_TRUE(price_from_double(1499.95, price));
    EXPECT_EQ(price, 149995);
    ASSERT_TRUE(price_from_double(0.05, price));
    EXPECT_EQ(price, 5);
}

TEST(PriceFromDoubleTest, RefusesFinerThanOneHundredth) {
    Price price = 0;
    EXPECT_FALSE(price_from_double(100.005, price));
}

TEST(PriceFromDoubleTest, RefusesNanAndInfinity) {
    Price price = 0;
    EXPECT_FALSE(price_from_double(std::numeric_limits<double>::quiet_NaN(), price));
    EXPECT_FALSE(price_from_double(std::numeric_limits<double>::infinity(), price));
    EXPECT_FALSE(price_from_double(-std::numeric_limits<double>::infinity(), price));
}

TEST(PriceFromDoubleTest, RefusesOutOfRangeValues) {
    Price price = 0;
    EXPECT_FALSE(price_from_double(1e18, price));
    EXPECT_FALSE(price_from_double(-1e18, price));
}

}  // namespace
}  // namespace exch
