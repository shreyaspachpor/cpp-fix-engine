#pragma once

#include <algorithm>

#include "common/enums.h"
#include "common/types.h"

namespace exch {

// One account's holding in one symbol, with the open quantity reserved for live orders.
struct Position {
    Quantity net_qty = 0;  // negative when short
    double avg_cost = 0.0;
    double realized_pnl = 0.0;
    Quantity open_buy = 0;
    Quantity open_sell = 0;
    bool touched = false;

    Quantity& open(Side side) { return side == Side::Buy ? open_buy : open_sell; }

    // Largest absolute position reachable if one side of the open orders fills completely.
    [[nodiscard]] Quantity worst_case() const {
        return std::max({Quantity{0}, net_qty + open_buy, open_sell - net_qty});
    }

    // Average-cost accounting. A fill that crosses zero closes the old position and opens
    // the remainder at the fill price.
    void apply_fill(Side side, Quantity quantity, double price) {
        const Quantity signed_qty = side == Side::Buy ? quantity : -quantity;
        const Quantity held = net_qty < 0 ? -net_qty : net_qty;
        const bool adds = net_qty == 0 || (net_qty > 0) == (signed_qty > 0);
        if (adds) {
            avg_cost =
                (avg_cost * static_cast<double>(held) + price * static_cast<double>(quantity)) /
                static_cast<double>(held + quantity);
        } else {
            const double direction = net_qty > 0 ? 1.0 : -1.0;
            realized_pnl +=
                static_cast<double>(std::min(held, quantity)) * (price - avg_cost) * direction;
            if (quantity > held) avg_cost = price;
            if (quantity == held) avg_cost = 0.0;
        }
        net_qty += signed_qty;
    }
};

}  // namespace exch
