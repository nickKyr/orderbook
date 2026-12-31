// Unit and randomized differential tests for OrderBook, run once per lookup policy.

#include "types.hpp"
#include "lookup_policies.hpp"
#include "order_book.hpp"
#include "top_of_book.hpp"
#include "occupancy_bitset.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <memory>

namespace {

constexpr std::size_t kMax = 4096;

// Every test runs once per lookup policy.
template <class P>
class OrderBookTest : public ::testing::Test {
protected:
    using Book = OrderBook<P, kMax>;
    Book book{/*base_price=*/100, /*tick_size=*/1, /*num_levels=*/1000};
    typename Book::MatchResult mr;
};

using Policies = ::testing::Types<HashMapLookup, DirectArrayLookup, LinkedListLookup>;
TYPED_TEST_SUITE(OrderBookTest, Policies);

TYPED_TEST(OrderBookTest, EmptyBook) {
    EXPECT_FALSE(this->book.best_bid());
    EXPECT_FALSE(this->book.best_ask());
    EXPECT_EQ(this->book.best_bid_qty(), 0);
    this->book.match(Side::Buy, 2000, 10, this->mr);
    EXPECT_EQ(this->mr.count, 0u);
}

TYPED_TEST(OrderBookTest, AddUpdatesBest) {
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Buy, 150, 10));
    ASSERT_TRUE(b.add_order(2, Side::Buy, 155, 5));
    ASSERT_TRUE(b.add_order(3, Side::Sell, 160, 7));
    ASSERT_TRUE(b.add_order(4, Side::Sell, 158, 3));
    EXPECT_EQ(b.best_bid(), 155);
    EXPECT_EQ(b.best_ask(), 158);
    EXPECT_EQ(b.best_bid_qty(), 5);
    EXPECT_EQ(b.best_ask_qty(), 3);
}

TYPED_TEST(OrderBookTest, RejectsOutOfBandAndDuplicates) {
    auto& b = this->book;
    EXPECT_FALSE(b.add_order(1, Side::Buy, 99, 10));     // below band
    EXPECT_FALSE(b.add_order(1, Side::Buy, 1100, 10));   // above band
    ASSERT_TRUE(b.add_order(1, Side::Buy, 150, 10));
    EXPECT_FALSE(b.add_order(1, Side::Sell, 170, 10));   // duplicate id
    EXPECT_EQ(b.qty_at(Side::Sell, 170), 0);
    EXPECT_FALSE(b.cancel_order(999));   // unknown id
    EXPECT_TRUE(b.cancel_order(1));
    EXPECT_FALSE(b.cancel_order(1));   // double cancel
}

TYPED_TEST(OrderBookTest, NonUnitTickRejectsOffTickPrices) {
    OrderBook<TypeParam, kMax> b(1000, 5, 100);
    EXPECT_TRUE(b.add_order(1, Side::Buy, 1005, 1));
    EXPECT_FALSE(b.add_order(2, Side::Buy, 1007, 1));
    EXPECT_EQ(b.best_bid(), 1005);
}

TYPED_TEST(OrderBookTest, CancelBestMovesBest) {
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Buy, 150, 10));
    ASSERT_TRUE(b.add_order(2, Side::Buy, 140, 10));
    ASSERT_TRUE(b.add_order(3, Side::Sell, 300, 10));
    ASSERT_TRUE(b.add_order(4, Side::Sell, 900, 10));   // a different 64-bit bitset word
    ASSERT_TRUE(b.cancel_order(1));
    EXPECT_EQ(b.best_bid(), 140);
    ASSERT_TRUE(b.cancel_order(3));
    EXPECT_EQ(b.best_ask(), 900);
    ASSERT_TRUE(b.cancel_order(2));
    ASSERT_TRUE(b.cancel_order(4));
    EXPECT_FALSE(b.best_bid());
    EXPECT_FALSE(b.best_ask());
}

TYPED_TEST(OrderBookTest, CancelHeadMiddleTail) {
    auto& b = this->book;
    for (OrderId id = 1; id <= 5; ++id) ASSERT_TRUE(b.add_order(id, Side::Sell, 200, static_cast<Qty>(id)));
    ASSERT_TRUE(b.cancel_order(1));   // head
    ASSERT_TRUE(b.cancel_order(3));   // middle
    ASSERT_TRUE(b.cancel_order(5));   // tail
    EXPECT_EQ(b.qty_at(Side::Sell, 200), 2 + 4);
    b.match(Side::Buy, 200, 100, this->mr);
    ASSERT_EQ(this->mr.count, 2u);
    EXPECT_EQ(this->mr.fills[0].resting_id, 2u);
    EXPECT_EQ(this->mr.fills[1].resting_id, 4u);
}

