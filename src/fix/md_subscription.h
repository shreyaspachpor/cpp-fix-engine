#pragma once

#include <quickfix/Message.h>

#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "exchange/events.h"

namespace exch::fix {

// The book as one subscriber has been told it. Needed to limit updates to the
// requested depth and to distinguish new levels from changed ones.
class BookView {
public:
    // Replaces the view and returns the W message. depth 0 means the full book.
    FIX::Message reset(const std::string& req_id, const BookSnapshot& snapshot, std::size_t depth);

    // Returns false when the delta is already covered or changes nothing visible.
    bool apply(const std::string& req_id, const BookDelta& delta, FIX::Message& update);

private:
    struct Level {
        Quantity quantity = 0;
        std::uint32_t order_count = 0;
    };
    using Levels = std::map<Price, Level>;

    SeqNum seq_ = 0;
    std::size_t depth_ = 0;
    Levels bids_;
    Levels asks_;
};

FIX::Message trade_update(const std::string& req_id, const TradePrint& trade);

struct Subscription {
    std::string req_id;
    std::map<Symbol, BookView> books;
};

}  // namespace exch::fix
