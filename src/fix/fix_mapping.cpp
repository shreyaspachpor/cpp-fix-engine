#include "fix_mapping.h"

#include <quickfix/FieldConvertors.h>
#include <quickfix/Fields.h>
#include <quickfix/fix42/ExecutionReport.h>
#include <quickfix/fix42/OrderCancelReject.h>

#include <chrono>
#include <ctime>

namespace exch::fix {
namespace {

std::string order_id_text(OrderId id) {
    return id == 0 ? "NONE" : std::to_string(id);
}

void set_if(FIX::Message& message, int tag, const std::string& value) {
    if (!value.empty()) message.setField(tag, value);
}

void set_char(FIX::Message& message, int tag, char value) {
    message.setField(tag, std::string(1, value));
}

void set_transact_time(FIX::Message& message, std::int64_t timestamp_ns) {
    if (timestamp_ns == 0) {
        timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    }
    const auto seconds = static_cast<std::time_t>(timestamp_ns / 1'000'000'000);
    const auto millis = static_cast<int>(timestamp_ns / 1'000'000 % 1000);
    message.setField(FIX::TransactTime(FIX::UtcTimeStamp(seconds, millis), 3));
}

}  // namespace

char side_tag(Side side) {
    return side == Side::Buy ? '1' : '2';
}

char ord_type_tag(OrderType type) {
    return type == OrderType::Market ? '1' : '2';
}

char tif_tag(TimeInForce tif) {
    switch (tif) {
        case TimeInForce::Day: return '0';
        case TimeInForce::ImmediateOrCancel: return '3';
        case TimeInForce::FillOrKill: return '4';
    }
    return '0';
}

char ord_status_tag(OrderStatus status) {
    switch (status) {
        case OrderStatus::New: return '0';
        case OrderStatus::PartiallyFilled: return '1';
        case OrderStatus::Filled: return '2';
        case OrderStatus::Cancelled: return '4';
        case OrderStatus::Rejected: return '8';
    }
    return '8';
}

char exec_type_tag(ExecType type, OrderStatus status) {
    switch (type) {
        case ExecType::New: return '0';
        case ExecType::Trade: return status == OrderStatus::Filled ? '2' : '1';
        case ExecType::Cancelled: return '4';
        case ExecType::Replaced: return '5';
        case ExecType::Rejected: return '8';
    }
    return '8';
}

int cxl_rej_reason(RejectReason reason) {
    if (reason == RejectReason::OrderClosed) return 0;
    if (reason == RejectReason::UnknownOrder) return 1;
    return 2;
}

std::string format_price(Price price) {
    const Price magnitude = price < 0 ? -price : price;
    const Price fraction = magnitude % kPriceScale;
    return (price < 0 ? "-" : "") + std::to_string(magnitude / kPriceScale) +
           (fraction < 10 ? ".0" : ".") + std::to_string(fraction);
}

FIX::Message execution_report(const ReportFields& fields) {
    FIX42::ExecutionReport message;
    message.setField(FIX::FIELD::OrderID, fields.order_id);
    message.setField(FIX::FIELD::ExecID, fields.exec_id);
    set_char(message, FIX::FIELD::ExecTransType, '0');
    set_char(message, FIX::FIELD::ExecType, fields.exec_type);
    set_char(message, FIX::FIELD::OrdStatus, fields.status);
    set_if(message, FIX::FIELD::ClOrdID, fields.cl_ord_id);
    set_if(message, FIX::FIELD::OrigClOrdID, fields.orig_cl_ord_id);
    set_if(message, FIX::FIELD::Symbol, fields.symbol);
    set_if(message, FIX::FIELD::Side, fields.side);
    set_if(message, FIX::FIELD::OrdType, fields.ord_type);
    set_if(message, FIX::FIELD::TimeInForce, fields.tif);
    set_if(message, FIX::FIELD::OrderQty, fields.order_qty);
    set_if(message, FIX::FIELD::Price, fields.price);
    if (fields.last_qty > 0) {
        message.setField(FIX::FIELD::LastShares, std::to_string(fields.last_qty));
        message.setField(FIX::FIELD::LastPx, format_price(fields.last_px));
    }
    message.setField(FIX::FIELD::CumQty, std::to_string(fields.cum_qty));
    message.setField(FIX::FIELD::LeavesQty, std::to_string(fields.leaves_qty));
    message.setField(FIX::FIELD::AvgPx, FIX::DoubleConvertor::convert(fields.avg_px));
    set_if(message, FIX::FIELD::Text, fields.text);
    set_transact_time(message, fields.timestamp_ns);
    return message;
}

FIX::Message execution_report(const ExecutionReport& event) {
    ReportFields fields;
    fields.order_id = order_id_text(event.order_id);
    fields.exec_id = std::to_string(event.exec_id);
    fields.cl_ord_id = event.cl_ord_id;
    fields.orig_cl_ord_id = event.orig_cl_ord_id;
    fields.symbol = event.symbol;
    fields.side = std::string(1, side_tag(event.side));
    fields.ord_type = std::string(1, ord_type_tag(event.type));
    fields.tif = std::string(1, tif_tag(event.tif));
    fields.order_qty = std::to_string(event.order_qty);
    if (event.type == OrderType::Limit) fields.price = format_price(event.price);
    fields.exec_type = exec_type_tag(event.exec_type, event.status);
    fields.status = ord_status_tag(event.status);
    if (event.exec_type == ExecType::Trade) {
        fields.last_qty = event.last_qty;
        fields.last_px = event.last_px;
    }
    fields.cum_qty = event.cum_qty;
    fields.leaves_qty = event.leaves_qty;
    fields.avg_px = event.avg_px;
    fields.text =
        std::string(event.reject_reason != RejectReason::None ? to_string(event.reject_reason)
                                                              : to_string(event.cancel_reason));
    fields.timestamp_ns = event.timestamp_ns;
    return execution_report(fields);
}

FIX::Message order_cancel_reject(const CancelReject& event) {
    FIX42::OrderCancelReject message;
    message.setField(FIX::FIELD::OrderID, order_id_text(event.order_id));
    message.setField(FIX::FIELD::ClOrdID, event.cl_ord_id);
    message.setField(FIX::FIELD::OrigClOrdID, event.orig_cl_ord_id);
    set_char(message, FIX::FIELD::OrdStatus, ord_status_tag(event.status));
    set_char(message, FIX::FIELD::CxlRejResponseTo, event.is_replace ? '2' : '1');
    message.setField(FIX::FIELD::CxlRejReason, std::to_string(cxl_rej_reason(event.reason)));
    set_if(message, FIX::FIELD::Text, std::string(to_string(event.reason)));
    set_transact_time(message, 0);
    return message;
}

}  // namespace exch::fix
