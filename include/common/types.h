#pragma once

#include <cmath>
#include <cstdint>
#include <string>

namespace exch {

using OrderId = std::uint64_t;
using TradeId = std::uint64_t;
using ExecId = std::uint64_t;
using SeqNum = std::uint64_t;
using AccountId = std::string;
using Symbol = std::string;
using ClOrdId = std::string;

using Quantity = std::int64_t;

// Prices are integers: 1 unit == 0.01 of the quote currency. Integer prices make
// price-level lookup exact; doubles appear only at the FIX/JSON boundary.
using Price = std::int64_t;
inline constexpr Price kPriceScale = 100;

// Upper bound on price and quantity accepted at any boundary. Keeps
// price * quantity well inside the int64 range.
inline constexpr Price kMaxPrice = 1'000'000'000;
inline constexpr Quantity kMaxQuantity = 1'000'000'000;

inline double to_double(Price price) {
    return static_cast<double>(price) / static_cast<double>(kPriceScale);
}

// Converts a decimal price to integer units. Returns false for NaN, infinity,
// out-of-range values and anything finer than 0.01.
inline bool price_from_double(double value, Price& out) {
    if (!std::isfinite(value) || std::fabs(value) > to_double(kMaxPrice)) return false;
    const double scaled = value * static_cast<double>(kPriceScale);
    const double rounded = std::round(scaled);
    if (std::fabs(scaled - rounded) > 1e-4) return false;
    out = static_cast<Price>(rounded);
    return true;
}

}  // namespace exch
