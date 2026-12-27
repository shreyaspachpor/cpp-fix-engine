#include "exchange/exchange.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "journal/journal.h"
#include "latency_histogram.h"
#include "matching/order_book.h"
#include "position.h"

namespace exch {

namespace {

// Trade and exec IDs are counter * kSymbolSlots + symbol index: unique across symbols, and stable
// when instruments are appended to the configuration between a run and its replay.
constexpr std::size_t kSymbolSlots = 1024;
// Slot for ExecIDs of orders refused before a shard was chosen.
constexpr std::size_t kUnroutedSlot = kSymbolSlots - 1;

// State written by different threads is kept at least this far apart, so that shards do
// not invalidate each other's cache lines.
constexpr std::size_t kCacheLine = 64;
constexpr std::size_t kStripes = 16;

struct Account;

struct Order {
    OrderId id = 0;
    Account* account = nullptr;
    ClOrdId cl_ord_id;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    TimeInForce tif = TimeInForce::Day;
    OrderStatus status = OrderStatus::New;
    Price price = 0;
    Quantity quantity = 0;
    Quantity cum = 0;
    Quantity leaves = 0;
    std::int64_t filled_value = 0;  // sum of price * quantity over all fills

    [[nodiscard]] double avg_px() const {
        return cum == 0 ? 0.0
                        : static_cast<double>(filled_value) / static_cast<double>(cum) /
                              static_cast<double>(kPriceScale);
    }
};

// What a ClOrdID refers to. order_id 0 marks an ID that is used up but names no order.
struct OrderRef {
    std::size_t shard = 0;
    OrderId order_id = 0;
};

struct Account {
    Account(AccountId account_name, std::uint32_t account_key, const RiskLimits& account_limits,
            std::size_t symbols)
        : name(std::move(account_name)),
          key(account_key),
          limits(account_limits),
          positions(symbols) {}

    const AccountId name;
    const std::uint32_t key;
    const RiskLimits limits;

    mutable std::mutex mutex;  // guards everything below
    std::vector<Position> positions;
    std::unordered_map<ClOrdId, OrderRef> cl_ord_ids;
    std::unordered_map<OrderId, std::size_t> open_orders;  // order id -> shard
};

struct alignas(kCacheLine) Counters {
    std::atomic<std::uint64_t> orders{0};
    std::atomic<std::uint64_t> cancels{0};
    std::atomic<std::uint64_t> replaces{0};
    std::atomic<std::uint64_t> rejects{0};
    std::atomic<std::uint64_t> trades{0};
    LatencyHistogram latency;
};

void increment(std::atomic<std::uint64_t>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
}

// A small number that is stable for the life of the calling thread.
std::size_t thread_slot() {
    static std::atomic<std::size_t> next{0};
    thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed);
    return slot;
}

struct alignas(kCacheLine) Shard {
    Shard(const Instrument& listed, std::size_t position)
        : instrument(listed), index(position), mark(listed.reference_price) {}

    const Instrument instrument;
    const std::size_t index;
    std::atomic<Price> mark;  // read without the shard lock when valuing other symbols

    mutable std::mutex mutex;  // guards everything below
    OrderBook book;
    std::unordered_map<OrderId, Order> orders;
    SeqNum seq = 0;
    std::uint64_t trade_count = 0;
    std::uint64_t exec_count = 0;
    Price last_trade = 0;
    Quantity volume = 0;
};

struct alignas(kCacheLine) AccountStripe {
    mutable std::shared_mutex mutex;
    std::unordered_map<AccountId, std::unique_ptr<Account>> accounts;
};

std::int64_t wall_clock_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool valid_quantity(Quantity quantity) {
    return quantity >= 1 && quantity <= kMaxQuantity;
}

bool valid_price(const Instrument& instrument, Price price) {
    return price > 0 && price <= kMaxPrice && price % instrument.tick_size == 0;
}

}  // namespace

