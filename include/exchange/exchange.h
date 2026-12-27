#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "exchange/events.h"
#include "exchange/requests.h"
#include "risk/risk_config.h"
#include "risk/risk_engine.h"

namespace exch {

class Journal;

struct OrderView {
    OrderId order_id = 0;
    AccountId account;
    ClOrdId cl_ord_id;
    Symbol symbol;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    TimeInForce tif = TimeInForce::Day;
    OrderStatus status = OrderStatus::New;
    Price price = 0;
    Quantity order_qty = 0;
    Quantity cum_qty = 0;
    Quantity leaves_qty = 0;
    double avg_px = 0.0;
};

struct PositionView {
    Symbol symbol;
    Quantity net_qty = 0;  // negative when short
    double avg_cost = 0.0;
    double realized_pnl = 0.0;
    double unrealized_pnl = 0.0;  // marked to the last trade, else the reference price
    double mark_price = 0.0;
    Quantity open_buy_qty = 0;
    Quantity open_sell_qty = 0;
};

struct AccountView {
    AccountId account;
    std::vector<PositionView> positions;  // symbols the account has touched
    double realized_pnl = 0.0;
    double unrealized_pnl = 0.0;
    double exposure = 0.0;
    double margin_used = 0.0;
    double margin_available = 0.0;  // limit minus used; 0 when unlimited
};

struct EngineStats {
    std::uint64_t orders = 0;  // new-order requests, accepted or not
    std::uint64_t cancels = 0;
    std::uint64_t replaces = 0;
    std::uint64_t rejects = 0;
    std::uint64_t trades = 0;
    std::uint64_t latency_p50_ns = 0;  // submit/cancel/replace, excluding event delivery threads
    std::uint64_t latency_p99_ns = 0;
};

// Thread-safe facade. Each symbol is an independent shard with its own lock, so
// requests for different symbols match in parallel; requests for one symbol are
// serialised. Account state has a separate lock per account, always taken after
// the symbol lock and never while holding another account's.
class Exchange {
public:
    // listener and journal may be null and are not owned.
    explicit Exchange(ExchangeConfig config, IExchangeListener* listener = nullptr,
                      Journal* journal = nullptr,
                      std::unique_ptr<IRiskEngine> risk = std::make_unique<CashMarketRiskEngine>());
    ~Exchange();
    Exchange(const Exchange&) = delete;
    Exchange& operator=(const Exchange&) = delete;

    RequestResult submit(const NewOrderRequest& request);
    RequestResult cancel(const CancelRequest& request);
    RequestResult replace(const ReplaceRequest& request);

    // Rebuilds books, orders and positions from a journal. Call once, before any
    // other request. Emits no events and writes nothing to the journal.
    // Returns the number of commands applied.
    std::size_t recover(const std::string& journal_path);

    [[nodiscard]] const std::vector<Instrument>& instruments() const;
    [[nodiscard]] std::optional<BookSnapshot> book(const Symbol& symbol,
                                                   std::size_t depth = 10) const;
    // cl_ord_id may be any ClOrdID the order has carried.
    [[nodiscard]] std::optional<OrderView> find_order(const AccountId& account,
                                                      const ClOrdId& cl_ord_id) const;
    [[nodiscard]] std::vector<OrderView> open_orders(const AccountId& account) const;
    [[nodiscard]] AccountView account(const AccountId& account) const;
    [[nodiscard]] EngineStats stats() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace exch
