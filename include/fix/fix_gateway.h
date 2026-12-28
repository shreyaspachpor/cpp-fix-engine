#pragma once

#include <memory>
#include <string>

#include "exchange/events.h"
#include "exchange/exchange.h"

namespace exch {

// FIX 4.2 acceptor. A session's account is its counterparty CompID, so clients can
// only see and change their own orders. QuickFIX types stay out of this header.
// Register it as an EventDispatcher sink.
class FixGateway final : public IExchangeListener {
public:
    FixGateway(Exchange& exchange, const std::string& session_config_path);
    ~FixGateway() override;

    void start();  // throws std::runtime_error on bad config or an unavailable port
    void stop();   // idempotent

    void on_execution(const ExecutionReport& event) override;
    void on_cancel_reject(const CancelReject& event) override;
    void on_trade(const TradePrint& event) override;
    void on_book_delta(const BookDelta& event) override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace exch
