#include "matching/order_book.h"

#include <algorithm>
#include <iterator>

namespace exch {

namespace {

// Levels are sorted best first, so a level crosses while it does not sort after the limit.
template <typename Levels>
bool crosses(const Levels& levels, Price level_price, Price limit) {
    return !levels.key_comp()(limit, level_price);
}

template <typename Level>
BookLevel to_book_level(Price price, const Level& level) {
    return {price, level.total, static_cast<std::uint32_t>(level.orders.size())};
}

template <typename Levels>
std::vector<BookLevel> top_of(const Levels& levels, std::size_t max_levels) {
    std::vector<BookLevel> result;
    result.reserve(std::min(max_levels, levels.size()));
    for (const auto& [price, level] : levels) {
        if (result.size() == max_levels) break;
        result.push_back(to_book_level(price, level));
    }
    return result;
}

}  // namespace

MatchResult OrderBook::add(const BookOrder& order) {
    MatchResult result;
    if (order.quantity <= 0) return result;

    if (order.tif == TimeInForce::FillOrKill) {
        const CancelReason blocker = order.side == Side::Buy ? fill_or_kill_blocker(order, asks_)
                                                             : fill_or_kill_blocker(order, bids_);
        if (blocker != CancelReason::None) {
            result.cancelled_qty = order.quantity;
            result.cancel_reason = blocker;
            return result;
        }
    }

    BookOrder taker = order;
    if (taker.side == Side::Buy) {
        match(taker, asks_, result);
    } else {
        match(taker, bids_, result);
    }

    if (taker.quantity == 0) return result;
    if (result.cancel_reason == CancelReason::None && taker.tif != TimeInForce::Day) {
        result.cancel_reason = CancelReason::ImmediateOrCancelRemainder;
    }
    if (result.cancel_reason != CancelReason::None) {
        result.cancelled_qty = taker.quantity;
        return result;
    }

    Level& level = taker.side == Side::Buy ? bids_[taker.price] : asks_[taker.price];
    level.total += taker.quantity;
    level.orders.push_back(taker);
    index_.emplace(taker.order_id, Locator{taker.side, &level, std::prev(level.orders.end())});
    result.resting_qty = taker.quantity;
    return result;
}

template <typename Levels>
void OrderBook::match(BookOrder& taker, Levels& levels, MatchResult& result) {
    while (taker.quantity > 0 && !levels.empty()) {
        const auto best_level = levels.begin();
        if (!crosses(levels, best_level->first, taker.price)) return;

        Level& level = best_level->second;
        while (taker.quantity > 0 && !level.orders.empty()) {
            BookOrder& maker = level.orders.front();
            if (maker.account_key == taker.account_key) {
                result.cancel_reason = CancelReason::SelfTradePrevention;
                return;
            }
            const Quantity traded = std::min(taker.quantity, maker.quantity);
            const OrderId maker_id = maker.order_id;
            taker.quantity -= traded;
            maker.quantity -= traded;
            level.total -= traded;
            if (maker.quantity == 0) {
                index_.erase(maker_id);
                level.orders.pop_front();
            }
            result.fills.push_back({maker_id, best_level->first, traded, level.total,
                                    static_cast<std::uint32_t>(level.orders.size())});
        }
        if (level.orders.empty()) levels.erase(best_level);
    }
}

template <typename Levels>
CancelReason OrderBook::fill_or_kill_blocker(const BookOrder& taker, const Levels& levels) const {
    Quantity needed = taker.quantity;
    for (const auto& [price, level] : levels) {
        if (!crosses(levels, price, taker.price)) break;
        for (const BookOrder& maker : level.orders) {
            if (maker.account_key == taker.account_key) return CancelReason::SelfTradePrevention;
            needed -= maker.quantity;
            if (needed <= 0) return CancelReason::None;
        }
    }
    return CancelReason::FillOrKillNotFillable;
}

template <typename Levels>
Quantity OrderBook::remove(Levels& levels, std::unordered_map<OrderId, Locator>::iterator found) {
    const Locator locator = found->second;
    const Quantity quantity = locator.it->quantity;
    const Price price = locator.it->price;
    locator.level->total -= quantity;
    locator.level->orders.erase(locator.it);
    if (locator.level->orders.empty()) levels.erase(price);
    index_.erase(found);
    return quantity;
}

Quantity OrderBook::cancel(OrderId order_id) {
    const auto found = index_.find(order_id);
    if (found == index_.end()) return 0;
    return found->second.side == Side::Buy ? remove(bids_, found) : remove(asks_, found);
}

bool OrderBook::reduce(OrderId order_id, Quantity new_quantity) {
    const auto found = index_.find(order_id);
    if (found == index_.end()) return false;
    BookOrder& order = *found->second.it;
    if (new_quantity <= 0 || new_quantity >= order.quantity) return false;
    found->second.level->total -= order.quantity - new_quantity;
    order.quantity = new_quantity;
    return true;
}

BookLevel OrderBook::level(Side side, Price price) const {
    const auto lookup = [price](const auto& levels) {
        const auto found = levels.find(price);
        return found == levels.end() ? BookLevel{price, 0, 0} : to_book_level(price, found->second);
    };
    return side == Side::Buy ? lookup(bids_) : lookup(asks_);
}

std::vector<BookLevel> OrderBook::depth(Side side, std::size_t max_levels) const {
    return side == Side::Buy ? top_of(bids_, max_levels) : top_of(asks_, max_levels);
}

Price OrderBook::best(Side side) const {
    if (side == Side::Buy) return bids_.empty() ? 0 : bids_.begin()->first;
    return asks_.empty() ? 0 : asks_.begin()->first;
}

}  // namespace exch
