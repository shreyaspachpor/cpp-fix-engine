#pragma once

#include <functional>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "common/enums.h"
#include "common/types.h"
#include "exchange/events.h"

namespace exch {

struct BookOrder {
    OrderId order_id = 0;
    // Dense id assigned by the exchange; compared for self-trade prevention.
    std::uint32_t account_key = 0;
    Side side = Side::Buy;
    TimeInForce tif = TimeInForce::Day;
    Price price = 0;  // worst acceptable price; market orders use the circuit limit
    Quantity quantity = 0;
};

struct Fill {
    OrderId maker_order_id = 0;
    Price price = 0;
    Quantity quantity = 0;
    Quantity level_quantity = 0;  // left at the maker's price level after this fill
    std::uint32_t level_orders = 0;
};

struct MatchResult {
    std::vector<Fill> fills;
    Quantity resting_qty = 0;    // now in the book
    Quantity cancelled_qty = 0;  // removed by IOC, FOK or self-trade prevention
    CancelReason cancel_reason = CancelReason::None;
};

// Price-time priority book for one symbol. Not thread-safe; owned by a shard.
class OrderBook {
public:
    // Matches, then rests any Day remainder. If the next match would be against the
    // same account, the incoming remainder is cancelled. FOK fills in full or not at all.
    MatchResult add(const BookOrder& order);

    // O(1) lookup and unlink. Returns the quantity removed, 0 if not resting.
    Quantity cancel(OrderId order_id);

    // Lowers a resting order's quantity in place, keeping its time priority.
    bool reduce(OrderId order_id, Quantity new_quantity);

    [[nodiscard]] BookLevel level(Side side, Price price) const;  // zero quantity if absent
    [[nodiscard]] std::vector<BookLevel> depth(Side side, std::size_t max_levels) const;
    [[nodiscard]] Price best(Side side) const;  // 0 if that side is empty
    [[nodiscard]] std::size_t order_count() const { return index_.size(); }

private:
    struct Level {
        std::list<BookOrder> orders;  // oldest first
        Quantity total = 0;
    };
    using Bids = std::map<Price, Level, std::greater<>>;
    using Asks = std::map<Price, Level>;
    struct Locator {
        Side side;
        Level* level;
        std::list<BookOrder>::iterator it;
    };

    template <typename Levels>
    void match(BookOrder& taker, Levels& levels, MatchResult& result);
    template <typename Levels>
    [[nodiscard]] CancelReason fill_or_kill_blocker(const BookOrder& taker,
                                                    const Levels& levels) const;
    template <typename Levels>
    Quantity remove(Levels& levels, std::unordered_map<OrderId, Locator>::iterator found);

    Bids bids_;
    Asks asks_;
    std::unordered_map<OrderId, Locator> index_;
};

}  // namespace exch
