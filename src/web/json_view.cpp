#include "json_view.h"

namespace exch::web {

using nlohmann::json;

namespace {

json levels_json(const std::vector<BookLevel>& levels) {
    json out = json::array();
    for (const BookLevel& level : levels) {
        out.push_back({to_double(level.price), level.quantity, level.order_count});
    }
    return out;
}

}  // namespace

json instrument_json(const Instrument& instrument) {
    return {{"symbol", instrument.symbol},
            {"tick_size", to_double(instrument.tick_size)},
            {"reference_price", to_double(instrument.reference_price)},
            {"lower_circuit", to_double(instrument.lower_circuit)},
            {"upper_circuit", to_double(instrument.upper_circuit)}};
}

json book_json(const BookSnapshot& book) {
    return {{"seq", book.seq},
            {"bids", levels_json(book.bids)},
            {"asks", levels_json(book.asks)},
            {"last", to_double(book.last_trade_price)},
            {"volume", book.volume}};
}

json trade_json(const TradePrint& trade) {
    return {{"id", trade.trade_id},
            {"symbol", trade.symbol},
            {"price", to_double(trade.price)},
            {"quantity", trade.quantity},
            {"side", to_string(trade.aggressor)},
            {"ts", trade.timestamp_ns / 1'000'000}};
}

json order_json(const OrderRow& order) {
    return {{"cl_ord_id", order.cl_ord_id},
            {"order_id", order.order_id},
            {"symbol", order.symbol},
            {"side", to_string(order.side)},
            {"type", to_string(order.type)},
            {"tif", to_string(order.tif)},
            {"status", to_string(order.status)},
            {"price", to_double(order.price)},
            {"quantity", order.quantity},
            {"filled", order.filled},
            {"leaves", order.leaves},
            {"avg_px", order.avg_px},
            {"text", order.text},
            {"ts", order.ts_ms}};
}

json portfolio_json(const AccountView& account) {
    json positions = json::array();
    for (const PositionView& position : account.positions) {
        positions.push_back({{"symbol", position.symbol},
                             {"net_qty", position.net_qty},
                             {"avg_cost", position.avg_cost},
                             {"mark", position.mark_price},
                             {"realized", position.realized_pnl},
                             {"unrealized", position.unrealized_pnl}});
    }
    return {{"positions", std::move(positions)},    {"realized", account.realized_pnl},
            {"unrealized", account.unrealized_pnl}, {"exposure", account.exposure},
            {"margin_used", account.margin_used},   {"margin_available", account.margin_available}};
}

json stats_json(const EngineStats& stats, double requests_per_sec) {
    return {{"orders", stats.orders},
            {"cancels", stats.cancels},
            {"replaces", stats.replaces},
            {"rejects", stats.rejects},
            {"trades", stats.trades},
            {"requests_per_sec", requests_per_sec},
            {"p50_us", static_cast<double>(stats.latency_p50_ns) / 1000.0},
            {"p99_us", static_cast<double>(stats.latency_p99_ns) / 1000.0}};
}

json simulator_json(bool available, bool paused, double speed) {
    return {{"available", available}, {"paused", paused}, {"speed", speed}};
}

}  // namespace exch::web