TYPED_TEST(OrderBookTest, PriceTimePriorityAndPartialFill) {
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Sell, 200, 10));
    ASSERT_TRUE(b.add_order(2, Side::Sell, 200, 10));
    ASSERT_TRUE(b.add_order(3, Side::Sell, 199, 5));
    b.match(Side::Buy, 200, 12, this->mr);
    ASSERT_EQ(this->mr.count, 2u);
    EXPECT_EQ(this->mr.fills[0].resting_id, 3u);   // better price first
    EXPECT_EQ(this->mr.fills[0].price, 199);
    EXPECT_EQ(this->mr.fills[1].resting_id, 1u);   // then the oldest order at 200
    EXPECT_EQ(this->mr.fills[1].qty, 7);
    EXPECT_EQ(b.qty_at(Side::Sell, 200), 13);
    EXPECT_EQ(b.best_ask(), 200);
}

TYPED_TEST(OrderBookTest, SweepStopsAtLimit) {
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Buy, 150, 10));
    ASSERT_TRUE(b.add_order(2, Side::Buy, 149, 10));
    ASSERT_TRUE(b.add_order(3, Side::Buy, 148, 10));
    b.match(Side::Sell, 149, 50, this->mr);
    EXPECT_EQ(this->mr.count, 2u);
    EXPECT_EQ(b.best_bid(), 148);
}

TYPED_TEST(OrderBookTest, PoolExhaustionIsAnError) {
    OrderBook<TypeParam, 8> b(0, 1, 100);
    for (OrderId id = 1; id <= 8; ++id) ASSERT_TRUE(b.add_order(id, Side::Buy, 10, 1));
    EXPECT_FALSE(b.add_order(9, Side::Buy, 10, 1));
    EXPECT_EQ(b.qty_at(Side::Buy, 10), 8);
    ASSERT_TRUE(b.cancel_order(3));
    EXPECT_TRUE(b.add_order(9, Side::Buy, 10, 1));
}

// ---- match(): fill buffer and untraded quantity ----

TYPED_TEST(OrderBookTest, MatchStopsWhenFillBufferIsFullAndResumes) {
    // When the fill buffer is full, match() stops and reports the untraded quantity.
    using Book = typename TestFixture::Book;
    auto& b = this->book;
    constexpr std::size_t n = Book::MAX_FILLS + 36;   // 100 orders of 1 lot
    for (OrderId id = 1; id <= n; ++id) ASSERT_TRUE(b.add_order(id, Side::Sell, 200, 1));

    Qty rem = b.match(Side::Buy, 200, static_cast<Qty>(n), this->mr);
    EXPECT_TRUE(this->mr.truncated);
    EXPECT_EQ(this->mr.count, Book::MAX_FILLS);
    EXPECT_EQ(rem, 36u);                         // not traded, and not lost
    EXPECT_EQ(b.qty_at(Side::Sell, 200), 36u);   // the book agrees
    EXPECT_EQ(this->mr.fills[0].resting_id, 1u);
    EXPECT_EQ(this->mr.fills[Book::MAX_FILLS - 1].resting_id, Book::MAX_FILLS);

    rem = b.match(Side::Buy, 200, rem, this->mr);   // caller resumes
    EXPECT_FALSE(this->mr.truncated);
    EXPECT_EQ(this->mr.count, 36u);
    EXPECT_EQ(this->mr.fills[0].resting_id, Book::MAX_FILLS + 1);   // continues in time priority
    EXPECT_EQ(rem, 0u);
    EXPECT_FALSE(b.best_ask());
}

TYPED_TEST(OrderBookTest, MatchReturnsUntradedQty) {
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Sell, 200, 10));
    ASSERT_TRUE(b.add_order(2, Side::Sell, 205, 10));
    EXPECT_EQ(b.match(Side::Buy, 201, 25, this->mr), 15u);   // limit 201: only the 200 level crosses
    EXPECT_FALSE(this->mr.truncated);
    EXPECT_EQ(b.match(Side::Buy, 300, 4, this->mr), 0u);   // fully filled
    EXPECT_EQ(b.match(Side::Buy, 300, 0, this->mr), 0u);   // nothing to do
    EXPECT_EQ(b.qty_at(Side::Sell, 205), 6u);
}

