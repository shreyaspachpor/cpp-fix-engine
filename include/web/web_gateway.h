#pragma once

#include <memory>
#include <string>

#include "exchange/events.h"
#include "exchange/exchange.h"

namespace exch {

class MarketSimulator;

struct WebConfig {
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string web_root = "web";
    AccountId account = "WEB";
};

// Serves the dashboard, a JSON order API and a server-sent event stream.
// Register it as an EventDispatcher sink. See docs/ARCHITECTURE.md for the API.
class WebGateway final : public IExchangeListener {
public:
    // simulator may be null.
    WebGateway(Exchange& exchange, MarketSimulator* simulator, WebConfig config);
    ~WebGateway() override;

    void start();  // throws std::runtime_error if the port cannot be bound
    void stop();   // idempotent; closes open streams

    void on_execution(const ExecutionReport& event) override;
    void on_cancel_reject(const CancelReject& event) override;
    void on_trade(const TradePrint& event) override;
    void on_book_delta(const BookDelta& event) override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace exch
