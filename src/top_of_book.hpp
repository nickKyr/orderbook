// top_of_book.hpp
//
// The cross-thread publish surface: a snapshot of best bid/ask, alignas(64)
// so the whole struct occupies exactly one cache line and never shares a
// line with an unrelated neighbor (false-sharing prevention -- see README).

#pragma once
#include "types.hpp"

struct alignas(64) TopOfBook {
    Price bid_price = 0;
    Price ask_price = 0;
    QtyTotal bid_qty = 0;   // level totals, so QtyTotal (see types.hpp)
    QtyTotal ask_qty = 0;
};

static_assert(sizeof(TopOfBook) == 64, "TopOfBook should occupy exactly one cache line");
