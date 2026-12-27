#include <gtest/gtest.h>

#include <fstream>

#include "risk/risk_config.h"
#include "test_support.h"

namespace exch {
namespace {

using test::config;
using test::kOtherSymbol;
using test::kSymbol;
using test::limit;
using test::market;

constexpr Price kPar = 10000;  // 100.00

RejectReason submit(Exchange& exchange, const NewOrderRequest& request) {
    return exchange.submit(request).reason;
}

TEST(RiskTest, RefusesPriceOutsideCircuit) {
    Exchange exchange(config());
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 1, 11005)),
              RejectReason::PriceOutsideCircuit);
    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Sell, 1, 8995)),
              RejectReason::PriceOutsideCircuit);
    EXPECT_EQ(submit(exchange, limit("A", "3", Side::Buy, 1, 9000)), RejectReason::None);
    EXPECT_EQ(submit(exchange, limit("A", "4", Side::Sell, 1, 11000)), RejectReason::None);
}

TEST(RiskTest, EnforcesMaximumOrderQuantity) {
    RiskLimits limits;
    limits.max_order_qty = 100;
    Exchange exchange(config(limits));
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 101, kPar)),
              RejectReason::MaxOrderQuantity);
    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Buy, 100, kPar)), RejectReason::None);
}

TEST(RiskTest, EnforcesMaximumOrderNotional) {
    RiskLimits limits;
    limits.max_order_notional = 1000.0;
    Exchange exchange(config(limits));
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 11, kPar)),
              RejectReason::MaxOrderNotional);
    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Buy, 10, kPar)), RejectReason::None);
}

TEST(RiskTest, PositionLimitCountsOpenOrders) {
    RiskLimits limits;
    limits.max_position = 100;
    Exchange exchange(config(limits));
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 60, kPar)), RejectReason::None);
    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Buy, 41, kPar)), RejectReason::MaxPosition);
    EXPECT_EQ(submit(exchange, limit("A", "3", Side::Buy, 40, kPar)), RejectReason::None);
}

TEST(RiskTest, CancelReleasesTheReservation) {
    RiskLimits limits;
    limits.max_position = 100;
    Exchange exchange(config(limits));
    submit(exchange, limit("A", "1", Side::Buy, 100, kPar));
    ASSERT_TRUE(exchange.cancel({"A", "c1", "1"}).accepted);
    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Buy, 100, kPar)), RejectReason::None);
}

TEST(RiskTest, ReducingOrderIsAllowedWhenOverTheLimit) {
    RiskLimits limits;
    limits.available_margin = 2000.0;  // exactly 100 shares at 100.00 and 20%
    Exchange exchange(config(limits));
    submit(exchange, limit("A", "1", Side::Buy, 100, kPar));
    submit(exchange, limit("B", "1", Side::Sell, 100, kPar));
    // The price rise puts account A over its margin.
    submit(exchange, limit("C", "1", Side::Sell, 1, 11000));
    submit(exchange, limit("D", "1", Side::Buy, 1, 11000));
    ASSERT_GT(exchange.account("A").margin_used, limits.available_margin);

    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Sell, 100, 11000)), RejectReason::None);
    EXPECT_EQ(submit(exchange, limit("A", "3", Side::Buy, 1, 9000)),
              RejectReason::InsufficientMargin);
}

TEST(RiskTest, AccountNotionalSpansSymbols) {
    RiskLimits limits;
    limits.max_account_notional = 1500.0;
    Exchange exchange(config(limits));
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 10, kPar)), RejectReason::None);
    EXPECT_EQ(
        submit(exchange, limit("A", "2", Side::Sell, 6, kPar, TimeInForce::Day, kOtherSymbol)),
        RejectReason::MaxAccountNotional);
    EXPECT_EQ(
        submit(exchange, limit("A", "3", Side::Sell, 5, kPar, TimeInForce::Day, kOtherSymbol)),
        RejectReason::None);
}

TEST(RiskTest, MarginUsesBothRatesAtTheMarkPrice) {
    RiskLimits limits;
    limits.available_margin = 2000.0;
    Exchange exchange(config(limits));
    // The limit price does not matter: exposure is valued at the mark of 100.00.
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 101, 9000)),
              RejectReason::InsufficientMargin);
    EXPECT_EQ(submit(exchange, limit("A", "2", Side::Buy, 100, 9000)), RejectReason::None);
    EXPECT_DOUBLE_EQ(exchange.account("A").margin_used, 2000.0);
    EXPECT_DOUBLE_EQ(exchange.account("A").margin_available, 0.0);
}

