// QuickFIX pulls in winsock, so it must precede anything that might include windows.h.
#include "fix/fix_gateway.h"

#include <quickfix/Application.h>
#include <quickfix/DataDictionary.h>
#include <quickfix/DataDictionaryProvider.h>
#include <quickfix/FieldConvertors.h>
#include <quickfix/MessageStore.h>
#include <quickfix/Session.h>
#include <quickfix/SessionSettings.h>
#include <quickfix/ThreadedSocketAcceptor.h>
#include <quickfix/fix42/MarketDataRequest.h>
#include <quickfix/fix42/MarketDataRequestReject.h>
#include <quickfix/fix42/MessageCracker.h>
#include <quickfix/fix42/NewOrderSingle.h>
#include <quickfix/fix42/OrderCancelReplaceRequest.h>
#include <quickfix/fix42/OrderCancelRequest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

#include "fix_mapping.h"
#include "fix_outbox.h"
#include "md_subscription.h"

namespace exch {
namespace {

// Far beyond any real book, so a mirror built from it is complete.
constexpr std::size_t kAllLevels = 1'000'000;
constexpr std::size_t kMaxSubscriptionsPerSession = 64;
constexpr double kMaxHeartbeatSeconds = 24 * 60 * 60;
// How long stop() waits for Logout replies, and then for dropped connections to end.
constexpr std::chrono::milliseconds kLogoutGrace{1500};
constexpr std::chrono::milliseconds kDropGrace{1000};

std::optional<std::string> optional_field(const FIX::FieldMap& message, int tag) {
    if (!message.isSetField(tag)) return std::nullopt;
    return message.getField(tag);
}

// Throws FieldNotFound, which QuickFIX turns into a standard reject.
std::string required_field(const FIX::FieldMap& message, int tag) {
    return message.getField(tag);
}

// NaN for text that is not a plain decimal number.
double to_number(const std::string& text) {
    try {
        return FIX::DoubleConvertor::convert(text);
    } catch (const FIX::FieldConvertError&) {
        return std::numeric_limits<double>::quiet_NaN();
    }
}

bool parse_price(const std::string& text, Price& out) {
    return price_from_double(to_number(text), out);
}

bool parse_quantity(const std::string& text, Quantity& out) {
    const double value = to_number(text);
    // Sign and zero are left for the exchange to reject.
    if (!std::isfinite(value) || value != std::floor(value) ||
        std::fabs(value) > static_cast<double>(kMaxQuantity)) {
        return false;
    }
    out = static_cast<Quantity>(value);
    return true;
}

bool parse_side(const std::string& text, Side& out) {
    if (text == "1") {
        out = Side::Buy;
    } else if (text == "2") {
        out = Side::Sell;
    } else {
        return false;
    }
    return true;
}

bool parse_ord_type(const std::string& text, OrderType& out) {
    if (text == "1") {
        out = OrderType::Market;
    } else if (text == "2") {
        out = OrderType::Limit;
    } else {
        return false;
    }
    return true;
}

bool parse_tif(const std::string& text, TimeInForce& out) {
    if (text == "0") {
        out = TimeInForce::Day;
    } else if (text == "3") {
        out = TimeInForce::ImmediateOrCancel;
    } else if (text == "4") {
        out = TimeInForce::FillOrKill;
    } else {
        return false;
    }
    return true;
}

// Without a dictionary QuickFIX rejects the repeated tags of a MarketDataRequest.
// This one only describes its two groups and adds no validation.
std::shared_ptr<FIX::DataDictionary> market_data_groups() {
    FIX::DataDictionary symbols;
    for (const int tag : {55, 65, 48, 22, 167, 207}) symbols.addField(tag);
    FIX::DataDictionary entry_types;
    entry_types.addField(269);

    auto dictionary = std::make_shared<FIX::DataDictionary>();
    dictionary->addGroup("V", 146, 55, symbols);
    dictionary->addGroup("V", 267, 269, entry_types);
    // Field order is built lazily without a lock, and every connection thread parses
    // with this one object, so build it now.
    for (const int group : {146, 267}) {
        int delimiter = 0;
        const FIX::DataDictionary* fields = nullptr;
        if (dictionary->getGroup("V", group, delimiter, fields)) fields->getOrderedFields();
    }
    return dictionary;
}

}  // namespace

class FixGateway::Impl final : public FIX::Application, public FIX42::MessageCracker {
public:
    Impl(Exchange& exchange, std::string config_path)
        : exchange_(exchange), config_path_(std::move(config_path)) {}