class Exchange::Impl {
public:
    Impl(ExchangeConfig config, IExchangeListener* listener, Journal* journal,
         std::unique_ptr<IRiskEngine> risk)
        : config_(std::move(config)),
          listener_(listener),
          journal_(journal),
          risk_(std::move(risk)),
          // Seeded from the clock so that ExecIDs are not repeated after a restart.
          first_exec_id_(static_cast<ExecId>(wall_clock_ns() / 1'000'000'000) << 30U) {
        if (!risk_) throw std::invalid_argument("risk engine is required");
        if (config_.instruments.size() > kUnroutedSlot) {
            throw std::invalid_argument("too many instruments");
        }
        for (const Instrument& instrument : config_.instruments) {
            if (instrument.tick_size <= 0) {
                throw std::invalid_argument(instrument.symbol + ": tick size must be positive");
            }
            if (!symbols_.emplace(instrument.symbol, shards_.size()).second) {
                throw std::invalid_argument(instrument.symbol + ": listed twice");
            }
            shards_.push_back(std::make_unique<Shard>(instrument, shards_.size()));
        }
    }

    RequestResult submit(const NewOrderRequest& request, OrderId replayed_id, bool live);
    RequestResult cancel(const CancelRequest& request, bool live);
    RequestResult replace(const ReplaceRequest& request, bool live);
    std::size_t recover(const std::string& journal_path);

    [[nodiscard]] std::optional<BookSnapshot> book(const Symbol& symbol, std::size_t depth) const;
    [[nodiscard]] std::optional<OrderView> find_order(const AccountId& account,
                                                      const ClOrdId& cl_ord_id) const;
    [[nodiscard]] std::vector<OrderView> open_orders(const AccountId& account) const;
    [[nodiscard]] AccountView account_view(const AccountId& account) const;

    void record_latency(std::chrono::steady_clock::time_point start) {
        counters().latency.record(
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - start)
                                           .count()));
    }

    [[nodiscard]] EngineStats stats() const {
        EngineStats stats;
        LatencyHistogram::Counts latency{};
        for (const Counters& stripe : counters_) {
            stats.orders += stripe.orders.load(std::memory_order_relaxed);
            stats.cancels += stripe.cancels.load(std::memory_order_relaxed);
            stats.replaces += stripe.replaces.load(std::memory_order_relaxed);
            stats.rejects += stripe.rejects.load(std::memory_order_relaxed);
            stats.trades += stripe.trades.load(std::memory_order_relaxed);
            stripe.latency.add_to(latency);
        }
        stats.latency_p50_ns = LatencyHistogram::percentile(latency, 0.50);
        stats.latency_p99_ns = LatencyHistogram::percentile(latency, 0.99);
        return stats;
    }

    const ExchangeConfig config_;

private:
    [[nodiscard]] Counters& counters() { return counters_[thread_slot() % kStripes]; }
    [[nodiscard]] ExecId exec_id(std::uint64_t count, std::size_t slot) const {
        return first_exec_id_ + count * kSymbolSlots + slot;
    }
    AccountStripe& stripe_for(const AccountId& name);
    Account& account_for(const AccountId& name);
    [[nodiscard]] const Account* find_account(const AccountId& name) const;

    // Caller holds account.mutex. Fills in what the account would look like if the open
    // quantity on `side` of this symbol changed by `change`.
    void project(const Account& account, const Shard& shard, Side side, Quantity change,
                 RiskInput& input) const;

    void execute(Shard& shard, Order& order, bool live);
    void apply_fill(Shard& shard, Order& order, const Fill& fill);
    // Takes the unfilled quantity off the account and closes the order.
    void close_cancelled(Shard& shard, Order& order);

    void report(Shard& shard, const Order& order, ExecType type, bool live,
                const Fill* fill = nullptr, CancelReason cancel_reason = CancelReason::None,
                const ClOrdId* request_id = nullptr, const ClOrdId* previous_id = nullptr);
    // shard is null when the symbol is unknown; otherwise the caller holds its lock.
    void reject_new(Shard* shard, const NewOrderRequest& request, OrderId order_id,
                    RejectReason reason);
    RequestResult reject_change(const AccountId& account, const ClOrdId& cl_ord_id,
                                const ClOrdId& orig_cl_ord_id, const Order* order, bool is_replace,
                                RejectReason reason, bool live);
    void book_delta(Shard& shard, Side side, const BookLevel& level, bool live);

    [[nodiscard]] OrderView view(const Shard& shard, const Order& order) const;

    IExchangeListener* const listener_;
    Journal* const journal_;
    const std::unique_ptr<IRiskEngine> risk_;

    std::vector<std::unique_ptr<Shard>> shards_;
    std::unordered_map<Symbol, std::size_t> symbols_;  // read-only after construction

    std::array<AccountStripe, kStripes> accounts_;
    std::atomic<std::uint32_t> next_account_key_{1};

    alignas(kCacheLine) std::atomic<OrderId> next_order_id_{1};
    const ExecId first_exec_id_;
    std::atomic<std::uint64_t> unrouted_exec_count_{0};
    std::array<Counters, kStripes> counters_;
};

