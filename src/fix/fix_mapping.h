#pragma once

#include <quickfix/Message.h>

#include <cstdint>
#include <string>

#include "exchange/events.h"

namespace exch::fix {

char side_tag(Side side);
char ord_type_tag(OrderType type);
char tif_tag(TimeInForce tif);
char ord_status_tag(OrderStatus status);
char exec_type_tag(ExecType type, OrderStatus status);
int cxl_rej_reason(RejectReason reason);

std::string format_price(Price price);

// Body of an ExecutionReport. Strings left empty are omitted, except order_id.
struct ReportFields {
    std::string order_id;
    std::string exec_id;
    std::string cl_ord_id;
    std::string orig_cl_ord_id;
    std::string symbol;
    std::string side;
    std::string ord_type;
    std::string tif;
    std::string order_qty;
    std::string price;
    char exec_type = '0';
    char status = '0';
    Quantity last_qty = 0;  // 32/31 are sent only when positive
    Price last_px = 0;
    Quantity cum_qty = 0;
    Quantity leaves_qty = 0;
    double avg_px = 0.0;
    std::string text;
    std::int64_t timestamp_ns = 0;  // 0 means now
};

FIX::Message execution_report(const ReportFields& fields);
FIX::Message execution_report(const ExecutionReport& event);
FIX::Message order_cancel_reject(const CancelReject& event);

}  // namespace exch::fix
