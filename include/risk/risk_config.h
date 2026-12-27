#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"

namespace exch {

struct Instrument {
    Symbol symbol;
    Price tick_size = 5;  // 0.05
    Price reference_price = 0;
    Price lower_circuit = 0;
    Price upper_circuit = 0;
    double var_rate = 0.0;  // value-at-risk margin, fraction of exposure
    double elm_rate = 0.0;  // extreme-loss margin, fraction of exposure
};

// A limit of 0 means "no limit".
struct RiskLimits {
    Quantity max_order_qty = 0;
    double max_order_notional = 0.0;
    Quantity max_position = 0;  // per symbol, long or short, including open orders
    double max_account_notional = 0.0;
    double available_margin = 0.0;
};

struct ExchangeConfig {
    std::vector<Instrument> instruments;
    RiskLimits default_limits;
    std::unordered_map<AccountId, RiskLimits> account_limits;  // overrides the default

    // Throws std::runtime_error naming the file and the offending field.
    static ExchangeConfig load_from_file(const std::string& path);

    const RiskLimits& limits_for(const AccountId& account) const;
};

}  // namespace exch