AccountStripe& Exchange::Impl::stripe_for(const AccountId& name) {
    return accounts_[std::hash<AccountId>{}(name) % kStripes];
}

Account& Exchange::Impl::account_for(const AccountId& name) {
    AccountStripe& stripe = stripe_for(name);
    {
        std::shared_lock<std::shared_mutex> lock(stripe.mutex);
        const auto found = stripe.accounts.find(name);
        if (found != stripe.accounts.end()) return *found->second;
    }
    std::unique_lock<std::shared_mutex> lock(stripe.mutex);
    auto& slot = stripe.accounts[name];
    if (!slot) {
        slot = std::make_unique<Account>(name, next_account_key_++, config_.limits_for(name),
                                         shards_.size());
    }
    return *slot;
}

const Account* Exchange::Impl::find_account(const AccountId& name) const {
    const AccountStripe& stripe = accounts_[std::hash<AccountId>{}(name) % kStripes];
    std::shared_lock<std::shared_mutex> lock(stripe.mutex);
    const auto found = stripe.accounts.find(name);
    return found == stripe.accounts.end() ? nullptr : found->second.get();
}

void Exchange::Impl::project(const Account& account, const Shard& shard, Side side, Quantity change,
                             RiskInput& input) const {
    double notional = 0.0;
    double margin = 0.0;
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        Position position = account.positions[i];
        Quantity worst = position.worst_case();
        if (i == shard.index) {
            position.open(side) += change;
            const Quantity projected = position.worst_case();
            input.increases_exposure = projected > worst;
            input.projected_position = projected;
            worst = projected;
        }
        if (worst == 0) continue;
        const Instrument& instrument = shards_[i]->instrument;
        const double exposure = static_cast<double>(worst) *
                                to_double(shards_[i]->mark.load(std::memory_order_relaxed));
        notional += exposure;
        margin += exposure * (instrument.var_rate + instrument.elm_rate);
    }
    input.projected_notional = notional;
    input.projected_margin = margin;
}

