// top_of_book.hpp
//
// The cross-thread publish surface: a snapshot of best bid/ask, alignas(64)
// so the whole struct occupies exactly one cache line and never shares a
// line with an unrelated neighbor (false-sharing prevention -- see README).
//
// An empty side is published as has_* = false with price 0 and qty 0.
// Readers must check has_bid/has_ask: 0 can be a valid price (Price is
// signed, and a band may include 0). Before this was fixed, the demo only
// overwrote a price while that side was non-empty, so after the last bid
// left the book, readers kept seeing the old bid price with qty 0.

#pragma once
#include "types.hpp"

struct alignas(64) TopOfBook {
    Price    bid_price = 0;
    Price    ask_price = 0;
    QtyTotal bid_qty   = 0;   // level totals, so QtyTotal (see types.hpp)
    QtyTotal ask_qty   = 0;
    bool     has_bid   = false;
    bool     has_ask   = false;
};

static_assert(sizeof(TopOfBook) == 64, "TopOfBook should occupy exactly one cache line");

// Builds the snapshot from a book. Every field is written every time, so a
// side that has emptied can't leave a stale price behind.
template <class Book>
TopOfBook make_top_of_book(const Book& book) {
    TopOfBook t;
    if (auto bb = book.best_bid()) { t.has_bid = true; t.bid_price = *bb; t.bid_qty = book.best_bid_qty(); }
    if (auto ba = book.best_ask()) { t.has_ask = true; t.ask_price = *ba; t.ask_qty = book.best_ask_qty(); }
    return t;
}