TEST(RiskTest, ValuesMarketOrderAtTheMarkPrice) {
    RiskLimits limits;
    limits.max_order_notional = 1000.0;
    Exchange exchange(config(limits));
    EXPECT_EQ(submit(exchange, market("A", "1", Side::Buy, 11)), RejectReason::MaxOrderNotional);
    EXPECT_EQ(submit(exchange, market("A", "2", Side::Buy, 10)), RejectReason::None);
}

TEST(RiskTest, ZeroLimitsAreOff) {
    Exchange exchange(config());
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, kMaxQuantity, kPar)), RejectReason::None);
}

TEST(RiskTest, AccountOverrideReplacesTheDefault) {
    RiskLimits strict;
    strict.max_order_qty = 1;
    ExchangeConfig settings = config(strict);
    settings.account_limits["MM"] = RiskLimits{};
    Exchange exchange(settings);
    EXPECT_EQ(submit(exchange, limit("A", "1", Side::Buy, 2, kPar)),
              RejectReason::MaxOrderQuantity);
    EXPECT_EQ(submit(exchange, limit("MM", "1", Side::Buy, 2, kPar)), RejectReason::None);
}

class RiskConfigTest : public ::testing::Test {
protected:
    ExchangeConfig load(const std::string& text) {
        std::ofstream(file_.path()) << text;
        return ExchangeConfig::load_from_file(file_.path());
    }

    std::string error_for(const std::string& text) {
        try {
            load(text);
        } catch (const std::runtime_error& error) {
            return error.what();
        }
        return "";
    }

    static std::string with_instrument(const std::string& fields) {
        return R"({"instruments": [{"symbol": "ABC", "tick_size": 0.05, )" + fields +
               R"(}], "default_limits": {}})";
    }

    test::TempFile file_;
};

TEST_F(RiskConfigTest, LoadsTheSampleConfiguration) {
    const ExchangeConfig sample =
        ExchangeConfig::load_from_file(EXCH_SOURCE_DIR "/config/exchange.json");
    ASSERT_FALSE(sample.instruments.empty());
    EXPECT_EQ(sample.instruments[0].tick_size, 5);
    EXPECT_GT(sample.limits_for("anyone").max_order_qty, 0);
    EXPECT_EQ(sample.limits_for("SIM-MM1").max_order_qty, 0);
}

TEST_F(RiskConfigTest, NamesTheFileAndFieldOfAnOffGridPrice) {
    const std::string error = error_for(with_instrument(
        R"("reference_price": 100.01, "lower_circuit": 90, "upper_circuit": 110,
           "var_rate": 0.1, "elm_rate": 0.1)"));
    EXPECT_NE(error.find(file_.path()), std::string::npos) << error;
    EXPECT_NE(error.find("instruments[0].reference_price"), std::string::npos) << error;
}

TEST_F(RiskConfigTest, RefusesReferenceOutsideTheCircuits) {
    const std::string error = error_for(with_instrument(
        R"("reference_price": 100, "lower_circuit": 100, "upper_circuit": 110,
           "var_rate": 0.1, "elm_rate": 0.1)"));
    EXPECT_NE(error.find("lower_circuit"), std::string::npos) << error;
}

TEST_F(RiskConfigTest, RefusesRateAboveOne) {
    const std::string error = error_for(with_instrument(
        R"("reference_price": 100, "lower_circuit": 90, "upper_circuit": 110,
           "var_rate": 1.5, "elm_rate": 0.1)"));
    EXPECT_NE(error.find("var_rate"), std::string::npos) << error;
}

TEST_F(RiskConfigTest, RefusesNegativeLimit) {
    const std::string error = error_for(
        R"({"instruments": [{"symbol": "ABC", "tick_size": 0.05, "reference_price": 100,
            "lower_circuit": 90, "upper_circuit": 110, "var_rate": 0.1, "elm_rate": 0.1}],
            "default_limits": {"max_position": -1}})");
    EXPECT_NE(error.find("default_limits.max_position"), std::string::npos) << error;
}

TEST_F(RiskConfigTest, RefusesDuplicateSymbol) {
    const std::string one =
        R"({"symbol": "ABC", "tick_size": 0.05, "reference_price": 100, "lower_circuit": 90,
            "upper_circuit": 110, "var_rate": 0.1, "elm_rate": 0.1})";
    const std::string error =
        error_for(R"({"instruments": [)" + one + "," + one + R"(], "default_limits": {}})");
    EXPECT_NE(error.find("instruments[1].symbol"), std::string::npos) << error;
}

TEST_F(RiskConfigTest, ReportsAMissingFile) {
    EXPECT_THROW(ExchangeConfig::load_from_file(file_.path()), std::runtime_error);
}

}  // namespace
}  // namespace exch