RequestResult Exchange::Impl::submit(const NewOrderRequest& request, OrderId replayed_id,
                                     bool live) {
    if (live) increment(counters().orders);
    Account& account = account_for(request.account);

    const auto found = symbols_.find(request.symbol);
    if (found == symbols_.end()) {
        {
            std::lock_guard<std::mutex> lock(account.mutex);
            account.cl_ord_ids.emplace(request.cl_ord_id, OrderRef{});
        }
        if (live) reject_new(nullptr, request, next_order_id_++, RejectReason::UnknownSymbol);
        return {false, 0, RejectReason::UnknownSymbol};
    }

    Shard& shard = *shards_[found->second];
    const bool is_market = request.type == OrderType::Market;
    std::lock_guard<std::mutex> shard_lock(shard.mutex);

    RejectReason reason = RejectReason::None;
    if (!valid_quantity(request.quantity)) {
        reason = RejectReason::InvalidQuantity;
    } else if (!is_market && !valid_price(shard.instrument, request.price)) {
        reason = RejectReason::InvalidPrice;
    }

    const OrderId order_id = replayed_id != 0 ? replayed_id : next_order_id_++;
    if (replayed_id != 0) {
        OrderId next = next_order_id_.load();
        while (next <= replayed_id &&
               !next_order_id_.compare_exchange_weak(next, replayed_id + 1)) {
        }
    }

    {
        std::lock_guard<std::mutex> account_lock(account.mutex);
        const auto [entry, unused] =
            account.cl_ord_ids.try_emplace(request.cl_ord_id, OrderRef{shard.index, 0});
        if (reason == RejectReason::None && !unused) reason = RejectReason::DuplicateClOrdId;
        if (reason == RejectReason::None && live) {
            RiskInput input;
            input.side = request.side;
            input.quantity = request.quantity;
            input.risk_price = is_market ? shard.mark.load() : request.price;
            project(account, shard, request.side, request.quantity, input);
            reason = risk_->check(account.limits, shard.instrument, input);
        }
        if (reason == RejectReason::None) {
            entry->second.order_id = order_id;
            Position& position = account.positions[shard.index];
            position.open(request.side) += request.quantity;
            position.touched = true;
            account.open_orders.emplace(order_id, shard.index);
        }
    }
    if (reason != RejectReason::None) {
        if (live) reject_new(&shard, request, order_id, reason);
        return {false, 0, reason};
    }

    if (live && journal_ != nullptr) journal_->append(JournaledNew{order_id, request});

    Order& order = shard.orders[order_id];
    order.id = order_id;
    order.account = &account;
    order.cl_ord_id = request.cl_ord_id;
    order.side = request.side;
    order.type = request.type;
    order.tif = request.tif;
    order.price = is_market ? 0 : request.price;
    order.quantity = request.quantity;
    order.leaves = request.quantity;

    report(shard, order, ExecType::New, live);
    execute(shard, order, live);
    return {true, order_id, RejectReason::None};
}

void Exchange::Impl::execute(Shard& shard, Order& order, bool live) {
    BookOrder incoming;
    incoming.order_id = order.id;
    incoming.account_key = order.account->key;
    incoming.side = order.side;
    incoming.tif = order.tif;
    incoming.price = order.price;
    incoming.quantity = order.leaves;
    if (order.type == OrderType::Market) {
        incoming.price = order.side == Side::Buy ? shard.instrument.upper_circuit
                                                 : shard.instrument.lower_circuit;
        if (incoming.tif == TimeInForce::Day) incoming.tif = TimeInForce::ImmediateOrCancel;
    }

    const MatchResult result = shard.book.add(incoming);
    for (const Fill& fill : result.fills) {
        Order& maker = shard.orders.at(fill.maker_order_id);
        const TradeId trade_id = ++shard.trade_count * kSymbolSlots + shard.index;
        shard.last_trade = fill.price;
        shard.mark.store(fill.price, std::memory_order_relaxed);
        shard.volume += fill.quantity;

        apply_fill(shard, order, fill);
        apply_fill(shard, maker, fill);
        report(shard, order, ExecType::Trade, live, &fill);
        report(shard, maker, ExecType::Trade, live, &fill);
        if (live) {
            increment(counters().trades);
            if (listener_ != nullptr) {
                listener_->on_trade({trade_id, shard.instrument.symbol, fill.price, fill.quantity,
                                     order.side, wall_clock_ns()});
            }
        }
        book_delta(shard, maker.side, {fill.price, fill.level_quantity, fill.level_orders}, live);
    }

    if (result.cancelled_qty > 0) {
        close_cancelled(shard, order);
        report(shard, order, ExecType::Cancelled, live, nullptr, result.cancel_reason);
    } else if (result.resting_qty > 0) {
        book_delta(shard, order.side, shard.book.level(order.side, order.price), live);
    }
}

