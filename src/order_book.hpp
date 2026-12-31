// order_book.hpp
//
// A limit order book designed for a hot path: pool-allocated order storage
// (the pool never allocates after startup), an array of price levels (O(1) index,
// cache-sequential -- see the note below on why not std::map), an
// occupancy bitset for best bid/ask found by bit-scan, one word per 64 levels,
// and a zero-allocation match() that writes fills into a caller-provided fixed buffer.
//
// Templated on LookupPolicy (see lookup_policies.hpp) so the OrderId ->
// pool-slot mapping strategy can be swapped and benchmarked independently
// of everything else -- this is exactly what lets src/benchmark_lookup.cpp
// compare unordered_map vs a linked list vs direct array indexing without
// duplicating the book logic three times.
//
// Design note on price levels: std::map is a red-black tree -- O(log n)
// *cache misses* per lookup, because each node is a separate heap
// allocation with no locality. Order book activity clusters overwhelmingly
// near the top of book, which is exactly what a contiguous array is good
// at: O(1) index, sequential in cache, trivially prefetchable. The array
// only covers a bounded price band around base_price; a production system
// either widens the window dynamically or falls back to a spillover
// structure for the rare deep order.
//
// Design note on FIFO within a level: orders at one price level are kept
// in arrival order (price-time priority) using an INDEX-linked doubly
// linked list threaded through the same pool -- not std::list, which
// would allocate one node per order. This is a different data structure
// solving a different problem than the ID lookup above: here we always
// know which bucket (price level) to look in, and need O(1) insert/
// remove at a known position plus in-order traversal. Arbitrary-key
// lookup by OrderId is a different problem, which is why it needs its
// own policy (see lookup_policies.hpp) rather than reusing this list.

#pragma once
#include "types.hpp"
#include "lookup_policies.hpp"
#include "occupancy_bitset.hpp"
#include <vector>
#include <array>
#include <optional>
#include <span>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>

template <OrderIdLookup LookupPolicy, size_t MaxOrders = (1 << 16)>
class OrderBook {
    // Pool slots are uint32_t and UINT32_MAX means "no slot", so the pool must
    // be non-empty (the constructor calls pool_.back()) and smaller than that.
    static_assert(MaxOrders > 0 && MaxOrders < UINT32_MAX, "MaxOrders must be in [1, UINT32_MAX)");

public:
    static constexpr size_t MAX_FILLS = 64;
    struct Fill {
        OrderId resting_id;
        Qty qty;
        Price price;
    };
    struct MatchResult {
        std::array<Fill, MAX_FILLS> fills;
        size_t count = 0;
        bool truncated = false;
        std::span<const Fill> span() const { return {fills.data(), count}; }
    };

    // Throws std::invalid_argument on a bad configuration. Startup only:
    // exceptions are fine here, never on the hot path. The checks run in
    // the initializer list, before any vector is allocated.
    OrderBook(Price base_price, Price tick_size, size_t num_levels)
        : base_price_(base_price),
          tick_size_(checked_tick_size(tick_size)),
          bids_(checked_num_levels(num_levels)),
          asks_(num_levels),
          bid_occ_(num_levels),
          ask_occ_(num_levels),
          pool_(MaxOrders),
          lookup_(MaxOrders) {
        for (uint32_t i = 0; i + 1 < pool_.size(); ++i) pool_[i].next = i + 1;
        pool_.back().next = UINT32_MAX;
        free_head_ = 0;
    }

    // avoid copying by accident
    OrderBook(const OrderBook&) = delete;

    OrderBook& operator=(const OrderBook&) = delete;

    [[nodiscard]] bool add_order(OrderId id, Side side, Price price, Qty qty) {
        // Reject empty orders. Side is an enum but can hold any uint8_t value
        // (e.g. from a decoded message), so validate it too.
        if (qty == 0) return false;
        if (side != Side::Buy && side != Side::Sell) return false;
        int idx = level_index(price);
        if (idx < 0) return false;

        uint32_t slot = alloc_node();
        if (slot == UINT32_MAX) return false;
        // Register the id BEFORE linking the node into its level. insert()
        // rejects a duplicate id (and DirectArrayLookup a cell still held by
        // an older live order) in the same probe; then nothing has changed.
        if (!lookup_.insert(id, slot)) {
            free_node(slot);
            return false;
        }

        pool_[slot].order = Order{id, price, qty, side};

        PriceLevel& level = level_at(side, idx);
        bool was_empty = level.empty();
        append_to_level(level, slot);
        if (was_empty) on_level_filled(side, static_cast<size_t>(idx));
        return true;
    }

