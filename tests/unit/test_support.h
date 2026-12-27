#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <mutex>
#include <ostream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "exchange/events.h"
#include "exchange/exchange.h"

namespace exch::test {

inline constexpr const char* kSymbol = "ABC";
inline constexpr const char* kOtherSymbol = "XYZ";

// Reference 100.00, circuits 90.00 to 110.00, tick 0.05, margin rate 20%.
inline Instrument instrument(const Symbol& symbol) {
    Instrument result;
    result.symbol = symbol;
    result.tick_size = 5;
    result.reference_price = 10000;
    result.lower_circuit = 9000;
    result.upper_circuit = 11000;
    result.var_rate = 0.15;
    result.elm_rate = 0.05;
    return result;
}

inline ExchangeConfig config(const RiskLimits& limits = {}) {
    ExchangeConfig result;
    result.instruments = {instrument(kSymbol), instrument(kOtherSymbol)};
    result.default_limits = limits;
    return result;
}

using Event = std::variant<ExecutionReport, CancelReject, TradePrint, BookDelta>;

class Recorder final : public IExchangeListener {
public:
    void on_execution(const ExecutionReport& event) override { add(event); }
    void on_cancel_reject(const CancelReject& event) override { add(event); }
    void on_trade(const TradePrint& event) override { add(event); }
    void on_book_delta(const BookDelta& event) override { add(event); }

    // Call only once the threads that raise events have finished.
    [[nodiscard]] const std::vector<Event>& events() const { return events_; }

    template <typename T>
    [[nodiscard]] std::vector<T> all() const {
        std::vector<T> result;
        for (const Event& event : events_) {
            if (const T* typed = std::get_if<T>(&event)) result.push_back(*typed);
        }
        return result;
    }

    [[nodiscard]] std::vector<ExecutionReport> reports_for(const AccountId& account) const {
        std::vector<ExecutionReport> result;
        for (const ExecutionReport& report : all<ExecutionReport>()) {
            if (report.account == account) result.push_back(report);
        }
        return result;
    }

    // One short word per event, so that ordering can be asserted at a glance.
    [[nodiscard]] std::vector<std::string> trace() const {
        std::vector<std::string> result;
        for (const Event& event : events_) {
            if (const auto* report = std::get_if<ExecutionReport>(&event)) {
                result.push_back(std::string(to_string(report->exec_type)) + " " + report->account);
            } else if (std::get_if<CancelReject>(&event) != nullptr) {
                result.emplace_back("CANCEL_REJECT");
            } else if (std::get_if<TradePrint>(&event) != nullptr) {
                result.emplace_back("PRINT");
            } else {
                const auto& delta = std::get<BookDelta>(event);
                result.push_back("DELTA " + std::string(to_string(delta.side)) + " " +
                                 std::to_string(delta.price) + " " +
                                 std::to_string(delta.quantity));
            }
        }
        return result;
    }

    void clear() { events_.clear(); }

private:
    void add(Event event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }

    std::mutex mutex_;
    std::vector<Event> events_;
};

inline NewOrderRequest limit(const AccountId& account, const ClOrdId& id, Side side,
                             Quantity quantity, Price price, TimeInForce tif = TimeInForce::Day,
                             const Symbol& symbol = kSymbol) {
    NewOrderRequest request;
    request.account = account;
    request.cl_ord_id = id;
    request.symbol = symbol;
    request.side = side;
    request.tif = tif;
    request.price = price;
    request.quantity = quantity;
    return request;
}

inline NewOrderRequest market(const AccountId& account, const ClOrdId& id, Side side,
                              Quantity quantity, const Symbol& symbol = kSymbol) {
    NewOrderRequest request = limit(account, id, side, quantity, 0, TimeInForce::Day, symbol);
    request.type = OrderType::Market;
    return request;
}

// A path that does not exist yet; the file and its .damaged companion are removed afterwards.
class TempFile {
public:
    TempFile() {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = (std::filesystem::temp_directory_path() /
                 (std::string("exch_") + info->test_suite_name() + "_" + info->name() + "_" +
                  std::to_string(stamp)))
                    .string();
    }
    ~TempFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
        std::filesystem::remove(path_ + ".damaged", ignored);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    [[nodiscard]] const std::string& path() const { return path_; }

private:
    std::string path_;
};

}  // namespace exch::test