void Exchange::Impl::apply_fill(Shard& shard, Order& order, const Fill& fill) {
    order.cum += fill.quantity;
    order.leaves -= fill.quantity;
    order.filled_value += fill.price * fill.quantity;
    order.status = order.leaves == 0 ? OrderStatus::Filled : OrderStatus::PartiallyFilled;

    Account& account = *order.account;
    std::lock_guard<std::mutex> lock(account.mutex);
    Position& position = account.positions[shard.index];
    position.open(order.side) -= fill.quantity;
    position.apply_fill(order.side, fill.quantity, to_double(fill.price));
    if (order.leaves == 0) account.open_orders.erase(order.id);
}

void Exchange::Impl::close_cancelled(Shard& shard, Order& order) {
    {
        std::lock_guard<std::mutex> lock(order.account->mutex);
        order.account->positions[shard.index].open(order.side) -= order.leaves;
        order.account->open_orders.erase(order.id);
    }
    order.leaves = 0;
    order.status = OrderStatus::Cancelled;
}

RequestResult Exchange::Impl::cancel(const CancelRequest& request, bool live) {
    if (live) increment(counters().cancels);
    Account& account = account_for(request.account);
    OrderRef ref;
    bool unused = false;
    {
        std::lock_guard<std::mutex> lock(account.mutex);
        unused = account.cl_ord_ids.try_emplace(request.cl_ord_id, OrderRef{}).second;
        const auto found = account.cl_ord_ids.find(request.orig_cl_ord_id);
        if (found != account.cl_ord_ids.end()) ref = found->second;
    }
    if (!unused || ref.order_id == 0) {
        return reject_change(
            request.account, request.cl_ord_id, request.orig_cl_ord_id, nullptr, false,
            unused ? RejectReason::UnknownOrder : RejectReason::DuplicateClOrdId, live);
    }

    Shard& shard = *shards_[ref.shard];
    std::lock_guard<std::mutex> shard_lock(shard.mutex);
    Order& order = shard.orders.at(ref.order_id);
    if (order.leaves == 0) {
        return reject_change(request.account, request.cl_ord_id, request.orig_cl_ord_id, &order,
                             false, RejectReason::OrderClosed, live);
    }

    if (live && journal_ != nullptr) journal_->append(request);
    shard.book.cancel(order.id);
    close_cancelled(shard, order);
    report(shard, order, ExecType::Cancelled, live, nullptr, CancelReason::UserRequested,
           &request.cl_ord_id, &order.cl_ord_id);
    book_delta(shard, order.side, shard.book.level(order.side, order.price), live);
    return {true, order.id, RejectReason::None};
}