TYPED_TEST(OrderBookTest, ExactlyMaxFillsIsNotTruncated) {
    // Filling exactly MAX_FILLS orders with nothing left over is a complete match.
    using Book = typename TestFixture::Book;
    auto& b = this->book;
    for (OrderId id = 1; id <= Book::MAX_FILLS; ++id) ASSERT_TRUE(b.add_order(id, Side::Buy, 150, 1));
    ASSERT_TRUE(b.add_order(1000, Side::Buy, 140, 1));   // a worse level the limit excludes
    EXPECT_EQ(b.match(Side::Sell, 150, static_cast<Qty>(Book::MAX_FILLS), this->mr), 0u);
    EXPECT_FALSE(this->mr.truncated);
    EXPECT_EQ(this->mr.count, Book::MAX_FILLS);
    EXPECT_EQ(b.best_bid(), 140);
}

// ---- Input validation ----

TYPED_TEST(OrderBookTest, RejectsBadInput) {
    auto& b = this->book;
    EXPECT_FALSE(b.add_order(1, Side::Buy, 150, 0));   // zero qty
    if constexpr (std::is_signed_v<Qty>) {
        EXPECT_FALSE(b.add_order(2, Side::Buy, 151, -50));   // negative qty
    }
    EXPECT_FALSE(b.add_order(3, static_cast<Side>(7), 152, 10));   // not Buy or Sell
    EXPECT_FALSE(b.best_bid());
    EXPECT_FALSE(b.best_ask());
    EXPECT_EQ(b.qty_at(Side::Buy, 150), 0);
    EXPECT_EQ(b.qty_at(Side::Buy, 151), 0);
    // Rejected ids were never registered: they can be used for a valid order.
    EXPECT_TRUE(b.add_order(1, Side::Buy, 150, 10));
    EXPECT_TRUE(b.add_order(3, Side::Sell, 152, 10));
    EXPECT_EQ(b.best_bid_qty(), 10);
}

TYPED_TEST(OrderBookTest, ExtremePricesAreRejectedWithoutOverflow) {
    // Prices at the int64 limits must be rejected without signed overflow
    // (checked by the -DOB_SANITIZE=address,undefined build).
    constexpr Price kMin = std::numeric_limits<Price>::min();
    constexpr Price kMax64 = std::numeric_limits<Price>::max();
    auto& b = this->book;   // base 100
    EXPECT_FALSE(b.add_order(1, Side::Buy, kMin, 1));
    EXPECT_FALSE(b.add_order(2, Side::Sell, kMax64, 1));
    EXPECT_EQ(b.qty_at(Side::Buy, kMin), 0);
    OrderBook<TypeParam, kMax> neg(/*base_price=*/-100, /*tick_size=*/1, /*num_levels=*/1000);
    EXPECT_FALSE(neg.add_order(3, Side::Sell, kMax64, 1));
    EXPECT_TRUE(neg.add_order(4, Side::Buy, -50, 1));   // negative prices inside the band are fine
    EXPECT_EQ(neg.best_bid(), -50);
}

TYPED_TEST(OrderBookTest, MatchIgnoresNonPositiveQty) {
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Sell, 200, 10));
    b.match(Side::Buy, 200, 0, this->mr);
    EXPECT_EQ(this->mr.count, 0u);
    if constexpr (std::is_signed_v<Qty>) {   // unsigned Qty: -5 would become ~4.29e9
        b.match(Side::Buy, 200, -5, this->mr);
        EXPECT_EQ(this->mr.count, 0u);
    }
    EXPECT_EQ(b.qty_at(Side::Sell, 200), 10);
}

TYPED_TEST(OrderBookTest, LevelTotalDoesNotWrap) {
    // Level totals are QtyTotal (64-bit): three orders of 2^31 must not wrap a 32-bit sum.
    auto& b = this->book;
    constexpr Qty big = std::numeric_limits<Qty>::max() / 2 + 1;   // 2^31 for uint32_t
    for (OrderId id = 1; id <= 3; ++id) ASSERT_TRUE(b.add_order(id, Side::Buy, 150, big));
    EXPECT_EQ(b.qty_at(Side::Buy, 150), QtyTotal{big} * 3);
    EXPECT_EQ(b.best_bid_qty(), QtyTotal{big} * 3);
    ASSERT_TRUE(b.cancel_order(2));
    EXPECT_EQ(b.qty_at(Side::Buy, 150), QtyTotal{big} * 2);
    b.match(Side::Sell, 150, big, this->mr);   // fills order 1 exactly
    ASSERT_EQ(this->mr.count, 1u);
    EXPECT_EQ(this->mr.fills[0].resting_id, 1u);
    EXPECT_EQ(b.best_bid_qty(), QtyTotal{big});
}