    [[nodiscard]] bool cancel_order(OrderId id) {
        auto slot_opt = lookup_.take(id);
        if (!slot_opt) return false;
        uint32_t slot = *slot_opt;
        Order& o = pool_[slot].order;
        int idx = level_index(o.price);

        PriceLevel& level = level_at(o.side, idx);
        unlink_from_level(level, slot);
        if (level.empty()) on_level_emptied(o.side, static_cast<size_t>(idx));

        free_node(slot);
        return true;
    }

    // Reduce a resting order by `by` shares, keeping its place in the queue
    // (the exchange rule for size decreases; ITCH 'X' partial cancel and
    // 'E' execution). Reducing by its whole remaining size, or more,
    // removes it like cancel_order(). One lookup probe; no relinking, and
    // the best price can't change because the level stays non-empty.
    [[nodiscard]] bool reduce_order(OrderId id, Qty by) {
        if (by == 0) return false;
        const auto slot_opt = lookup_.find(id);
        if (!slot_opt) return false;
        Order& o = pool_[*slot_opt].order;
        if (by >= o.qty) return cancel_order(id);   // rare path: second probe is fine
        o.qty -= by;
        level_at(o.side, level_index(o.price)).total_qty -= by;
        return true;
    }

    // Change price and/or size by replacing the order (ITCH 'U'): the order
    // moves to the BACK of its new level, so it loses time priority, as on an
    // exchange. Side is kept. new_id may equal old_id.
    //
    // Every step that can fail happens before the level lists are touched, so
    // a rejected replace leaves the old order, and its queue position, as they
    // were. The order keeps its pool slot.
    [[nodiscard]] bool replace_order(OrderId old_id, OrderId new_id, Price new_price, Qty new_qty) {
        const int new_idx = level_index(new_price);
        if (new_qty == 0 || new_idx < 0) return false;
        const auto slot_opt = lookup_.take(old_id);
        if (!slot_opt) return false;
        const uint32_t slot = *slot_opt;
        // Take old_id out first: with DirectArrayLookup both ids may map to
        // the same cell. insert() refuses a live new_id (or a held cell).
        if (!lookup_.insert(new_id, slot)) {
            (void)lookup_.insert(old_id, slot);   // can't be refused: just taken out
            return false;
        }

        Order& o = pool_[slot].order;
        const int old_idx = level_index(o.price);
        PriceLevel& old_level = level_at(o.side, old_idx);
        unlink_from_level(old_level, slot);
        if (old_level.empty()) on_level_emptied(o.side, static_cast<size_t>(old_idx));

        o.id = new_id;
        o.price = new_price;
        o.qty = new_qty;
        PriceLevel& new_level = level_at(o.side, new_idx);
        const bool was_empty = new_level.empty();
        append_to_level(new_level, slot);
        if (was_empty) on_level_filled(o.side, static_cast<size_t>(new_idx));
        return true;
    }

