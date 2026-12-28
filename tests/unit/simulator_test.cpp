#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "exchange/exchange.h"
#include "sim/market_simulator.h"

namespace exch {
namespace {

using namespace std::chrono_literals;

ExchangeConfig sim_config() {
    ExchangeConfig config;
    config.instruments = {{"INFY", 5, 150000, 135000, 165000, 0.12, 0.04},
                          {"TCS", 5, 320000, 288000, 352000, 0.12, 0.04}};
    return config;
}

SimulatorConfig fast() {
    SimulatorConfig config;
    config.speed = 20.0;
    return config;
}

std::uint64_t requests(const Exchange& exchange) {
    const EngineStats stats = exchange.stats();
    return stats.orders + stats.cancels + stats.replaces;
}

std::size_t open_orders(const Exchange& exchange) {
    return exchange.open_orders("SIM-MM1").size() + exchange.open_orders("SIM-MM2").size() +
           exchange.open_orders("SIM-FLOW").size();
}

void expect_two_sided_and_uncrossed(const Exchange& exchange) {
    for (const Instrument& instrument : exchange.instruments()) {
        const auto book = exchange.book(instrument.symbol, 20);
        ASSERT_TRUE(book.has_value());
        ASSERT_FALSE(book->bids.empty()) << instrument.symbol;
        ASSERT_FALSE(book->asks.empty()) << instrument.symbol;
        EXPECT_LT(book->bids.front().price, book->asks.front().price);
        EXPECT_GE(book->bids.back().price, instrument.lower_circuit);
        EXPECT_LE(book->asks.back().price, instrument.upper_circuit);
    }
}

TEST(MarketSimulator, SeedsDeepBooksOnStart) {
    Exchange exchange(sim_config());
    MarketSimulator simulator(exchange);
    simulator.set_paused(true);
    simulator.start();

    for (const Instrument& instrument : exchange.instruments()) {
        const auto book = exchange.book(instrument.symbol, 50);
        EXPECT_EQ(book->bids.size(), 50u);
        EXPECT_EQ(book->asks.size(), 50u);
    }
    expect_two_sided_and_uncrossed(exchange);
}

TEST(MarketSimulator, KeepsAHealthyBookWhileTrading) {
    Exchange exchange(sim_config());
    MarketSimulator simulator(exchange, fast());
    simulator.start();

    for (int sample = 0; sample < 20; ++sample) {
        std::this_thread::sleep_for(50ms);
        expect_two_sided_and_uncrossed(exchange);
        EXPECT_LE(open_orders(exchange), 2u * 2u * 140u);
    }
    EXPECT_GT(exchange.stats().trades, 0u);
}

TEST(MarketSimulator, DoesNothingWhilePaused) {
    Exchange exchange(sim_config());
    MarketSimulator simulator(exchange, fast());
    simulator.start();
    std::this_thread::sleep_for(100ms);

    simulator.set_paused(true);
    const std::uint64_t before = requests(exchange);
    std::this_thread::sleep_for(150ms);
    EXPECT_EQ(requests(exchange), before);

    simulator.set_paused(false);
    std::this_thread::sleep_for(150ms);
    EXPECT_GT(requests(exchange), before);
}

TEST(MarketSimulator, ClampsSpeed) {
    Exchange exchange(sim_config());
    MarketSimulator simulator(exchange);
    simulator.set_speed(1000);
    EXPECT_DOUBLE_EQ(simulator.speed(), 20.0);
    simulator.set_speed(0);
    EXPECT_DOUBLE_EQ(simulator.speed(), 0.1);
}

TEST(MarketSimulator, StopsPromptlyAndReplacesLeftoverOrders) {
    Exchange exchange(sim_config());
    std::size_t left_over = 0;
    {
        MarketSimulator first(exchange);
        first.set_speed(0.1);
        first.start();
        const auto begin = std::chrono::steady_clock::now();
        first.stop();
        EXPECT_LT(std::chrono::steady_clock::now() - begin, 500ms);
        left_over = open_orders(exchange);
    }
    const std::uint64_t rejects = exchange.stats().rejects;

    MarketSimulator second(exchange);
    second.set_paused(true);
    second.start();

    EXPECT_GE(exchange.stats().cancels, left_over);
    EXPECT_EQ(exchange.stats().rejects, rejects);
    expect_two_sided_and_uncrossed(exchange);
}

}  // namespace
}  // namespace exch