// ---- Top-of-book snapshot ----

TYPED_TEST(OrderBookTest, SnapshotOfEmptyBookHasNoSides) {
    const TopOfBook t = make_top_of_book(this->book);
    EXPECT_FALSE(t.has_bid);
    EXPECT_FALSE(t.has_ask);
    EXPECT_EQ(t.bid_price, 0);
    EXPECT_EQ(t.ask_qty, 0u);
}

TYPED_TEST(OrderBookTest, SnapshotClearsASideThatEmptied) {
    // A side that empties must read as empty, not keep its last price.
    auto& b = this->book;
    ASSERT_TRUE(b.add_order(1, Side::Buy, 150, 10));
    ASSERT_TRUE(b.add_order(2, Side::Sell, 160, 7));
    TopOfBook t = make_top_of_book(b);
    EXPECT_TRUE(t.has_bid);
    EXPECT_EQ(t.bid_price, 150);
    EXPECT_EQ(t.bid_qty, 10u);
    EXPECT_TRUE(t.has_ask);
    EXPECT_EQ(t.ask_price, 160);
    EXPECT_EQ(t.ask_qty, 7u);

    ASSERT_TRUE(b.cancel_order(1));   // bid side now empty
    t = make_top_of_book(b);
    EXPECT_FALSE(t.has_bid);
    EXPECT_EQ(t.bid_price, 0);   // not the stale 150
    EXPECT_EQ(t.bid_qty, 0u);
    EXPECT_TRUE(t.has_ask);
    EXPECT_EQ(t.ask_price, 160);

    b.match(Side::Buy, 160, 7, this->mr);   // ask side emptied by a trade
    t = make_top_of_book(b);
    EXPECT_FALSE(t.has_ask);
    EXPECT_EQ(t.ask_price, 0);
}

TEST(OrderBookConfig, ConstructorRejectsBadConfiguration) {
    // Checked before anything is allocated, so a huge num_levels throws
    // instead of trying to allocate it.
    using B = OrderBook<HashMapLookup, 64>;
    EXPECT_THROW(B(0, /*tick_size=*/0, 100), std::invalid_argument);
    EXPECT_THROW(B(0, /*tick_size=*/-5, 100), std::invalid_argument);
    EXPECT_THROW(B(0, 1, /*num_levels=*/0), std::invalid_argument);
    EXPECT_THROW(B(0, 1, static_cast<std::size_t>(std::numeric_limits<int>::max()) + 1),
                 std::invalid_argument);
    EXPECT_NO_THROW(B(0, 1, 100));
}

// ---- DirectArrayLookup: bounded, never resizes ----

TEST(DirectArrayLookup, IdZeroAndHugeIdsAreSafe) {
    // Id 0 and very large ids are safe: the table is indexed by id & mask and never grows.
    OrderBook<DirectArrayLookup, 64> b(0, 1, 100);
    EXPECT_TRUE(b.add_order(0, Side::Buy, 10, 1));
    EXPECT_TRUE(b.add_order(1'000'000'000'001ull, Side::Buy, 11, 1));
    EXPECT_EQ(b.best_bid(), 11);
    EXPECT_TRUE(b.cancel_order(0));
    EXPECT_TRUE(b.cancel_order(1'000'000'000'001ull));
    EXPECT_FALSE(b.best_bid());
}

TEST(DirectArrayLookup, RejectsLiveIdCollisionInsteadOfOverwriting) {
    DirectArrayLookup d(8);   // 64 entries
    ASSERT_EQ(d.table_size(), 64u);
    ASSERT_TRUE(d.insert(5, 1));
    EXPECT_FALSE(d.insert(5 + 64, 2));   // same entry, still live
    EXPECT_EQ(d.find(5), 1u);
    EXPECT_FALSE(d.find(5 + 64).has_value());
    d.erase(5 + 64);   // erasing a non-resident id is a no-op
    EXPECT_EQ(d.find(5), 1u);
    d.erase(5);
    EXPECT_TRUE(d.insert(5 + 64, 2));   // entry free again
}

