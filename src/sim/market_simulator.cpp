#include "sim/market_simulator.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace exch {
namespace {

using Clock = std::chrono::steady_clock;

constexpr double kActionsPerSymbolPerSecond = 20.0;
// Levels this close to the touch follow the price; orders further out are left to rest.
constexpr int kNearLevels = 8;
// Orders this far past the deepest wanted level are withdrawn.
constexpr int kFarSlack = 8;
constexpr std::size_t kMaxQuotesPerSide = 130;
constexpr std::size_t kMaxRestingFlow = 4;

const char* const kMakers[] = {"SIM-MM1", "SIM-MM2"};
const char* const kFlow = "SIM-FLOW";

struct Quote {
    int maker = 0;
    ClOrdId id;
    Price price = 0;
    bool wall = false;
};

struct Market {
    Instrument instrument;
    Price tick = 1;
    double reference = 0;  // in ticks, as are fair, low and high
    double fair = 0;
    double low = 0;
    double high = 0;
    double volatility = 0;  // ticks per step
    double momentum = 0;    // ticks per step, while momentum_left > 0
    int momentum_left = 0;
    int turbulent_left = 0;
    Quantity lot = 1;
    int spread = 2;
    Price best_bid = 0;  // wanted touch, in ticks
    int levels = 55;
    std::size_t walls_wanted[2] = {3, 3};
    Quantity inventory = 0;        // both makers combined
    std::vector<Quote> quotes[2];  // indexed by Side
    std::deque<ClOrdId> resting_flow;
    int burst_left = 0;
    Side burst_side = Side::Buy;
    int steps = 0;
};

std::size_t index(Side side) {
    return side == Side::Buy ? 0 : 1;
}

}  // namespace

