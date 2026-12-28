#include "risk/risk_engine.h"

namespace exch {

namespace {
// Absorbs floating-point error so that a value exactly on a limit passes.
constexpr double kTolerance = 1e-6;

bool exceeds(double value, double limit) {
    return limit > 0.0 && value > limit + kTolerance;
}
}  // namespace

RejectReason CashMarketRiskEngine::check(const RiskLimits& limits, const Instrument& instrument,
                                         const RiskInput& input) const {
    // A market order is valued at the mark price, which is always inside the circuit.
    if (input.risk_price < instrument.lower_circuit ||
        input.risk_price > instrument.upper_circuit) {
        return RejectReason::PriceOutsideCircuit;
    }
    if (limits.max_order_qty > 0 && input.quantity > limits.max_order_qty) {
        return RejectReason::MaxOrderQuantity;
    }
    if (exceeds(static_cast<double>(input.quantity) * to_double(input.risk_price),
                limits.max_order_notional)) {
        return RejectReason::MaxOrderNotional;
    }
    if (!input.increases_exposure) return RejectReason::None;
    if (limits.max_position > 0 && input.projected_position > limits.max_position) {
        return RejectReason::MaxPosition;
    }
    if (exceeds(input.projected_notional, limits.max_account_notional)) {
        return RejectReason::MaxAccountNotional;
    }
    if (exceeds(input.projected_margin, limits.available_margin)) {
        return RejectReason::InsufficientMargin;
    }
    return RejectReason::None;
}

}  // namespace exch