TEST(DirectArrayLookup, RejectedAddLeavesBookUnchanged) {
    OrderBook<DirectArrayLookup, 8> b(0, 1, 100);   // table: 64 entries
    ASSERT_TRUE(b.add_order(3, Side::Buy, 10, 5));
    EXPECT_FALSE(b.add_order(3 + 64, Side::Sell, 20, 7));
    EXPECT_FALSE(b.best_ask());
    EXPECT_EQ(b.qty_at(Side::Sell, 20), 0);
    // The rejected add must not have leaked a pool slot: all 8 still usable.
    ASSERT_TRUE(b.cancel_order(3));
    for (OrderId id = 1; id <= 8; ++id) EXPECT_TRUE(b.add_order(id, Side::Buy, 10, 1));
}

// Regression: when the lookup refused new_id, replace_order() used to cancel the
// old order and re-add it at the BACK of its level, losing time priority.
TEST(DirectArrayLookup, RejectedReplaceKeepsTimePriority) {
    using Book = OrderBook<DirectArrayLookup, 8>;   // table: 64 entries
    Book b(0, 1, 100);
    ASSERT_TRUE(b.add_order(1, Side::Buy, 10, 5));
    ASSERT_TRUE(b.add_order(2, Side::Buy, 10, 5));
    ASSERT_TRUE(b.add_order(3, Side::Buy, 9, 5));
    EXPECT_FALSE(b.replace_order(1, 3 + 64, 11, 7));   // cell held by live order 3
    EXPECT_EQ(b.best_bid(), 10);
    EXPECT_EQ(b.qty_at(Side::Buy, 10), 10u);

    Book::MatchResult mr;
    EXPECT_EQ(b.match(Side::Sell, 10, 5, mr), 0u);
    ASSERT_EQ(mr.count, 1u);
    EXPECT_EQ(mr.fills[0].resting_id, 1u);   // still first in the queue
    EXPECT_TRUE(b.cancel_order(2));
    EXPECT_TRUE(b.cancel_order(3));
}

// new_id may map to the very cell old_id holds: the replace itself frees it.
TEST(DirectArrayLookup, ReplaceIntoOwnCellSucceeds) {
    OrderBook<DirectArrayLookup, 8> b(0, 1, 100);   // table: 64 entries
    ASSERT_TRUE(b.add_order(1, Side::Buy, 10, 5));
    ASSERT_TRUE(b.replace_order(1, 1 + 64, 11, 7));
    EXPECT_EQ(b.best_bid(), 11);
    EXPECT_EQ(b.best_bid_qty(), 7u);
    EXPECT_FALSE(b.cancel_order(1));
    EXPECT_TRUE(b.cancel_order(1 + 64));
}

// ---- OccupancyBitset ----

TEST(OccupancyBitset, FindNextAndPrevAcrossWordBoundaries) {
    OccupancyBitset b(200);
    EXPECT_FALSE(b.find_first());
    EXPECT_FALSE(b.find_last());
    EXPECT_FALSE(b.find_next(0));
    EXPECT_FALSE(b.find_prev(199));
    for (std::size_t i : {0u, 63u, 64u, 130u, 199u}) b.set(i);
    EXPECT_EQ(b.find_first(), 0u);
    EXPECT_EQ(b.find_last(), 199u);
    EXPECT_EQ(b.find_next(1), 63u);              // same word, masked start
    EXPECT_EQ(b.find_next(64), 64u);             // exactly on a set bit
    EXPECT_EQ(b.find_next(65), 130u);            // crosses into the next word
    EXPECT_EQ(b.find_next(200), std::nullopt);   // past the end
    EXPECT_EQ(b.find_prev(198), 130u);
    EXPECT_EQ(b.find_prev(129), 64u);   // crosses into the previous word
    EXPECT_EQ(b.find_prev(62), 0u);
    b.clear(0);
    EXPECT_EQ(b.find_prev(62), std::nullopt);   // nothing below
    EXPECT_TRUE(b.test(63));
    EXPECT_FALSE(b.test(0));
}

