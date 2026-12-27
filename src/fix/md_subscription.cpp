#include "md_subscription.h"

#include <quickfix/Fields.h>
#include <quickfix/fix42/MarketDataIncrementalRefresh.h>
#include <quickfix/fix42/MarketDataSnapshotFullRefresh.h>

#include <algorithm>
#include <iterator>

#include "fix_mapping.h"

namespace exch::fix {
namespace {

using Snapshot = FIX42::MarketDataSnapshotFullRefresh;
using Incremental = FIX42::MarketDataIncrementalRefresh;

constexpr char kNew = '0';
constexpr char kChange = '1';
constexpr char kDelete = '2';
constexpr char kBid = '0';
constexpr char kOffer = '1';
constexpr char kTrade = '2';

void add_entry(FIX::Message& message, char action, char type, const Symbol& symbol, Price price,
               Quantity quantity, std::uint32_t order_count) {
    Incremental::NoMDEntries entry;
    entry.setField(FIX::FIELD::MDUpdateAction, std::string(1, action));
    entry.setField(FIX::FIELD::MDEntryType, std::string(1, type));
    entry.setField(FIX::FIELD::Symbol, symbol);
    entry.setField(FIX::FIELD::MDEntryPx, format_price(price));
    entry.setField(FIX::FIELD::MDEntrySize, std::to_string(quantity));
    if (order_count > 0) {
        entry.setField(FIX::FIELD::NumberOfOrders, std::to_string(order_count));
    }
    message.addGroup(entry);
}

}  // namespace

FIX::Message BookView::reset(const std::string& req_id, const BookSnapshot& snapshot,
                             std::size_t depth) {
    seq_ = snapshot.seq;
    depth_ = depth;
    bids_.clear();
    asks_.clear();

    Snapshot message;
    message.setField(FIX::FIELD::MDReqID, req_id);
    message.setField(FIX::FIELD::Symbol, snapshot.symbol);
    message.setField(FIX::FIELD::NoMDEntries, "0");

    const auto add_side = [&](const std::vector<BookLevel>& levels, char type, Levels& view) {
        std::size_t sent = 0;
        for (const BookLevel& level : levels) {
            view[level.price] = {level.quantity, level.order_count};
            if (depth_ != 0 && sent >= depth_) continue;
            ++sent;
            Snapshot::NoMDEntries entry;
            entry.setField(FIX::FIELD::MDEntryType, std::string(1, type));
            entry.setField(FIX::FIELD::MDEntryPx, format_price(level.price));
            entry.setField(FIX::FIELD::MDEntrySize, std::to_string(level.quantity));
            entry.setField(FIX::FIELD::NumberOfOrders, std::to_string(level.order_count));
            message.addGroup(entry);
        }
    };
    add_side(snapshot.bids, kBid, bids_);
    add_side(snapshot.asks, kOffer, asks_);

    if (snapshot.last_trade_price != 0) {
        Snapshot::NoMDEntries entry;
        entry.setField(FIX::FIELD::MDEntryType, std::string(1, kTrade));
        entry.setField(FIX::FIELD::MDEntryPx, format_price(snapshot.last_trade_price));
        message.addGroup(entry);
    }
    return message;
}

bool BookView::apply(const std::string& req_id, const BookDelta& delta, FIX::Message& update) {
    if (delta.seq <= seq_) return false;
    seq_ = delta.seq;

    const bool is_bid = delta.side == Side::Buy;
    Levels& levels = is_bid ? bids_ : asks_;

    const auto visible = [&] {
        Levels top;
        const std::size_t count = std::min(depth_, levels.size());
        if (is_bid) {
            auto it = levels.rbegin();
            for (std::size_t i = 0; i < count; ++i, ++it) top.insert(*it);
        } else {
            auto it = levels.begin();
            for (std::size_t i = 0; i < count; ++i, ++it) top.insert(*it);
        }
        return top;
    };

    // With a full-depth view only the delta's own level can change.
    Levels before;
    if (depth_ != 0) {
        before = visible();
    } else if (const auto it = levels.find(delta.price); it != levels.end()) {
        before.insert(*it);
    }

    if (delta.quantity == 0) {
        levels.erase(delta.price);
    } else {
        levels[delta.price] = {delta.quantity, delta.order_count};
    }

    Levels after;
    if (depth_ != 0) {
        after = visible();
    } else if (const auto it = levels.find(delta.price); it != levels.end()) {
        after.insert(*it);
    }

    Incremental message;
    message.setField(FIX::FIELD::MDReqID, req_id);
    const char type = is_bid ? kBid : kOffer;
    bool changed = false;

    for (const auto& [price, level] : before) {
        if (after.count(price) == 0) {
            add_entry(message, kDelete, type, delta.symbol, price, 0, 0);
            changed = true;
        }
    }
    for (const auto& [price, level] : after) {
        const auto old = before.find(price);
        if (old != before.end() && old->second.quantity == level.quantity &&
            old->second.order_count == level.order_count) {
            continue;
        }
        add_entry(message, old == before.end() ? kNew : kChange, type, delta.symbol, price,
                  level.quantity, level.order_count);
        changed = true;
    }
    if (changed) update = message;
    return changed;
}

FIX::Message trade_update(const std::string& req_id, const TradePrint& trade) {
    Incremental message;
    message.setField(FIX::FIELD::MDReqID, req_id);
    add_entry(message, kNew, kTrade, trade.symbol, trade.price, trade.quantity, 0);
    return message;
}

}  // namespace exch::fix