RequestResult Exchange::Impl::replace(const ReplaceRequest& request, bool live) {
    if (live) increment(counters().replaces);
    Account& account = account_for(request.account);
    OrderRef ref;
    bool unused = false;
    {
        std::lock_guard<std::mutex> lock(account.mutex);
        unused = account.cl_ord_ids.try_emplace(request.cl_ord_id, OrderRef{}).second;
        const auto found = account.cl_ord_ids.find(request.orig_cl_ord_id);
        if (found != account.cl_ord_ids.end()) ref = found->second;
    }
    if (!unused || ref.order_id == 0) {
        return reject_change(
            request.account, request.cl_ord_id, request.orig_cl_ord_id, nullptr, true,
            unused ? RejectReason::UnknownOrder : RejectReason::DuplicateClOrdId, live);
    }

    Shard& shard = *shards_[ref.shard];
    std::lock_guard<std::mutex> shard_lock(shard.mutex);
    Order& order = shard.orders.at(ref.order_id);
    const auto refuse = [&](RejectReason reason) {
        return reject_change(request.account, request.cl_ord_id, request.orig_cl_ord_id, &order,
                             true, reason, live);
    };
    if (order.leaves == 0) return refuse(RejectReason::OrderClosed);
    if (!valid_price(shard.instrument, request.price)) return refuse(RejectReason::InvalidPrice);
    if (!valid_quantity(request.quantity)) return refuse(RejectReason::InvalidQuantity);
    if (request.quantity <= order.cum) return refuse(RejectReason::QuantityBelowFilled);

    const Quantity new_leaves = request.quantity - order.cum;
    const Quantity change = new_leaves - order.leaves;
    RejectReason reason = RejectReason::None;
    {
        std::lock_guard<std::mutex> account_lock(account.mutex);
        if (live) {
            RiskInput input;
            input.side = order.side;
            input.quantity = new_leaves;
            input.risk_price = request.price;
            project(account, shard, order.side, change, input);
            reason = risk_->check(account.limits, shard.instrument, input);
        }
        if (reason == RejectReason::None) {
            account.positions[shard.index].open(order.side) += change;
            account.cl_ord_ids[request.cl_ord_id] = ref;
        }
    }
    if (reason != RejectReason::None) return refuse(reason);

    if (live && journal_ != nullptr) journal_->append(request);

    const bool keeps_priority = request.price == order.price && request.quantity < order.quantity;
    const Price old_price = order.price;
    const ClOrdId previous_id = std::move(order.cl_ord_id);
    order.cl_ord_id = request.cl_ord_id;
    order.price = request.price;
    order.quantity = request.quantity;
    order.leaves = new_leaves;

    if (keeps_priority) {
        shard.book.reduce(order.id, new_leaves);
    } else {
        shard.book.cancel(order.id);
    }
    const BookLevel old_level = shard.book.level(order.side, old_price);
    report(shard, order, ExecType::Replaced, live, nullptr, CancelReason::None, nullptr,
           &previous_id);
    book_delta(shard, order.side, old_level, live);
    if (!keeps_priority) execute(shard, order, live);
    return {true, order.id, RejectReason::None};
}

void Exchange::Impl::report(Shard& shard, const Order& order, ExecType type, bool live,
                            const Fill* fill, CancelReason cancel_reason, const ClOrdId* request_id,
                            const ClOrdId* previous_id) {
    if (!live || listener_ == nullptr) return;
    ExecutionReport event;
    event.exec_id = exec_id(++shard.exec_count, shard.index);
    event.exec_type = type;
    event.status = order.status;
    event.account = order.account->name;
    event.order_id = order.id;
    event.cl_ord_id = request_id != nullptr ? *request_id : order.cl_ord_id;
    if (previous_id != nullptr) event.orig_cl_ord_id = *previous_id;
    event.symbol = shard.instrument.symbol;
    event.side = order.side;
    event.type = order.type;
    event.tif = order.tif;
    event.price = order.price;
    event.order_qty = order.quantity;
    if (fill != nullptr) {
        event.last_qty = fill->quantity;
        event.last_px = fill->price;
    }
    event.cum_qty = order.cum;
    event.leaves_qty = order.leaves;
    event.avg_px = order.avg_px();
    event.cancel_reason = cancel_reason;
    event.timestamp_ns = wall_clock_ns();
    listener_->on_execution(event);
}

void Exchange::Impl::reject_new(Shard* shard, const NewOrderRequest& request, OrderId order_id,
                                RejectReason reason) {
    increment(counters().rejects);
    if (listener_ == nullptr) return;
    ExecutionReport event;
    event.exec_id = shard != nullptr ? exec_id(++shard->exec_count, shard->index)
                                     : exec_id(++unrouted_exec_count_, kUnroutedSlot);
    event.exec_type = ExecType::Rejected;
    event.status = OrderStatus::Rejected;
    event.account = request.account;
    event.order_id = order_id;
    event.cl_ord_id = request.cl_ord_id;
    event.symbol = request.symbol;
    event.side = request.side;
    event.type = request.type;
    event.tif = request.tif;
    event.price = request.type == OrderType::Market ? 0 : request.price;
    event.order_qty = request.quantity;
    event.reject_reason = reason;
    event.timestamp_ns = wall_clock_ns();
    listener_->on_execution(event);
}