class MarketSimulator::Impl {
public:
    Impl(Exchange& exchange, SimulatorConfig config)
        : exchange_(exchange),
          rng_(config.seed),
          // Time-based so IDs stay unique after a restart recovered from a journal.
          id_prefix_("S" +
                     std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count()) +
                     "-") {
        set_speed(config.speed);
    }

    ~Impl() { stop(); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    void start() {
        if (thread_.joinable()) return;
        cancel_leftovers();
        markets_.clear();
        for (const Instrument& instrument : exchange_.instruments()) add_market(instrument);
        stopping_ = false;
        thread_ = std::thread([this] { run(); });
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    void set_paused(bool paused) {
        paused_ = paused;
        // Once this lock is obtained no step is in progress.
        { std::lock_guard<std::mutex> lock(step_mutex_); }
        wake();
    }

    void set_speed(double speed) {
        if (std::isnan(speed)) return;
        speed_ = std::clamp(speed, 0.1, 20.0);
        wake();
    }

    bool paused() const { return paused_; }
    double speed() const { return speed_; }

private:
    void wake() {
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            ++changes_;
        }
        wake_.notify_all();
    }

    void run() {
        auto next = Clock::now();
        std::size_t turn = 0;
        std::unique_lock<std::mutex> lock(wake_mutex_);
        while (!stopping_) {
            const auto seen = changes_;
            const auto changed = [this, seen] { return stopping_ || changes_ != seen; };
            if (paused_ || markets_.empty()) {
                wake_.wait(lock, changed);
                next = Clock::now();
                continue;
            }
            if (wake_.wait_until(lock, next, changed)) {
                // A speed change must not leave the old, longer delay in place.
                next = Clock::now();
                continue;
            }
            lock.unlock();
            const auto interval = std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double>(1.0 / (kActionsPerSymbolPerSecond * speed_ *
                                                     static_cast<double>(markets_.size()))));
            // Catch up in small batches: timers are coarse on some systems.
            next = std::max(next, Clock::now() - std::chrono::milliseconds(50));
            {
                std::lock_guard<std::mutex> step_lock(step_mutex_);
                for (int i = 0; i < 64 && !paused_ && next <= Clock::now(); ++i) {
                    step(markets_[turn++ % markets_.size()]);
                    next += interval;
                }
            }
            next = std::max(next, Clock::now() + std::chrono::milliseconds(1));
            lock.lock();
        }
    }

    double uniform() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng_); }
    int between(int low, int high) { return std::uniform_int_distribution<int>(low, high)(rng_); }
    ClOrdId next_id() { return id_prefix_ + std::to_string(++last_id_); }

    void cancel_leftovers() {
        for (const char* account : {kMakers[0], kMakers[1], kFlow}) {
            for (const OrderView& order : exchange_.open_orders(account)) {
                exchange_.cancel({account, next_id(), order.cl_ord_id});
            }
        }
    }

    void add_market(const Instrument& instrument) {
        Market market;
        market.instrument = instrument;
        market.tick = std::max<Price>(instrument.tick_size, 1);
        const auto ticks = [&market](Price price) {
            return static_cast<double>(price) / static_cast<double>(market.tick);
        };
        market.reference = ticks(instrument.reference_price);
        // Stay well inside the circuit limits.
        const double room_down = instrument.lower_circuit > 0
                                     ? market.reference - ticks(instrument.lower_circuit)
                                     : market.reference / 2;
        const double room_up = instrument.upper_circuit > 0
                                   ? ticks(instrument.upper_circuit) - market.reference
                                   : market.reference / 2;
        market.low = market.reference - room_down * 0.5;
        market.high = market.reference + room_up * 0.5;
        market.fair = market.reference;
        if (const auto book = exchange_.book(instrument.symbol, 1)) {
            if (book->last_trade_price > 0) {
                market.fair = std::clamp(ticks(book->last_trade_price), market.low, market.high);
            }
        }
        market.volatility = std::max(0.2, market.reference * 1.3e-5);
        market.lot = std::max<Quantity>(
            1,
            static_cast<Quantity>(80'000.0 / std::max(1.0, to_double(instrument.reference_price))));
        market.levels = between(55, 60);
        place_touch(market);

        for (const Side side : {Side::Buy, Side::Sell}) {
            market.walls_wanted[index(side)] = static_cast<std::size_t>(between(2, 4));
            for (int level = 0; level <= market.levels; ++level) {
                add_quote(market, side, level, between(0, 1));
                if (uniform() < 0.3) add_quote(market, side, level, between(0, 1));
            }
            for (int tries = 0;
                 tries < 20 && walls(market, side) < market.walls_wanted[index(side)]; ++tries) {
                add_wall(market, side);
            }
        }
        markets_.push_back(std::move(market));
    }

    // Level 0 is the wanted touch; larger levels are further from it.
    static Price level_price(const Market& market, Side side, int level) {
        const Price ticks =
            side == Side::Buy ? market.best_bid - level : market.best_bid + market.spread + level;
        return std::max<Price>(ticks, 1) * market.tick;
    }

    static int level_of(const Market& market, Side side, Price price) {
        const Price ticks = price / market.tick;
        return static_cast<int>(side == Side::Buy ? market.best_bid - ticks
                                                  : ticks - market.best_bid - market.spread);
    }

    // A wall holds the price until it has been traded through or moved, so the
    // wanted touch stops at the nearest one.
    static void place_touch(Market& market) {
        const double half = static_cast<double>(market.spread) / 2.0;
        auto best_bid = static_cast<Price>(std::floor(market.fair - half + 0.5 - skew(market)));
        for (const Quote& quote : market.quotes[index(Side::Sell)]) {
            const Price limit = quote.price / market.tick - market.spread;
            if (quote.wall && best_bid > limit) {
                best_bid = limit;
                market.fair = std::min(market.fair, static_cast<double>(limit) + half);
            }
        }
        for (const Quote& quote : market.quotes[index(Side::Buy)]) {
            const Price limit = quote.price / market.tick;
            if (quote.wall && best_bid < limit) {
                best_bid = limit;
                market.fair = std::max(market.fair, static_cast<double>(limit) + half);
            }
        }
        market.best_bid = best_bid;
    }

    static double skew(const Market& market) {
        const double units =
            static_cast<double>(market.inventory) / static_cast<double>(market.lot * 400);
        return std::clamp(units, -2.0, 2.0);
    }

    static std::size_t walls(const Market& market, Side side) {
        const auto& quotes = market.quotes[index(side)];
        return static_cast<std::size_t>(std::count_if(
            quotes.begin(), quotes.end(), [](const Quote& quote) { return quote.wall; }));
    }

    Quantity quote_size(const Market& market, int level) {
        const int distance = std::max(level, 0);
        const double depth =
            distance <= kNearLevels ? 1.0 + 0.2 * distance : 2.6 + 0.07 * (distance - kNearLevels);
        const double size = static_cast<double>(market.lot) * depth * (0.3 + 1.6 * uniform());
        return std::max<Quantity>(1, static_cast<Quantity>(size));
    }

    void place(Market& market, Side side, Price price, Quantity quantity, int maker, bool wall) {
        NewOrderRequest order;
        order.account = kMakers[maker];
        order.cl_ord_id = next_id();
        order.symbol = market.instrument.symbol;
        order.side = side;
        order.price = price;
        order.quantity = quantity;
        if (exchange_.submit(order).accepted) {
            market.quotes[index(side)].push_back({maker, order.cl_ord_id, price, wall});
        }
    }

    void add_quote(Market& market, Side side, int level, int maker) {
        place(market, side, level_price(market, side, level), quote_size(market, level), maker,
              false);
    }

    // A large order on a round price, well away from the touch.
    void add_wall(Market& market, Side side) {
        const Price round = uniform() < 0.5 ? 100 : 50;
        const Price raw = level_price(market, side, between(14, market.levels - 8));
        const Price price = (raw + round / 2) / round * round;
        if (price % market.tick != 0 || level_of(market, side, price) < 12) return;
        for (const Quote& quote : market.quotes[index(side)]) {
            if (quote.wall && std::llabs(quote.price - price) < 6 * market.tick) return;
        }
        const int level = level_of(market, side, price);
        const auto typical = static_cast<double>(market.lot) * (2.6 + 0.07 * (level - kNearLevels));
        const auto quantity = static_cast<Quantity>(typical * (5.0 + 5.0 * uniform()));
        place(market, side, price, std::max<Quantity>(1, quantity), between(0, 1), true);
    }

    void cancel_quote(Market& market, Side side, std::size_t position) {
        auto& quotes = market.quotes[index(side)];
        const Quote quote = quotes[position];
        exchange_.cancel({kMakers[quote.maker], next_id(), quote.id});
        quotes.erase(quotes.begin() + static_cast<std::ptrdiff_t>(position));
    }

    void move_fair_price(Market& market) {
        if (market.momentum_left > 0) {
            --market.momentum_left;
        } else {
            market.momentum = 0;
            if (uniform() < 0.002) {
                market.momentum_left = between(60, 240);
                market.momentum =
                    market.volatility * (0.15 + 0.3 * uniform()) * (uniform() < 0.5 ? -1 : 1);
            }
        }
        if (market.turbulent_left > 0) {
            --market.turbulent_left;
        } else if (uniform() < 0.0012) {
            market.turbulent_left = between(60, 200);
        }
        const double volatility = market.volatility * (market.turbulent_left > 0 ? 2.2 : 0.8);
        std::normal_distribution<double> noise(0.0, volatility);
        market.fair += 0.00002 * (market.reference - market.fair) + market.momentum + noise(rng_);
        market.fair = std::clamp(market.fair, market.low, market.high);
    }

    void step(Market& market) {
        move_fair_price(market);
        if (uniform() < 0.02) {
            const double roll = uniform();
            market.spread = roll < 0.35 ? 1 : (roll < 0.8 ? 2 : 3);
        }
        if (++market.steps % 80 == 0) refresh_inventory(market);
        place_touch(market);

        const double activity = market.turbulent_left > 0 || market.momentum_left > 0 ? 1.6 : 1.0;
        if (market.burst_left > 0 && uniform() < 0.5) {
            --market.burst_left;
            take(market, market.burst_side);
        } else if (uniform() < 0.11 * activity) {
            // Flow leans with the current run, so candles get bodies.
            const double buy_share = 0.5 + (market.momentum > 0   ? 0.2
                                            : market.momentum < 0 ? -0.2
                                                                  : 0.0);
            const Side side = uniform() < buy_share ? Side::Buy : Side::Sell;
            if (uniform() < 0.05) {
                market.burst_left = between(3, 8);
                market.burst_side = side;
            }
            take(market, side);
        }
        hit_reached_walls(market);
        prune(market);
        quote(market);
    }

    void refresh_inventory(Market& market) {
        market.inventory = 0;
        for (const char* account : kMakers) {
            for (const PositionView& position : exchange_.account(account).positions) {
                if (position.symbol == market.instrument.symbol) {
                    market.inventory += position.net_qty;
                }
            }
        }
    }

    bool filled(const Quote& quote) {
        const auto order = exchange_.find_order(kMakers[quote.maker], quote.id);
        return !order || order->leaves_qty == 0;
    }

    // Forgets quotes that have filled. By price priority only those at or beyond
    // the current touch can have traded, so the deep book needs no lookups.
    void prune(Market& market) {
        const auto book = exchange_.book(market.instrument.symbol, 1);
        if (!book) return;
        for (const Side side : {Side::Buy, Side::Sell}) {
            const auto& top = side == Side::Buy ? book->bids : book->asks;
            auto& quotes = market.quotes[index(side)];
            quotes.erase(std::remove_if(quotes.begin(), quotes.end(),
                                        [this, side, &top](const Quote& quote) {
                                            if (top.empty()) return true;
                                            const Price best = top.front().price;
                                            if (quote.price == best) return filled(quote);
                                            return side == Side::Buy ? quote.price > best
                                                                     : quote.price < best;
                                        }),
                         quotes.end());
        }
    }

    void quote(Market& market) {
        // Quotes left behind by a price move go first, so that new quotes on the
        // other side do not trade against them.
        for (const Side side : {Side::Buy, Side::Sell}) {
            auto& quotes = market.quotes[index(side)];
            int withdrawn = 0;
            for (std::size_t i = quotes.size(); i-- > 0;) {
                const int level = level_of(market, side, quotes[i].price);
                if (level < 0) {
                    cancel_quote(market, side, i);
                } else if (level > market.levels + kFarSlack && withdrawn < 2) {
                    cancel_quote(market, side, i);
                    ++withdrawn;
                }
            }
        }

        for (const Side side : {Side::Buy, Side::Sell}) {
            std::vector<bool> present(static_cast<std::size_t>(market.levels) + 1, false);
            for (const Quote& quote : market.quotes[index(side)]) {
                const int level = level_of(market, side, quote.price);
                if (level >= 0 && level <= market.levels) {
                    present[static_cast<std::size_t>(level)] = true;
                }
            }
            // Near gaps are refilled quickly; the deep book grows one order at a time.
            int near_added = 0;
            bool deep_added = false;
            for (int level = 0; level <= market.levels; ++level) {
                if (present[static_cast<std::size_t>(level)]) continue;
                if (level <= kNearLevels) {
                    if (near_added >= 3) continue;
                    ++near_added;
                } else {
                    if (deep_added) break;
                    deep_added = true;
                }
                add_quote(market, side, level, between(0, 1));
            }
        }

        if (uniform() < 0.35) churn(market, true);
        if (uniform() < 0.08) churn(market, false);

        for (const Side side : {Side::Buy, Side::Sell}) {
            auto& quotes = market.quotes[index(side)];
            if (walls(market, side) < market.walls_wanted[index(side)] && uniform() < 0.03) {
                add_wall(market, side);
            }
            if (uniform() < 0.0012) move_wall(market, side);
            while (quotes.size() > kMaxQuotesPerSide) {
                const auto farthest = std::min_element(
                    quotes.begin(), quotes.end(), [side](const Quote& a, const Quote& b) {
                        return side == Side::Buy ? a.price < b.price : a.price > b.price;
                    });
                cancel_quote(market, side, static_cast<std::size_t>(farthest - quotes.begin()));
            }
        }
    }

    // Withdraws one wall; a replacement appears elsewhere later.
    void move_wall(Market& market, Side side) {
        const auto& quotes = market.quotes[index(side)];
        for (std::size_t i = 0; i < quotes.size(); ++i) {
            if (quotes[i].wall) {
                cancel_quote(market, side, i);
                return;
            }
        }
    }

    // Cancels, resizes or adds one ordinary quote, near the touch or deep.
    void churn(Market& market, bool near) {
        const Side side = uniform() < 0.5 ? Side::Buy : Side::Sell;
        auto& quotes = market.quotes[index(side)];
        std::vector<std::size_t> candidates;
        for (std::size_t i = 0; i < quotes.size(); ++i) {
            if (!quotes[i].wall &&
                (level_of(market, side, quotes[i].price) <= kNearLevels) == near) {
                candidates.push_back(i);
            }
        }
        const double roll = uniform();
        if (candidates.empty() || (near && roll < 0.35)) {
            if (near) add_quote(market, side, between(0, kNearLevels), between(0, 1));
            return;
        }
        const std::size_t position = candidates[static_cast<std::size_t>(
            between(0, static_cast<int>(candidates.size()) - 1))];
        if (roll < (near ? 0.7 : 0.5)) {
            cancel_quote(market, side, position);
            return;
        }
        Quote& quote = quotes[position];
        const auto order = exchange_.find_order(kMakers[quote.maker], quote.id);
        if (!order || order->leaves_qty == 0) {
            quotes.erase(quotes.begin() + static_cast<std::ptrdiff_t>(position));
            return;
        }
        ReplaceRequest request;
        request.account = kMakers[quote.maker];
        request.cl_ord_id = next_id();
        request.orig_cl_ord_id = quote.id;
        request.price = quote.price;
        request.quantity = order->cum_qty + quote_size(market, level_of(market, side, quote.price));
        if (exchange_.replace(request).accepted) quote.id = request.cl_ord_id;
    }

    // Once the price is leaning on a wall, flow trades into it until it is gone.
    void hit_reached_walls(Market& market) {
        for (const Side side : {Side::Buy, Side::Sell}) {
            for (const Quote& quote : market.quotes[index(side)]) {
                if (!quote.wall || level_of(market, side, quote.price) > 0) continue;
                if (uniform() >= 0.2) break;
                NewOrderRequest order;
                order.account = kFlow;
                order.cl_ord_id = next_id();
                order.symbol = market.instrument.symbol;
                order.side = opposite(side);
                order.tif = TimeInForce::ImmediateOrCancel;
                order.price = quote.price;
                order.quantity = market.lot * between(1, 5);
                exchange_.submit(order);
                break;
            }
        }
    }

    void take(Market& market, Side side) {
        const auto book = exchange_.book(market.instrument.symbol, 1);
        if (!book) return;
        const auto& opposite_levels = side == Side::Buy ? book->asks : book->bids;
        if (opposite_levels.empty()) return;

        NewOrderRequest order;
        order.account = kFlow;
        order.cl_ord_id = next_id();
        order.symbol = market.instrument.symbol;
        order.side = side;
        // Mostly small, with an occasional order that sweeps several levels.
        const double weight = uniform();
        const double lots = weight < 0.75   ? 0.1 + 0.8 * uniform()
                            : weight < 0.96 ? 1.0 + 2.0 * uniform()
                                            : 5.0 + 9.0 * uniform();
        order.quantity =
            std::max<Quantity>(1, static_cast<Quantity>(lots * static_cast<double>(market.lot)));

        const double roll = uniform();
        if (roll < 0.55) {
            order.type = OrderType::Market;
            order.tif = TimeInForce::ImmediateOrCancel;
        } else if (roll < 0.85) {
            order.tif = TimeInForce::ImmediateOrCancel;
            order.price =
                opposite_levels.front().price + (side == Side::Buy ? market.tick : -market.tick);
        } else {
            order.price = opposite_levels.front().price;
        }
        if (!exchange_.submit(order).accepted || order.tif != TimeInForce::Day) return;

        market.resting_flow.push_back(order.cl_ord_id);
        while (market.resting_flow.size() > kMaxRestingFlow) {
            const ClOrdId oldest = market.resting_flow.front();
            const auto resting = exchange_.find_order(kFlow, oldest);
            if (resting && resting->leaves_qty > 0) {
                exchange_.cancel({kFlow, next_id(), oldest});
            }
            market.resting_flow.pop_front();
        }
    }

    Exchange& exchange_;
    std::mt19937_64 rng_;
    const std::string id_prefix_;
    std::uint64_t last_id_ = 0;
    std::vector<Market> markets_;  // owned by the thread once it is running

    std::atomic<bool> paused_{false};
    std::atomic<double> speed_{1.0};
    std::mutex step_mutex_;
    std::mutex wake_mutex_;
    std::condition_variable wake_;
    std::uint64_t changes_ = 0;
    bool stopping_ = false;
    std::thread thread_;
};

MarketSimulator::MarketSimulator(Exchange& exchange, SimulatorConfig config)
    : impl_(std::make_unique<Impl>(exchange, config)) {}

MarketSimulator::~MarketSimulator() = default;

void MarketSimulator::start() {
    impl_->start();
}

void MarketSimulator::stop() {
    impl_->stop();
}

void MarketSimulator::set_paused(bool paused) {
    impl_->set_paused(paused);
}

void MarketSimulator::set_speed(double speed) {
    impl_->set_speed(speed);
}

bool MarketSimulator::paused() const {
    return impl_->paused();
}

double MarketSimulator::speed() const {
    return impl_->speed();
}

}  // namespace exch