TEST(OccupancyBitset, RandomAgainstStdSet) {
    for (std::size_t n : {1u, 63u, 64u, 65u, 1000u}) {
        OccupancyBitset b(n);
        std::set<std::size_t> ref;
        std::mt19937_64 rng(n);
        for (int i = 0; i < 20000; ++i) {
            const std::size_t k = rng() % n;
            if (rng() & 1) {
                b.set(k);
                ref.insert(k);
            } else {
                b.clear(k);
                ref.erase(k);
            }
            const std::size_t q = rng() % n;
            const auto nx = ref.lower_bound(q);   // first >= q
            ASSERT_EQ(b.find_next(q), nx == ref.end() ? std::nullopt : std::optional{*nx});
            const auto pv = ref.upper_bound(q);   // first > q; the one before is <= q
            ASSERT_EQ(b.find_prev(q), pv == ref.begin() ? std::nullopt : std::optional{*std::prev(pv)});
        }
    }
}

// ---------------------------------------------------------------------------
// Randomized differential test against a simple, obviously-correct reference
// (std::map of price -> std::deque of orders).
// Any difference in fills, priority, best prices or level totals fails the test.
// One aggressive order in four sweeps up to 3000 lots, so many need more than
// MAX_FILLS fills and exercise match()'s stop-and-resume path.
// ---------------------------------------------------------------------------
struct RefBook {
    struct O {
        OrderId id;
        Qty qty;
    };
    struct F {
        OrderId id;
        Qty q;
        Price p;
    };
    std::map<Price, std::deque<O>> bids, asks;
    std::unordered_map<OrderId, std::pair<Side, Price>> where;

    void add(OrderId id, Side s, Price p, Qty q) {
        (s == Side::Buy ? bids : asks)[p].push_back({id, q});
        where[id] = {s, p};
    }
    bool cancel(OrderId id) {
        auto it = where.find(id);
        if (it == where.end()) return false;
        auto& m = it->second.first == Side::Buy ? bids : asks;
        auto& dq = m[it->second.second];
        for (auto d = dq.begin(); d != dq.end(); ++d)
            if (d->id == id) {
                dq.erase(d);
                break;
            }
        if (dq.empty()) m.erase(it->second.second);
        where.erase(it);
        return true;
    }
    Qty match(Side s, Price limit, Qty q, std::vector<F>& fills) {
        auto& m = s == Side::Buy ? asks : bids;
        while (q > 0 && !m.empty()) {
            auto lvl = s == Side::Buy ? m.begin() : std::prev(m.end());
            if (s == Side::Buy ? lvl->first > limit : lvl->first < limit) break;
            auto& dq = lvl->second;
            while (q > 0 && !dq.empty()) {
                Qty t = std::min(q, dq.front().qty);
                fills.push_back({dq.front().id, t, lvl->first});
                q -= t;
                dq.front().qty -= t;
                if (dq.front().qty == 0) {
                    where.erase(dq.front().id);
                    dq.pop_front();
                }
            }
            if (dq.empty()) m.erase(lvl);
        }
        return q;
    }
    std::optional<Price> best_bid() const {
        return bids.empty() ? std::nullopt : std::optional{bids.rbegin()->first};
    }
    std::optional<Price> best_ask() const {
        return asks.empty() ? std::nullopt : std::optional{asks.begin()->first};
    }
    QtyTotal total(Side s, Price p) const {
        auto& m = s == Side::Buy ? bids : asks;
        auto it = m.find(p);
        QtyTotal t = 0;
        if (it != m.end())
            for (auto& o : it->second) t += o.qty;
        return t;
    }
};

