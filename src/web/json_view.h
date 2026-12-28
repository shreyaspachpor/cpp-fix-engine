#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>

#include "exchange/exchange.h"

namespace exch::web {

// The dashboard's copy of one order, built from execution reports.
struct OrderRow {
    OrderId order_id = 0;
    ClOrdId cl_ord_id;
    Symbol symbol;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    TimeInForce tif = TimeInForce::Day;
    OrderStatus status = OrderStatus::New;
    Price price = 0;
    Quantity quantity = 0;
    Quantity filled = 0;
    Quantity leaves = 0;
    double avg_px = 0.0;
    std::string text;
    std::int64_t ts_ms = 0;
};

nlohmann::json instrument_json(const Instrument& instrument);
nlohmann::json book_json(const BookSnapshot& book);
nlohmann::json trade_json(const TradePrint& trade);
nlohmann::json order_json(const OrderRow& order);
nlohmann::json portfolio_json(const AccountView& account);
nlohmann::json stats_json(const EngineStats& stats, double requests_per_sec);
nlohmann::json simulator_json(bool available, bool paused, double speed);

}  // namespace exch::web