RequestResult Exchange::Impl::reject_change(const AccountId& account, const ClOrdId& cl_ord_id,
                                            const ClOrdId& orig_cl_ord_id, const Order* order,
                                            bool is_replace, RejectReason reason, bool live) {
    const OrderId order_id = order == nullptr ? 0 : order->id;
    if (live) {
        increment(counters().rejects);
        if (listener_ != nullptr) {
            const OrderStatus status = order == nullptr ? OrderStatus::Rejected : order->status;
            listener_->on_cancel_reject(
                {account, cl_ord_id, orig_cl_ord_id, order_id, status, is_replace, reason});
        }
    }
    return {false, order_id, reason};
}

void Exchange::Impl::book_delta(Shard& shard, Side side, const BookLevel& level, bool live) {
    ++shard.seq;
    if (!live || listener_ == nullptr) return;
    listener_->on_book_delta(
        {shard.instrument.symbol, shard.seq, side, level.price, level.quantity, level.order_count});
}

std::size_t Exchange::Impl::recover(const std::string& journal_path) {
    std::size_t applied = 0;
    Journal::replay(journal_path, [&](const JournalCommand& command) {
        RequestResult result;
        if (const auto* entry = std::get_if<JournaledNew>(&command)) {
            result = submit(entry->request, entry->order_id, false);
        } else if (const auto* request = std::get_if<CancelRequest>(&command)) {
            result = cancel(*request, false);
        } else {
            result = replace(std::get<ReplaceRequest>(command), false);
        }
        if (result.accepted) ++applied;
    });
    return applied;
}

std::optional<BookSnapshot> Exchange::Impl::book(const Symbol& symbol, std::size_t depth) const {
    const auto found = symbols_.find(symbol);
    if (found == symbols_.end()) return std::nullopt;
    const Shard& shard = *shards_[found->second];
    std::lock_guard<std::mutex> lock(shard.mutex);
    BookSnapshot snapshot;
    snapshot.symbol = symbol;
    snapshot.seq = shard.seq;
    snapshot.bids = shard.book.depth(Side::Buy, depth);
    snapshot.asks = shard.book.depth(Side::Sell, depth);
    snapshot.last_trade_price = shard.last_trade;
    snapshot.volume = shard.volume;
    return snapshot;
}

OrderView Exchange::Impl::view(const Shard& shard, const Order& order) const {
    OrderView view;
    view.order_id = order.id;
    view.account = order.account->name;
    view.cl_ord_id = order.cl_ord_id;
    view.symbol = shard.instrument.symbol;
    view.side = order.side;
    view.type = order.type;
    view.tif = order.tif;
    view.status = order.status;
    view.price = order.price;
    view.order_qty = order.quantity;
    view.cum_qty = order.cum;
    view.leaves_qty = order.leaves;
    view.avg_px = order.avg_px();
    return view;
}

std::optional<OrderView> Exchange::Impl::find_order(const AccountId& account,
                                                    const ClOrdId& cl_ord_id) const {
    const Account* owner = find_account(account);
    if (owner == nullptr) return std::nullopt;
    OrderRef ref;
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        const auto found = owner->cl_ord_ids.find(cl_ord_id);
        if (found == owner->cl_ord_ids.end() || found->second.order_id == 0) return std::nullopt;
        ref = found->second;
    }
    const Shard& shard = *shards_[ref.shard];
    std::lock_guard<std::mutex> lock(shard.mutex);
    return view(shard, shard.orders.at(ref.order_id));
}