    // Zero-allocation match against the opposite side, up to limit_price.
    // Fills go into the caller-provided MatchResult (no heap traffic).
    //
    // Returns the quantity NOT traded. If out.truncated is set, matching
    // stopped because the fill buffer was full -- BEFORE touching the next
    // resting order -- so nothing is lost: drain out.fills and call again
    // with the returned quantity.
    Qty match(Side aggressor_side, Price limit_price, Qty qty, MatchResult& out) {
        out.count = 0;
        out.truncated = false;
        if (qty == 0) return 0;
        bool is_buy = (aggressor_side == Side::Buy);

        while (qty > 0) {
            // The opposite side's best level: a cached index, no search.
            const size_t idx = is_buy ? best_ask_ : best_bid_;
            if (idx == kNoLevel) break;

            PriceLevel& level = is_buy ? asks_[idx] : bids_[idx];
            Price level_price = index_to_price(idx);
            if (is_buy && level_price > limit_price) break;
            if (!is_buy && level_price < limit_price) break;

            uint32_t slot = level.head;
            while (slot != UINT32_MAX && qty > 0) {
                if (out.count == MAX_FILLS) {   // buffer full: stop before trading more
                    out.truncated = true;
                    return qty;
                }
                uint32_t next_slot = pool_[slot].next;
                Order& resting = pool_[slot].order;

                Qty traded = std::min(qty, resting.qty);
                out.fills[out.count++] = {resting.id, traded, level_price};

                resting.qty -= traded;
                level.total_qty -= traded;
                qty -= traded;

                if (resting.qty == 0) {
                    unlink_from_level(level, slot);
                    lookup_.erase(resting.id);
                    free_node(slot);
                }
                slot = next_slot;
            }
            if (level.empty()) on_level_emptied(is_buy ? Side::Sell : Side::Buy, idx);
        }
        return qty;
    }

    // O(1): the best level of each side is cached (see on_level_filled /
    // on_level_emptied) -- a load and a multiply, no search.
    std::optional<Price> best_bid() const {
        return best_bid_ == kNoLevel ? std::nullopt : std::optional{index_to_price(best_bid_)};
    }
    std::optional<Price> best_ask() const {
        return best_ask_ == kNoLevel ? std::nullopt : std::optional{index_to_price(best_ask_)};
    }
    QtyTotal qty_at(Side side, Price price) const {
        int idx = level_index(price);
        if (idx < 0) return 0;
        return (side == Side::Buy) ? bids_[idx].total_qty : asks_[idx].total_qty;
    }
    QtyTotal best_bid_qty() const { return best_bid_ == kNoLevel ? 0 : bids_[best_bid_].total_qty; }
    QtyTotal best_ask_qty() const { return best_ask_ == kNoLevel ? 0 : asks_[best_ask_].total_qty; }

    static constexpr const char* lookup_name() { return LookupPolicy::name(); }

private:
    struct OrderNode {
        Order order;
        uint32_t prev = UINT32_MAX;   // index into pool_ for the previous order in this level
        uint32_t next = UINT32_MAX;   // index into pool_ for the next order in this level
    };
    struct PriceLevel {
        QtyTotal total_qty = 0;       // wider than Qty: sum of every order at this level
        uint32_t head = UINT32_MAX;   // index  into pool_ of the first (oldest) order at this price level
        uint32_t tail = UINT32_MAX;   // index  into pool_ of the last (newest) order at this price level
        bool empty() const { return head == UINT32_MAX; }
    };

    Price base_price_, tick_size_;
    std::vector<PriceLevel> bids_,
        asks_;   // index here = (price - base_price_) / tick_size_; level at that index
    OccupancyBitset bid_occ_, ask_occ_;

    // Cached index of the best occupied level per side, or kNoLevel when the
    // side is empty. Maintained by on_level_filled / on_level_emptied, so
    // best_bid()/best_ask() and match()'s level walk never search.
    static constexpr size_t kNoLevel = static_cast<size_t>(-1);
    size_t best_bid_ = kNoLevel;   // highest occupied bid level
    size_t best_ask_ = kNoLevel;   // lowest occupied ask level

    // for a specific order, pool_[slot] is the node containing that order;
    // Many orders at the same price level are linked together via prev/next in the same pool_ array, not
    // consecutive in memory. The pool is preallocated to MaxOrders, and free slots are managed via a free
    // list, free_head_ DO NOT add or remove entries from pool_ using .insert and .erase, BUT re-write on the
    // erased entries: use only [] operator O(1) time, no heap traffic.
    std::vector<OrderNode> pool_;
    uint32_t free_head_;   // the index of the first free slot in pool_
    LookupPolicy lookup_;