    ~Impl() override { stop(); }

    void start() {
        if (acceptor_) throw std::runtime_error("FIX gateway already started");
        try {
            settings_ = std::make_unique<FIX::SessionSettings>(config_path_);
            auto acceptor =
                std::make_unique<FIX::ThreadedSocketAcceptor>(*this, store_factory_, *settings_);

            FIX::DataDictionaryProvider dictionaries;
            dictionaries.addTransportDataDictionary(FIX::BeginString("FIX.4.2"),
                                                    market_data_groups());
            for (const FIX::SessionID& id : settings_->getSessions()) {
                FIX::Session* session = FIX::Session::lookupSession(id);
                if (!session) continue;
                session->setDataDictionaryProvider(dictionaries);
                // Sessions reset on logon, so stored messages would never be resent.
                session->setPersistMessages(false);
            }
            // Set before start(): a client may log on as soon as the port is open.
            acceptor_ptr_ = acceptor.get();
            acceptor->start();
            acceptor_ = std::move(acceptor);
        } catch (const std::exception& error) {
            throw std::runtime_error("FIX gateway (" + config_path_ + "): " + error.what());
        }
    }

    void stop() {
        if (!acceptor_ || stopped_.exchange(true)) return;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            stopping_ = true;
            const auto all_gone = [this] { return clients_.empty(); };
            for (auto& [account, client] : clients_) client.session->logout();
            if (!client_gone_.wait_for(lock, kLogoutGrace, all_gone)) {
                for (auto& [account, client] : clients_) client.outbox->close();
                client_gone_.wait_for(lock, kDropGrace, all_gone);
            }
        }
        acceptor_->stop(true);