std::vector<OrderView> Exchange::Impl::open_orders(const AccountId& account) const {
    std::vector<OrderView> result;
    const Account* owner = find_account(account);
    if (owner == nullptr) return result;
    std::vector<std::vector<OrderId>> ids(shards_.size());
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        for (const auto& [order_id, shard] : owner->open_orders) ids[shard].push_back(order_id);
    }
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        if (ids[i].empty()) continue;
        const Shard& shard = *shards_[i];
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (const OrderId id : ids[i]) {
            // An order reserved by a request still in flight cannot be seen: that request
            // holds this lock. One may have closed since the ids were copied.
            const Order& order = shard.orders.at(id);
            if (order.leaves > 0) result.push_back(view(shard, order));
        }
    }
    std::sort(result.begin(), result.end(), [](const OrderView& left, const OrderView& right) {
        return left.order_id < right.order_id;
    });
    return result;
}

AccountView Exchange::Impl::account_view(const AccountId& account) const {
    AccountView result;
    result.account = account;
    const RiskLimits& limits = config_.limits_for(account);
    if (const Account* owner = find_account(account)) {
        std::lock_guard<std::mutex> lock(owner->mutex);
        for (std::size_t i = 0; i < shards_.size(); ++i) {
            const Position& position = owner->positions[i];
            if (!position.touched) continue;
            const Instrument& instrument = shards_[i]->instrument;
            PositionView view;
            view.symbol = instrument.symbol;
            view.net_qty = position.net_qty;
            view.avg_cost = position.avg_cost;
            view.realized_pnl = position.realized_pnl;
            view.mark_price = to_double(shards_[i]->mark.load(std::memory_order_relaxed));
            view.unrealized_pnl =
                (view.mark_price - view.avg_cost) * static_cast<double>(position.net_qty);
            view.open_buy_qty = position.open_buy;
            view.open_sell_qty = position.open_sell;

            const double exposure = static_cast<double>(position.worst_case()) * view.mark_price;
            result.exposure += exposure;
            result.margin_used += exposure * (instrument.var_rate + instrument.elm_rate);
            result.realized_pnl += view.realized_pnl;
            result.unrealized_pnl += view.unrealized_pnl;
            result.positions.push_back(std::move(view));
        }
    }
    if (limits.available_margin > 0.0) {
        result.margin_available = limits.available_margin - result.margin_used;
    }
    return result;
}

Exchange::Exchange(ExchangeConfig config, IExchangeListener* listener, Journal* journal,
                   std::unique_ptr<IRiskEngine> risk)
    : impl_(std::make_unique<Impl>(std::move(config), listener, journal, std::move(risk))) {}

Exchange::~Exchange() = default;

RequestResult Exchange::submit(const NewOrderRequest& request) {
    const auto start = std::chrono::steady_clock::now();
    const RequestResult result = impl_->submit(request, 0, true);
    impl_->record_latency(start);
    return result;
}

RequestResult Exchange::cancel(const CancelRequest& request) {
    const auto start = std::chrono::steady_clock::now();
    const RequestResult result = impl_->cancel(request, true);
    impl_->record_latency(start);
    return result;
}

RequestResult Exchange::replace(const ReplaceRequest& request) {
    const auto start = std::chrono::steady_clock::now();
    const RequestResult result = impl_->replace(request, true);
    impl_->record_latency(start);
    return result;
}

std::size_t Exchange::recover(const std::string& journal_path) {
    return impl_->recover(journal_path);
}

const std::vector<Instrument>& Exchange::instruments() const {
    return impl_->config_.instruments;
}

std::optional<BookSnapshot> Exchange::book(const Symbol& symbol, std::size_t depth) const {
    return impl_->book(symbol, depth);
}

std::optional<OrderView> Exchange::find_order(const AccountId& account,
                                              const ClOrdId& cl_ord_id) const {
    return impl_->find_order(account, cl_ord_id);
}

std::vector<OrderView> Exchange::open_orders(const AccountId& account) const {
    return impl_->open_orders(account);
}

AccountView Exchange::account(const AccountId& account) const {
    return impl_->account_view(account);
}

EngineStats Exchange::stats() const {
    return impl_->stats();
}

}  // namespace exch
