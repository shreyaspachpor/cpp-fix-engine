// Measures the matching path in-process: validation, risk, matching and event construction,
// with no journal and no network. Usage: exchange_benchmark [--quick]

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "exchange/exchange.h"

namespace {

using exch::AccountId;
using exch::CancelRequest;
using exch::Exchange;
using exch::NewOrderRequest;
using exch::Price;
using exch::Quantity;
using exch::Side;
using Clock = std::chrono::steady_clock;

constexpr unsigned kSeed = 42;
constexpr Price kMid = 100000;
constexpr Price kTick = 5;

// Events are built and delivered, but ignored.
class NullListener final : public exch::IExchangeListener {};

exch::ExchangeConfig make_config(int symbols) {
    exch::ExchangeConfig config;
    for (int i = 0; i < symbols; ++i) {
        exch::Instrument instrument;
        instrument.symbol = "SYM" + std::to_string(i);
        instrument.tick_size = kTick;
        instrument.reference_price = kMid;
        instrument.lower_circuit = kMid - 1000 * kTick;
        instrument.upper_circuit = kMid + 1000 * kTick;
        instrument.var_rate = 0.15;
        instrument.elm_rate = 0.05;
        config.instruments.push_back(instrument);
    }
    return config;
}

NewOrderRequest make_order(const AccountId& account, std::string id, const std::string& symbol,
                           Side side, Quantity quantity, Price price) {
    NewOrderRequest request;
    request.account = account;
    request.cl_ord_id = std::move(id);
    request.symbol = symbol;
    request.side = side;
    request.price = price;
    request.quantity = quantity;
    return request;
}

struct Operation {
    bool is_cancel = false;
    NewOrderRequest order;
    CancelRequest cancel;
};

// 50% passive limit orders, 30% cancels of an earlier passive order, 20% orders that cross
// the spread. A cancel whose target has already traded is refused, as on a real venue.
std::vector<Operation> mixed_workload(std::size_t count, const std::string& symbol,
                                      const AccountId& maker, const AccountId& taker,
                                      unsigned seed) {
    std::mt19937 random(seed);
    const auto pick = [&random](int low, int high) {
        return std::uniform_int_distribution<int>(low, high)(random);
    };
    std::vector<Operation> operations(count);
    std::vector<std::string> resting;
    for (std::size_t i = 0; i < count; ++i) {
        Operation& operation = operations[i];
        std::string id = std::to_string(i);
        const int roll = pick(0, 99);
        const Side side = pick(0, 1) == 0 ? Side::Buy : Side::Sell;
        const Price direction = side == Side::Buy ? 1 : -1;
        if (roll < 30 && !resting.empty()) {
            const auto victim =
                static_cast<std::size_t>(pick(0, static_cast<int>(resting.size()) - 1));
            operation.is_cancel = true;
            operation.cancel = {maker, std::move(id), std::move(resting[victim])};
            resting[victim] = std::move(resting.back());
            resting.pop_back();
        } else if (roll < 50) {
            operation.order = make_order(taker, std::move(id), symbol, side, pick(1, 200),
                                         kMid + direction * 10 * kTick);
            operation.order.tif = exch::TimeInForce::ImmediateOrCancel;
        } else {
            resting.push_back(id);
            operation.order = make_order(maker, std::move(id), symbol, side, pick(1, 200),
                                         kMid - direction * pick(1, 20) * kTick);
        }
    }
    return operations;
}

void apply(Exchange& exchange, const Operation& operation) {
    if (operation.is_cancel) {
        exchange.cancel(operation.cancel);
    } else {
        exchange.submit(operation.order);
    }
}

std::uint64_t nanos(Clock::duration duration) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
}

std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, double fraction) {
    return sorted[static_cast<std::size_t>(fraction * static_cast<double>(sorted.size() - 1))];
}

void run_latency(std::size_t count) {
    const std::size_t warmup = count / 10;
    const auto operations = mixed_workload(warmup + count, "SYM0", "MAKER", "TAKER", kSeed);
    NullListener listener;
    Exchange exchange(make_config(1), &listener);
    for (std::size_t i = 0; i < warmup; ++i) apply(exchange, operations[i]);

    std::vector<std::uint64_t> samples(count);
    const auto start = Clock::now();
    auto before = start;
    for (std::size_t i = 0; i < count; ++i) {
        apply(exchange, operations[warmup + i]);
        const auto after = Clock::now();
        samples[i] = nanos(after - before);
        before = after;
    }
    const double seconds = std::chrono::duration<double>(before - start).count();
    std::sort(samples.begin(), samples.end());

    std::printf("\nMixed add/cancel/aggressive, one symbol, %zu requests\n", count);
    std::printf("  %-12s %8s %8s %8s %8s\n", "", "p50", "p90", "p99", "p99.9");
    std::printf("  %-12s %8llu %8llu %8llu %8llu\n", "latency ns",
                static_cast<unsigned long long>(percentile(samples, 0.50)),
                static_cast<unsigned long long>(percentile(samples, 0.90)),
                static_cast<unsigned long long>(percentile(samples, 0.99)),
                static_cast<unsigned long long>(percentile(samples, 0.999)));
    std::printf("  throughput   %.2f M requests/s, %llu trades\n",
                static_cast<double>(count) / seconds / 1e6,
                static_cast<unsigned long long>(exchange.stats().trades));
}