        std::vector<std::shared_ptr<fix::Outbox>> finished;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [account, client] : clients_) retired_.push_back(std::move(client.outbox));
        clients_.clear();
        finished.swap(retired_);
    }

    void on_execution(const ExecutionReport& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto client = clients_.find(event.account);
        if (client != clients_.end()) {
            client->second.outbox->push(fix::execution_report(event));
        }
    }

    void on_cancel_reject(const CancelReject& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto client = clients_.find(event.account);
        if (client != clients_.end()) {
            client->second.outbox->push(fix::order_cancel_reject(event));
        }
    }

    void on_book_delta(const BookDelta& event) {
        publish(event.symbol,
                [&](fix::Subscription& subscription, fix::BookView& view, FIX::Message& out) {
                    return view.apply(subscription.req_id, event, out);
                });
    }

    void on_trade(const TradePrint& event) {
        publish(event.symbol,
                [&](fix::Subscription& subscription, fix::BookView&, FIX::Message& out) {
                    out = fix::trade_update(subscription.req_id, event);
                    return true;
                });
    }

    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& id) override {
        const std::string account = id.getTargetCompID().getValue();
        FIX::Session* session = FIX::Session::lookupSession(id);
        if (!session) return;

        // Join the workers of earlier connections first, so none of their messages can
        // reach this one.
        std::vector<std::shared_ptr<fix::Outbox>> finished;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            finished.swap(retired_);
        }
        finished.clear();

        auto outbox = std::make_shared<fix::Outbox>(
            *session, account, fix::SocketHandle::of_current_connection(*acceptor_ptr_));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) outbox->close();
            clients_[account] = Client{session, std::move(outbox), {}};
        }
        std::cout << "[FIX] " + account + " logged on" << std::endl;
    }

    // QuickFIX calls this with the session locked, which the outbox thread may be waiting
    // for, so the thread is joined later.
    void onLogout(const FIX::SessionID& id) override {
        const std::string account = id.getTargetCompID().getValue();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto client = clients_.find(account);
            if (client != clients_.end()) {
                client->second.outbox->close();
                retired_.push_back(std::move(client->second.outbox));
                clients_.erase(client);
            }
        }
        client_gone_.notify_all();
        std::cout << "[FIX] " + account + " logged out" << std::endl;
    }

    void toAdmin(FIX::Message&, const FIX::SessionID&) override {}
    void toApp(FIX::Message&, const FIX::SessionID&) override {}

    // QuickFIX stores HeartBtInt without checking it and fails later, when it is first used.
    void fromAdmin(const FIX::Message& message, const FIX::SessionID&) override {
        if (message.getHeader().getField(FIX::FIELD::MsgType) != FIX::MsgType_Logon) return;
        const double seconds =
            to_number(optional_field(message, FIX::FIELD::HeartBtInt).value_or(""));
        if (!(seconds >= 0 && seconds <= kMaxHeartbeatSeconds) || seconds != std::floor(seconds)) {
            throw FIX::RejectLogon("HeartBtInt must be a whole number from 0 to 86400");
        }
    }

    void fromApp(const FIX::Message& message, const FIX::SessionID& id) override {
        try {
            crack(static_cast<const FIX42::Message&>(message), id);
        } catch (const FIX::Exception&) {
            throw;
        } catch (const std::exception& error) {
            // Anything else would escape the connection thread and end the process.
            std::cerr << "[FIX] error handling a message from " << id.getTargetCompID().getValue()
                      << ": " << error.what() << std::endl;
        }
    }

    using FIX42::MessageCracker::onMessage;  // the other types are refused as unsupported

    void onMessage(const FIX42::NewOrderSingle& message, const FIX::SessionID& id) override {
        NewOrderRequest request;
        request.account = id.getTargetCompID().getValue();
        request.cl_ord_id = required_field(message, FIX::FIELD::ClOrdID);
        request.symbol = required_field(message, FIX::FIELD::Symbol);
        const std::string side = required_field(message, FIX::FIELD::Side);
        const std::string quantity = required_field(message, FIX::FIELD::OrderQty);
        const std::string ord_type = required_field(message, FIX::FIELD::OrdType);
        const auto tif = optional_field(message, FIX::FIELD::TimeInForce);

        const char* problem = nullptr;
        if (!parse_side(side, request.side)) {
            problem = "Unsupported side";
        } else if (!parse_ord_type(ord_type, request.type) ||
                   (tif && !parse_tif(*tif, request.tif))) {
            problem = to_string(RejectReason::Unsupported).data();
        } else if (!parse_quantity(quantity, request.quantity)) {
            problem = to_string(RejectReason::InvalidQuantity).data();
        } else if (request.type == OrderType::Limit) {
            const std::string price = required_field(message, FIX::FIELD::Price);
            if (!parse_price(price, request.price)) {
                problem = to_string(RejectReason::InvalidPrice).data();
            }
        }

        if (!problem) {
            exchange_.submit(request);
            return;
        }
        fix::ReportFields fields;
        fields.order_id = "NONE";
        fields.exec_id = "GW-" + std::to_string(++gateway_exec_id_);
        fields.cl_ord_id = request.cl_ord_id;
        fields.symbol = request.symbol;
        fields.side = side;
        fields.ord_type = ord_type;
        fields.tif = tif.value_or("");
        fields.order_qty = quantity;
        fields.price = optional_field(message, FIX::FIELD::Price).value_or("");
        fields.exec_type = fix::exec_type_tag(ExecType::Rejected, OrderStatus::Rejected);
        fields.status = fix::ord_status_tag(OrderStatus::Rejected);
        fields.text = problem;
        reply(id, fix::execution_report(fields));
    }

    void onMessage(const FIX42::OrderCancelRequest& message, const FIX::SessionID& id) override {
        CancelRequest request;
        request.account = id.getTargetCompID().getValue();
        request.cl_ord_id = required_field(message, FIX::FIELD::ClOrdID);
        request.orig_cl_ord_id = required_field(message, FIX::FIELD::OrigClOrdID);
        exchange_.cancel(request);
    }

    void onMessage(const FIX42::OrderCancelReplaceRequest& message,
                   const FIX::SessionID& id) override {
        ReplaceRequest request;
        request.account = id.getTargetCompID().getValue();
        request.cl_ord_id = required_field(message, FIX::FIELD::ClOrdID);
        request.orig_cl_ord_id = required_field(message, FIX::FIELD::OrigClOrdID);
        const std::string quantity = required_field(message, FIX::FIELD::OrderQty);
        const auto ord_type = optional_field(message, FIX::FIELD::OrdType);

        RejectReason problem = RejectReason::None;
        if (ord_type && *ord_type != "2") {
            problem = RejectReason::Unsupported;
        } else if (!parse_quantity(quantity, request.quantity)) {
            problem = RejectReason::InvalidQuantity;
        } else {
            const std::string price = required_field(message, FIX::FIELD::Price);
            if (!parse_price(price, request.price)) {
                problem = RejectReason::InvalidPrice;
            }
        }

        if (problem == RejectReason::None) {
            exchange_.replace(request);
            return;
        }
        CancelReject reject;
        reject.account = request.account;
        reject.cl_ord_id = request.cl_ord_id;
        reject.orig_cl_ord_id = request.orig_cl_ord_id;
        reject.is_replace = true;
        reject.reason = problem;
        if (const auto order = exchange_.find_order(request.account, request.orig_cl_ord_id)) {
            reject.order_id = order->order_id;
            reject.status = order->status;
        } else {
            reject.reason = RejectReason::UnknownOrder;
        }
        reply(id, fix::order_cancel_reject(reject));
    }

    void onMessage(const FIX42::MarketDataRequest& message, const FIX::SessionID& id) override {
        const std::string account = id.getTargetCompID().getValue();
        const std::string req_id = required_field(message, FIX::FIELD::MDReqID);
        const std::string kind = required_field(message, FIX::FIELD::SubscriptionRequestType);

        if (kind == "2") {
            unsubscribe(account, req_id);
            return;
        }
        if (kind != "0" && kind != "1") {
            reject_market_data(id, req_id, '4', "Unsupported subscription request type");
            return;
        }

        const std::string depth_text =
            optional_field(message, FIX::FIELD::MarketDepth).value_or("0");
        const double depth_value = to_number(depth_text);
        if (!(depth_value >= 0 && depth_value <= static_cast<double>(kAllLevels))) {
            reject_market_data(id, req_id, '5', "Unsupported market depth");
            return;
        }
        const auto depth = static_cast<std::size_t>(depth_value);

        std::vector<Symbol> symbols;
        FIX42::MarketDataRequest::NoRelatedSym group;
        const auto count = static_cast<int>(message.groupCount(FIX::FIELD::NoRelatedSym));
        for (int i = 1; i <= count; ++i) {
            message.getGroup(static_cast<unsigned>(i), group);
            const Symbol symbol = required_field(group, FIX::FIELD::Symbol);
            if (!is_listed(symbol)) {
                reject_market_data(id, req_id, '0', "Unknown symbol: " + symbol);
                return;
            }
            if (std::find(symbols.begin(), symbols.end(), symbol) == symbols.end()) {
                symbols.push_back(symbol);
            }
        }
        if (symbols.empty()) {
            reject_market_data(id, req_id, '0', "No symbols requested");
            return;
        }

        if (kind == "0") {
            for (const Symbol& symbol : symbols) {
                if (const auto book = exchange_.book(symbol, kAllLevels)) {
                    fix::BookView view;
                    reply(id, view.reset(req_id, *book, depth));
                }
            }
            return;
        }
        subscribe(id, req_id, symbols, depth);
    }

