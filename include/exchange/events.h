#pragma once

#include <vector>

#include "common/enums.h"
#include "common/types.h"

namespace exch {

// Private: sent only to the account that owns the order.
struct ExecutionReport {
    ExecId exec_id = 0;
    ExecType exec_type = ExecType::New;
    OrderStatus status = OrderStatus::New;
    AccountId account;
    OrderId order_id = 0;
    ClOrdId cl_ord_id;
    ClOrdId orig_cl_ord_id;  // set for Cancelled (user requested) and Replaced
    Symbol symbol;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    TimeInForce tif = TimeInForce::Day;
    Price price = 0;
    Quantity order_qty = 0;
    Quantity last_qty = 0;  // this fill only
    Price last_px = 0;      // this fill only
    Quantity cum_qty = 0;
    Quantity leaves_qty = 0;  // 0 once the order is closed
    double avg_px = 0.0;      // volume-weighted fill price in currency units
    RejectReason reject_reason = RejectReason::None;
    CancelReason cancel_reason = CancelReason::None;
    std::int64_t timestamp_ns = 0;  // system_clock, since epoch
};

// Private: a cancel or replace request was refused; the original order is unchanged.
struct CancelReject {
    AccountId account;
    ClOrdId cl_ord_id;
    ClOrdId orig_cl_ord_id;
    OrderId order_id = 0;  // 0 when the order is unknown
    OrderStatus status = OrderStatus::Rejected;
    bool is_replace = false;
    RejectReason reason = RejectReason::None;
};

// Public: carries no account or order identity.
struct TradePrint {
    TradeId trade_id = 0;
    Symbol symbol;
    Price price = 0;
    Quantity quantity = 0;
    Side aggressor = Side::Buy;
    std::int64_t timestamp_ns = 0;
};

// Public: the new absolute state of one price level. quantity == 0 removes the level.
struct BookDelta {
    Symbol symbol;
    SeqNum seq = 0;  // per symbol, increments by exactly 1
    Side side = Side::Buy;
    Price price = 0;
    Quantity quantity = 0;
    std::uint32_t order_count = 0;
};

struct BookLevel {
    Price price = 0;
    Quantity quantity = 0;
    std::uint32_t order_count = 0;
};

// Consistent with every BookDelta whose seq <= this seq.
struct BookSnapshot {
    Symbol symbol;
    SeqNum seq = 0;
    std::vector<BookLevel> bids;  // best (highest) first
    std::vector<BookLevel> asks;  // best (lowest) first
    Price last_trade_price = 0;   // 0 when nothing has traded
    Quantity volume = 0;          // total shares traded
};

// Callbacks for one symbol arrive in order, on the thread that submitted the
// request, while that symbol's lock is held. Implementations must be quick and
// must not call back into Exchange. Use EventDispatcher for anything slower.
class IExchangeListener {
public:
    virtual ~IExchangeListener() = default;
    virtual void on_execution(const ExecutionReport&) {}
    virtual void on_cancel_reject(const CancelReject&) {}
    virtual void on_trade(const TradePrint&) {}
    virtual void on_book_delta(const BookDelta&) {}
};

}  // namespace exch