// Keeps one price level at a fixed depth and times cancels of random orders in it.
void run_cancel_depth(std::size_t depth, std::size_t count) {
    Exchange exchange(make_config(1));
    std::vector<std::string> live;
    live.reserve(depth);
    for (std::size_t i = 0; i < depth; ++i) {
        live.push_back(std::to_string(i));
        exchange.submit(make_order("MAKER", live.back(), "SYM0", Side::Buy, 1, kMid));
    }

    std::mt19937 random(kSeed);
    std::uniform_int_distribution<std::size_t> pick(0, depth - 1);
    std::vector<CancelRequest> cancels;
    std::vector<NewOrderRequest> refills;
    cancels.reserve(count);
    refills.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t victim = pick(random);
        cancels.push_back({"MAKER", "c" + std::to_string(i), live[victim]});
        live[victim] = "r" + std::to_string(i);
        refills.push_back(make_order("MAKER", live[victim], "SYM0", Side::Buy, 1, kMid));
    }

    std::vector<std::uint64_t> samples(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto start = Clock::now();
        exchange.cancel(cancels[i]);
        samples[i] = nanos(Clock::now() - start);
        exchange.submit(refills[i]);
    }
    std::sort(samples.begin(), samples.end());
    std::printf("  %-12zu %8llu %8llu\n", depth,
                static_cast<unsigned long long>(percentile(samples, 0.50)),
                static_cast<unsigned long long>(percentile(samples, 0.99)));
}

// Each thread trades its own symbol with its own accounts, so only shared state can contend.
// With `isolated`, every thread also gets its own Exchange: the most this machine can do.
double run_threads(unsigned threads, std::size_t per_thread, bool isolated) {
    std::vector<std::vector<Operation>> workloads;
    for (unsigned i = 0; i < threads; ++i) {
        const std::string suffix = std::to_string(i);
        workloads.push_back(mixed_workload(per_thread, "SYM" + suffix, "MAKER" + suffix,
                                           "TAKER" + suffix, kSeed + i));
    }
    NullListener listener;
    std::vector<std::unique_ptr<Exchange>> exchanges;
    for (unsigned i = 0; i < (isolated ? threads : 1U); ++i) {
        exchanges.push_back(
            std::make_unique<Exchange>(make_config(static_cast<int>(threads)), &listener));
    }

    std::atomic<unsigned> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < threads; ++i) {
        workers.emplace_back([&, i] {
            Exchange& exchange = *exchanges[isolated ? i : 0];
            ++ready;
            while (!go) std::this_thread::yield();
            for (const Operation& operation : workloads[i]) apply(exchange, operation);
        });
    }
    while (ready != threads) std::this_thread::yield();
    const auto start = Clock::now();
    go = true;
    for (std::thread& worker : workers) worker.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    return static_cast<double>(per_thread) * threads / seconds;
}

}  // namespace

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::string(argv[1]) == "--quick";
    if (argc > 1 && !quick) {
        std::fprintf(stderr, "usage: %s [--quick]\n", argv[0]);
        return 1;
    }
    const std::size_t scale = quick ? 1 : 10;
    const unsigned cores = std::max(1U, std::thread::hardware_concurrency());
    std::printf("Exchange benchmark (%u hardware threads, seed %u)\n", cores, kSeed);

    run_latency(100'000 * scale);

    std::printf("\nCancel latency against queue depth at one price\n");
    std::printf("  %-12s %8s %8s\n", "resting", "p50 ns", "p99 ns");
    for (const std::size_t depth : {1'000U, 10'000U, 100'000U}) {
        run_cancel_depth(depth, 10'000 * scale);
    }

    std::printf("\nOne symbol per thread\n");
    std::printf("  %-12s %14s %8s %20s\n", "threads", "M requests/s", "speedup",
                "separate exchanges");
    const auto best_rate = [scale](unsigned threads, bool isolated) {
        // Best of three: the least disturbed run is the closest to what the engine can do.
        double rate = 0.0;
        for (int run = 0; run < 3; ++run) {
            rate = std::max(rate, run_threads(threads, 15'000 * scale, isolated));
        }
        return rate;
    };
    double single = 0.0;
    double single_isolated = 0.0;
    for (const unsigned threads : {1U, 2U, 4U}) {
        if (threads > cores) break;
        const double rate = best_rate(threads, false);
        const double isolated = best_rate(threads, true);
        if (threads == 1) {
            single = rate;
            single_isolated = isolated;
        }
        std::printf("  %-12u %14.2f %7.2fx %19.2fx\n", threads, rate / 1e6, rate / single,
                    isolated / single_isolated);
    }
    return 0;
}