private:
    struct Client {
        FIX::Session* session = nullptr;
        std::shared_ptr<fix::Outbox> outbox;
        std::map<std::string, std::shared_ptr<fix::Subscription>> subscriptions;
    };

    // Books are read with mutex_ held, so no update can be queued ahead of a snapshot.
    // Deltas delivered later that the snapshot covers are dropped by sequence number.
    void subscribe(const FIX::SessionID& id, const std::string& req_id,
                   const std::vector<Symbol>& symbols, std::size_t depth) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = clients_.find(id.getTargetCompID().getValue());
            if (found == clients_.end()) return;
            Client& client = found->second;
            if (client.subscriptions.size() < kMaxSubscriptionsPerSession ||
                client.subscriptions.count(req_id) != 0) {
                auto subscription = std::make_shared<fix::Subscription>();
                subscription->req_id = req_id;
                for (const Symbol& symbol : symbols) {
                    if (const auto book = exchange_.book(symbol, kAllLevels)) {
                        client.outbox->push(
                            subscription->books[symbol].reset(req_id, *book, depth));
                    }
                }
                client.subscriptions[req_id] = std::move(subscription);
                return;
            }
        }
        reject_market_data(id, req_id, '2', "Too many subscriptions");
    }

    void unsubscribe(const std::string& account, const std::string& req_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto client = clients_.find(account);
        if (client != clients_.end()) client->second.subscriptions.erase(req_id);
    }

    template <typename Build>
    void publish(const Symbol& symbol, Build build) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [account, client] : clients_) {
            for (auto& [req_id, subscription] : client.subscriptions) {
                const auto view = subscription->books.find(symbol);
                if (view == subscription->books.end()) continue;
                FIX::Message message;
                if (build(*subscription, view->second, message)) {
                    client.outbox->push(std::move(message));
                }
            }
        }
    }

    void reply(const FIX::SessionID& id, FIX::Message message) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto client = clients_.find(id.getTargetCompID().getValue());
        if (client != clients_.end()) client->second.outbox->push(std::move(message));
    }

    void reject_market_data(const FIX::SessionID& id, const std::string& req_id, char reason,
                            const std::string& text) {
        FIX42::MarketDataRequestReject message;
        message.setField(FIX::FIELD::MDReqID, req_id);
        message.setField(FIX::FIELD::MDReqRejReason, std::string(1, reason));
        message.setField(FIX::FIELD::Text, text);
        reply(id, message);
    }

    bool is_listed(const Symbol& symbol) const {
        const auto& instruments = exchange_.instruments();
        return std::any_of(instruments.begin(), instruments.end(),
                           [&](const Instrument& listed) { return listed.symbol == symbol; });
    }

    Exchange& exchange_;
    const std::string config_path_;

    std::mutex mutex_;  // guards the three members below; never held during network I/O
    std::condition_variable client_gone_;
    std::map<AccountId, Client> clients_;
    std::vector<std::shared_ptr<fix::Outbox>> retired_;  // closed, not yet joined
    bool stopping_ = false;
    std::atomic<std::uint64_t> gateway_exec_id_{0};
    std::atomic<bool> stopped_{false};

    // The acceptor refers to the factory and settings, so it is destroyed first.
    FIX::MemoryStoreFactory store_factory_;
    std::unique_ptr<FIX::SessionSettings> settings_;
    std::unique_ptr<FIX::ThreadedSocketAcceptor> acceptor_;
    FIX::ThreadedSocketAcceptor* acceptor_ptr_ = nullptr;  // read by connection threads
};

FixGateway::FixGateway(Exchange& exchange, const std::string& session_config_path)
    : impl_(std::make_unique<Impl>(exchange, session_config_path)) {}

FixGateway::~FixGateway() = default;

void FixGateway::start() {
    impl_->start();
}
void FixGateway::stop() {
    impl_->stop();
}
void FixGateway::on_execution(const ExecutionReport& event) {
    impl_->on_execution(event);
}
void FixGateway::on_cancel_reject(const CancelReject& event) {
    impl_->on_cancel_reject(event);
}
void FixGateway::on_trade(const TradePrint& event) {
    impl_->on_trade(event);
}
void FixGateway::on_book_delta(const BookDelta& event) {
    impl_->on_book_delta(event);
}

}  // namespace exch
