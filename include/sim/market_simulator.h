#pragma once

#include <memory>

#include "exchange/exchange.h"

namespace exch {

struct SimulatorConfig {
    std::uint64_t seed = 42;
    double speed = 1.0;  // 1.0 is about 35 requests per second per symbol
};

// Generates a believable market from in-process accounts: SIM-MM1 and SIM-MM2
// quote both sides around a mean-reverting fair price, SIM-FLOW takes liquidity.
class MarketSimulator {
public:
    MarketSimulator(Exchange& exchange, SimulatorConfig config = {});
    ~MarketSimulator();
    MarketSimulator(const MarketSimulator&) = delete;
    MarketSimulator& operator=(const MarketSimulator&) = delete;

    void start();  // seeds the books, then runs on a background thread
    void stop();   // idempotent

    void set_paused(bool paused);
    void set_speed(double speed);  // clamped to [0.1, 20]
    [[nodiscard]] bool paused() const;
    [[nodiscard]] double speed() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace exch