    // functions to convert between price and index, and to get the level at a given index for a given side.
    // level_index() returns -1 if the price is out of range or not aligned with tick_size_. index_to_price()
    // converts an index back to a price. level_at() returns a reference to the PriceLevel at the given index
    // for the given side. occupancy() returns a reference to the OccupancyBitset for the given side.
    int level_index(Price price) const {
        // Compare first, then subtract in unsigned: the old signed
        // `price - base_price_` overflowed (undefined behaviour) for prices
        // near INT64_MIN/INT64_MAX. With price >= base the unsigned
        // difference is exact.
        if (price < base_price_) return -1;
        const uint64_t diff = static_cast<uint64_t>(price) - static_cast<uint64_t>(base_price_);
        const uint64_t tick = static_cast<uint64_t>(tick_size_);   // > 0, checked in the constructor
        if (diff % tick != 0) return -1;
        const uint64_t idx = diff / tick;
        if (idx >= bids_.size()) return -1;
        return static_cast<int>(idx);   // num_levels <= INT_MAX, checked in the constructor
    }

    static Price checked_tick_size(Price tick_size) {
        if (tick_size <= 0) throw std::invalid_argument("OrderBook: tick_size must be > 0");
        return tick_size;
    }

    static size_t checked_num_levels(size_t n) {
        // level_index() returns int, so the band must fit in an int.
        if (n == 0 || n > static_cast<size_t>(std::numeric_limits<int>::max()))
            throw std::invalid_argument("OrderBook: num_levels must be in [1, INT_MAX]");
        return n;
    }

    Price index_to_price(size_t idx) const { return base_price_ + static_cast<Price>(idx) * tick_size_; }

    PriceLevel& level_at(Side side, int idx) { return (side == Side::Buy) ? bids_[idx] : asks_[idx]; }

    OccupancyBitset& occupancy(Side side) { return (side == Side::Buy) ? bid_occ_ : ask_occ_; }

    // A level went from empty to non-empty: mark it, and it becomes the best
    // if it beats the cached best (higher bid / lower ask). One comparison.
    void on_level_filled(Side side, size_t idx) {
        occupancy(side).set(idx);
        if (side == Side::Buy) {
            if (best_bid_ == kNoLevel || idx > best_bid_) best_bid_ = idx;
        } else {
            if (best_ask_ == kNoLevel || idx < best_ask_) best_ask_ = idx;
        }
    }

    // A level went from non-empty to empty: unmark it, and if it was the best,
    // search for the next best STARTING FROM IT (not from the end of the band):
    // usually resolved inside the same 64-bit word with one bit-scan.
    void on_level_emptied(Side side, size_t idx) {
        occupancy(side).clear(idx);
        if (side == Side::Buy) {
            if (idx == best_bid_)
                best_bid_ = idx == 0 ? kNoLevel : bid_occ_.find_prev(idx - 1).value_or(kNoLevel);
        } else {
            if (idx == best_ask_) best_ask_ = ask_occ_.find_next(idx + 1).value_or(kNoLevel);
        }
    }

    // Pool management: alloc_node() returns a free slot index, or UINT32_MAX if the pool is exhausted.
    // free_node() returns a slot to the free list. append_to_level() adds a node to the end of a price
    // level's linked list, updating total_qty. unlink_from_level() removes a node from a price level's linked
    // list, updating total_qty.
    uint32_t alloc_node() {
        if (free_head_ == UINT32_MAX) return UINT32_MAX;
        uint32_t slot = free_head_;
        free_head_ = pool_[slot].next;
        pool_[slot].prev = pool_[slot].next = UINT32_MAX;
        return slot;
    }
    void free_node(uint32_t slot) {
        pool_[slot].next = free_head_;
        free_head_ = slot;
    }

    // Append a node to the end of a price level's linked list. If the level was empty, set head and tail to
    // this slot. Update total_qty.
    void append_to_level(PriceLevel& level, uint32_t slot) {
        pool_[slot].prev = level.tail;
        pool_[slot].next = UINT32_MAX;
        if (level.tail != UINT32_MAX) pool_[level.tail].next = slot;
        else level.head = slot;
        level.tail = slot;
        level.total_qty += pool_[slot].order.qty;
    }
    void unlink_from_level(PriceLevel& level, uint32_t slot) {
        uint32_t p = pool_[slot].prev, n = pool_[slot].next;
        if (p != UINT32_MAX) pool_[p].next = n;
        else level.head = n;
        if (n != UINT32_MAX) pool_[n].prev = p;
        else level.tail = p;
        level.total_qty -= pool_[slot].order.qty;
    }
};
