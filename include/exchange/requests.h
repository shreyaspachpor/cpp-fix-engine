#pragma once

#include "common/enums.h"
#include "common/types.h"

namespace exch {

struct NewOrderRequest {
    AccountId account;
    ClOrdId cl_ord_id;
    Symbol symbol;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    TimeInForce tif = TimeInForce::Day;
    Price price = 0;  // ignored for market orders
    Quantity quantity = 0;
};

struct CancelRequest {
    AccountId account;
    ClOrdId cl_ord_id;       // identifies this request
    ClOrdId orig_cl_ord_id;  // identifies the order to cancel
};

struct ReplaceRequest {
    AccountId account;
    ClOrdId cl_ord_id;  // becomes the order's current ClOrdID on success
    ClOrdId orig_cl_ord_id;
    Price price = 0;
    Quantity quantity = 0;  // new total quantity, including shares already filled
};

// Synchronous outcome of a request. Full detail is delivered through IExchangeListener.
struct RequestResult {
    bool accepted = false;
    OrderId order_id = 0;
    RejectReason reason = RejectReason::None;
};

}  // namespace exch