template <class P>
void run_differential(uint64_t seed, int ops) {
    constexpr Price kBase = 1000;
    constexpr std::size_t kLevels = 5000;
    OrderBook<P, kMax> book(kBase, 1, kLevels);
    typename OrderBook<P, kMax>::MatchResult mr;
    RefBook ref;
    std::mt19937_64 rng(seed);
    std::vector<OrderId> live;
    OrderId next_id = 1;
    Price mid = kBase + static_cast<Price>(kLevels / 2);

    for (int i = 0; i < ops; ++i) {
        const int r = static_cast<int>(rng() % 100);
        if ((r < 55 && live.size() < kMax - 1) || live.empty()) {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            // Occasionally jump the mid so the touch crosses bitset words.
            if (rng() % 50 == 0)
                mid = std::clamp<Price>(mid + static_cast<Price>(rng() % 401) - 200, kBase + 100,
                                        kBase + static_cast<Price>(kLevels) - 100);
            const Price off = static_cast<Price>(rng() % 60);
            const Price p = s == Side::Buy ? mid - 1 - off : mid + off;
            // Occasionally a burst of 80 one-lot orders at one price (a stack
            // building up at a level), so later sweeps need more than
            // MAX_FILLS fills and exercise match()'s stop-and-resume path.
            const int burst = (rng() % 100 == 0) ? 80 : 1;
            for (int k = 0; k < burst && live.size() < kMax - 1; ++k) {
                const Qty q = burst > 1 ? 1 : 1 + static_cast<Qty>(rng() % 20);
                const OrderId id = next_id++;
                if (!book.add_order(id, s, p, q)) {
                    // Only legitimate reject: DirectArrayLookup's entry for this id is
                    // still held by an older resting order (live-id span >= table size).
                    ASSERT_TRUE((std::is_same_v<P, DirectArrayLookup>)) << "op " << i;
                    const std::size_t mask = DirectArrayLookup::table_size_for(kMax) - 1;
                    ASSERT_TRUE(std::any_of(live.begin(), live.end(),
                                            [&](OrderId l) { return (l & mask) == (id & mask); }));
                    continue;
                }
                ref.add(id, s, p, q);
                live.push_back(id);
            }
        } else if (r < 90) {
            const std::size_t k = rng() % live.size();
            const OrderId id = (rng() % 20 == 0) ? next_id + 1000 : live[k];   // sometimes an unknown id
            ASSERT_EQ(book.cancel_order(id), ref.cancel(id));
            if (id == live[k]) {
                live[k] = live.back();
                live.pop_back();
            }
        } else {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price lim =
                s == Side::Buy ? mid + static_cast<Price>(rng() % 30) : mid - static_cast<Price>(rng() % 30);
            // One aggressive order in four is a large sweep (up to 3000 lots,
            // i.e. often more than MAX_FILLS fills), so the stop-and-resume
            // path of match() is exercised thousands of times per run.
            const Qty q = 1 + static_cast<Qty>(rng() % (rng() % 4 == 0 ? 3000 : 400));
            std::vector<RefBook::F> want;
            const Qty want_rem = ref.match(s, lim, q, want);
            std::vector<RefBook::F> got;
            Qty rem = q;
            do {
                rem = book.match(s, lim, rem, mr);
                for (std::size_t j = 0; j < mr.count; ++j)
                    got.push_back({mr.fills[j].resting_id, mr.fills[j].qty, mr.fills[j].price});
            } while (mr.truncated);
            ASSERT_EQ(rem, want_rem) << "op " << i;
            ASSERT_EQ(got.size(), want.size()) << "op " << i;
            for (std::size_t j = 0; j < want.size(); ++j) {
                ASSERT_EQ(got[j].id, want[j].id);
                ASSERT_EQ(got[j].q, want[j].q);
                ASSERT_EQ(got[j].p, want[j].p);
            }
            std::erase_if(live, [&](OrderId id) { return !ref.where.contains(id); });
        }
        ASSERT_EQ(book.best_bid(), ref.best_bid()) << "op " << i;
        ASSERT_EQ(book.best_ask(), ref.best_ask()) << "op " << i;
        if (auto bb = ref.best_bid()) { ASSERT_EQ(book.best_bid_qty(), ref.total(Side::Buy, *bb)); }
        if (auto ba = ref.best_ask()) { ASSERT_EQ(book.best_ask_qty(), ref.total(Side::Sell, *ba)); }
        if (i % 512 == 0) {
            for (Price p = kBase; p < kBase + static_cast<Price>(kLevels); ++p) {
                ASSERT_EQ(book.qty_at(Side::Buy, p), ref.total(Side::Buy, p));
                ASSERT_EQ(book.qty_at(Side::Sell, p), ref.total(Side::Sell, p));
            }
        }
    }
}

TYPED_TEST(OrderBookTest, DifferentialVsReference) {
    const int ops = std::is_same_v<TypeParam, LinkedListLookup> ? 30000 : 200000;
    for (uint64_t seed : {1u, 2u, 3u}) run_differential<TypeParam>(seed, ops);
}

template <class L>
class LookupContract : public ::testing::Test {};
using LookupPolicies = ::testing::Types<HashMapLookup, LinkedListLookup, DirectArrayLookup>;
TYPED_TEST_SUITE(LookupContract, LookupPolicies);

TYPED_TEST(LookupContract, InsertRejectsDuplicateAndTakeRemoves) {
    TypeParam lookup(64);
    EXPECT_TRUE(lookup.insert(7, 3));
    EXPECT_FALSE(lookup.insert(7, 4));                       // duplicate rejected...
    EXPECT_EQ(lookup.find(7), std::optional<uint32_t>{3});   // ...and not overwritten
    EXPECT_EQ(lookup.take(7), std::optional<uint32_t>{3});
    EXPECT_FALSE(lookup.take(7).has_value());   // gone after take
    EXPECT_FALSE(lookup.contains(7));
}

