#pragma once

#include <cstdint>
#include <string_view>

namespace exch {

enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { Day, ImmediateOrCancel, FillOrKill };
enum class OrderStatus : std::uint8_t { New, PartiallyFilled, Filled, Cancelled, Rejected };
enum class ExecType : std::uint8_t { New, Trade, Cancelled, Replaced, Rejected };

enum class RejectReason : std::uint8_t {
    None,
    UnknownSymbol,
    InvalidQuantity,
    InvalidPrice,
    DuplicateClOrdId,
    UnknownOrder,
    OrderClosed,
    PriceOutsideCircuit,
    MaxOrderQuantity,
    MaxOrderNotional,
    MaxPosition,
    MaxAccountNotional,
    InsufficientMargin,
    QuantityBelowFilled,
    Unsupported,
};

// Why an order was cancelled by the engine rather than by its owner.
enum class CancelReason : std::uint8_t {
    None,
    UserRequested,
    ImmediateOrCancelRemainder,
    FillOrKillNotFillable,
    SelfTradePrevention,
};

constexpr Side opposite(Side side) {
    return side == Side::Buy ? Side::Sell : Side::Buy;
}

constexpr std::string_view to_string(Side side) {
    return side == Side::Buy ? "BUY" : "SELL";
}

constexpr std::string_view to_string(OrderType type) {
    return type == OrderType::Limit ? "LIMIT" : "MARKET";
}

constexpr std::string_view to_string(TimeInForce tif) {
    switch (tif) {
        case TimeInForce::Day: return "DAY";
        case TimeInForce::ImmediateOrCancel: return "IOC";
        case TimeInForce::FillOrKill: return "FOK";
    }
    return "DAY";
}

constexpr std::string_view to_string(OrderStatus status) {
    switch (status) {
        case OrderStatus::New: return "NEW";
        case OrderStatus::PartiallyFilled: return "PARTIALLY_FILLED";
        case OrderStatus::Filled: return "FILLED";
        case OrderStatus::Cancelled: return "CANCELLED";
        case OrderStatus::Rejected: return "REJECTED";
    }
    return "REJECTED";
}

constexpr std::string_view to_string(ExecType type) {
    switch (type) {
        case ExecType::New: return "NEW";
        case ExecType::Trade: return "TRADE";
        case ExecType::Cancelled: return "CANCELLED";
        case ExecType::Replaced: return "REPLACED";
        case ExecType::Rejected: return "REJECTED";
    }
    return "REJECTED";
}

// Human-readable text, sent verbatim to clients (FIX tag 58, JSON "text").
constexpr std::string_view to_string(RejectReason reason) {
    switch (reason) {
        case RejectReason::None: return "";
        case RejectReason::UnknownSymbol: return "Unknown symbol";
        case RejectReason::InvalidQuantity: return "Quantity must be a positive whole number";
        case RejectReason::InvalidPrice: return "Price is not a valid multiple of the tick size";
        case RejectReason::DuplicateClOrdId: return "Duplicate ClOrdID";
        case RejectReason::UnknownOrder: return "Unknown order";
        case RejectReason::OrderClosed: return "Order is already closed";
        case RejectReason::PriceOutsideCircuit: return "Price is outside the circuit limits";
        case RejectReason::MaxOrderQuantity: return "Exceeds maximum quantity per order";
        case RejectReason::MaxOrderNotional: return "Exceeds maximum value per order";
        case RejectReason::MaxPosition: return "Exceeds maximum position for symbol";
        case RejectReason::MaxAccountNotional: return "Exceeds maximum account exposure";
        case RejectReason::InsufficientMargin: return "Insufficient margin";
        case RejectReason::QuantityBelowFilled: return "New quantity must exceed filled quantity";
        case RejectReason::Unsupported: return "Order type or time in force not supported";
    }
    return "";
}

constexpr std::string_view to_string(CancelReason reason) {
    switch (reason) {
        case CancelReason::None: return "";
        case CancelReason::UserRequested: return "Cancelled by user";
        case CancelReason::ImmediateOrCancelRemainder: return "Unfilled remainder cancelled";
        case CancelReason::FillOrKillNotFillable: return "Not fillable in full";
        case CancelReason::SelfTradePrevention: return "Self-trade prevented";
    }
    return "";
}

}  // namespace exch
