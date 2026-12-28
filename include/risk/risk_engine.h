#pragma once

#include "common/enums.h"
#include "common/types.h"
#include "risk/risk_config.h"

namespace exch {

// What the account would look like if the order under test were accepted.
struct RiskInput {
    Side side = Side::Buy;
    Quantity quantity = 0;            // shares this order would add to the open quantity
    Price risk_price = 0;             // limit price, or the mark price for market orders
    bool increases_exposure = true;   // false when the order can only reduce the position
    Quantity projected_position = 0;  // worst-case absolute position in the symbol
    double projected_notional = 0.0;  // worst-case exposure across all symbols
    double projected_margin = 0.0;    // worst-case margin across all symbols
};

// Swap in another implementation (e.g. SPAN for derivatives) without touching the engine.
class IRiskEngine {
public:
    virtual ~IRiskEngine() = default;
    [[nodiscard]] virtual RejectReason check(const RiskLimits& limits, const Instrument& instrument,
                                             const RiskInput& input) const = 0;
};

// Cash-market model: circuit limits, order size limits, position limit, VaR + ELM margin.
class CashMarketRiskEngine final : public IRiskEngine {
public:
    [[nodiscard]] RejectReason check(const RiskLimits& limits, const Instrument& instrument,
                                     const RiskInput& input) const override;
};

}  // namespace exch