template <class L>
class ReduceReplace : public ::testing::Test {
protected:
    using Book = OrderBook<L, 1024>;
    std::unique_ptr<Book> book = std::make_unique<Book>(9000, 1, 2000);
    typename Book::MatchResult mr;
};
using ReducePolicies = ::testing::Types<HashMapLookup, LinkedListLookup, DirectArrayLookup>;
TYPED_TEST_SUITE(ReduceReplace, ReducePolicies);

TYPED_TEST(ReduceReplace, ReduceKeepsTimePriority) {
    auto& b = *this->book;
    ASSERT_TRUE(b.add_order(1, Side::Sell, 10001, 100));
    ASSERT_TRUE(b.add_order(2, Side::Sell, 10001, 50));
    ASSERT_TRUE(b.reduce_order(1, 60));
    EXPECT_EQ(b.qty_at(Side::Sell, 10001), 90u);
    EXPECT_EQ(b.match(Side::Buy, 10001, 30, this->mr), 0u);
    ASSERT_EQ(this->mr.count, 1u);
    EXPECT_EQ(this->mr.fills[0].resting_id, 1u);   // still first in the queue
    EXPECT_EQ(this->mr.fills[0].qty, 30u);
}

TYPED_TEST(ReduceReplace, ReduceToZeroOrBeyondRemoves) {
    auto& b = *this->book;
    ASSERT_TRUE(b.add_order(1, Side::Buy, 9990, 40));
    ASSERT_TRUE(b.add_order(2, Side::Buy, 9995, 10));
    EXPECT_TRUE(b.reduce_order(1, 40));       // exact
    EXPECT_FALSE(b.cancel_order(1));          // gone
    EXPECT_TRUE(b.reduce_order(2, 500));      // more than resting
    EXPECT_FALSE(b.best_bid().has_value());   // book empty, best bid updated
}

TYPED_TEST(ReduceReplace, ReduceRejectsBadInput) {
    auto& b = *this->book;
    ASSERT_TRUE(b.add_order(1, Side::Buy, 9990, 40));
    EXPECT_FALSE(b.reduce_order(99, 1));         // unknown id
    EXPECT_FALSE(b.reduce_order(1, 0));          // zero
    EXPECT_EQ(b.qty_at(Side::Buy, 9990), 40u);   // untouched
}

TYPED_TEST(ReduceReplace, ReplaceLosesPriority) {
    auto& b = *this->book;
    ASSERT_TRUE(b.add_order(3, Side::Buy, 9990, 10));
    ASSERT_TRUE(b.add_order(4, Side::Buy, 9990, 20));
    ASSERT_TRUE(b.replace_order(3, 5, 9990, 10));   // same price, new id
    EXPECT_EQ(b.match(Side::Sell, 9990, 20, this->mr), 0u);
    EXPECT_EQ(this->mr.fills[0].resting_id, 4u);   // 4 now ahead of the replaced order
    EXPECT_EQ(b.qty_at(Side::Buy, 9990), 10u);
}

TYPED_TEST(ReduceReplace, ReplaceMovesPriceAndRejectsLeaveOldIntact) {
    auto& b = *this->book;
    ASSERT_TRUE(b.add_order(5, Side::Buy, 9990, 10));
    ASSERT_TRUE(b.add_order(7, Side::Buy, 9980, 1));
    EXPECT_FALSE(b.replace_order(5, 6, 5, 10));       // price out of band
    EXPECT_FALSE(b.replace_order(5, 6, 9995, 0));     // zero qty
    EXPECT_FALSE(b.replace_order(5, 7, 9995, 10));    // new id already live
    EXPECT_FALSE(b.replace_order(42, 43, 9995, 1));   // unknown old id
    EXPECT_EQ(b.qty_at(Side::Buy, 9990), 10u);        // old order untouched
    ASSERT_TRUE(b.replace_order(5, 5, 9995, 15));     // same id, new price and size
    EXPECT_EQ(*b.best_bid(), 9995);
    EXPECT_EQ(b.best_bid_qty(), 15u);
    EXPECT_EQ(b.qty_at(Side::Buy, 9990), 0u);
}

}   // namespace
