// lookup_policies.hpp
//
// Three interchangeable strategies for mapping OrderId -> pool slot index.
// OrderBook is templated on one of these (see order_book.hpp) so the same
// book logic can be benchmarked against each lookup strategy directly --
// this is what answers "why not a linked list instead of unordered_map":
// a linked list is O(n) per lookup here, strictly worse, and the
// benchmark (src/benchmark_lookup.cpp) demonstrates exactly how much worse as
// the book grows. DirectArrayLookup is included as the genuinely faster
// alternative when order IDs are sequential, which is the realistic case
// in a system that assigns its own order IDs.

#pragma once
#include "types.hpp"
#include <vector>
#include <unordered_map>
#include <optional>
#include <bit>
#include <cstdint>
#include <concepts>
#include <cstddef>

// ---------------------------------------------------------------------------
// The interface every lookup policy must provide. OrderBook is constrained
// on this concept, so a policy with a missing or mistyped member fails with
// "constraints not satisfied" naming the failing requirement, instead of an
// error deep inside the book's template code.
// ---------------------------------------------------------------------------
template <class P>
concept OrderIdLookup =
    std::constructible_from<P, std::size_t> && requires(P p, const P cp, OrderId id, uint32_t slot) {
        { cp.contains(id) } -> std::same_as<bool>;
        { cp.find(id) } -> std::same_as<std::optional<uint32_t>>;
        { p.insert(id, slot) } -> std::same_as<bool>;
        { p.take(id) } -> std::same_as<std::optional<uint32_t>>;
        p.erase(id);
        { P::name() } -> std::convertible_to<const char*>;
    };

// ---------------------------------------------------------------------------
// 1. Hash map (chaining) -- the "reasonable default" from the standard
//    library. O(1) average, but std::unordered_map chains through
//    separately heap-allocated nodes: a pointer-chase per lookup, same
//    cache-locality problem std::map has for price levels.
// ---------------------------------------------------------------------------
class HashMapLookup {
    std::unordered_map<OrderId, uint32_t> map_;

public:
    explicit HashMapLookup(size_t capacity_hint = 0) {
        if (capacity_hint) map_.reserve(capacity_hint);
    }

    bool contains(OrderId id) const { return map_.find(id) != map_.end(); }

    std::optional<uint32_t> find(OrderId id) const {
        auto it = map_.find(id);
        return it == map_.end() ? std::nullopt : std::optional<uint32_t>(it->second);
    }

    // One hash probe: inserts only if absent, reports a duplicate via false.
    bool insert(OrderId id, uint32_t slot) { return map_.try_emplace(id, slot).second; }

    // find + erase in one probe.
    std::optional<uint32_t> take(OrderId id) {
        auto it = map_.find(id);
        if (it == map_.end()) return std::nullopt;
        const uint32_t slot = it->second;
        map_.erase(it);   // erase by iterator: no second hash
        return slot;
    }

    void erase(OrderId id) { map_.erase(id); }

    static constexpr const char* name() { return "unordered_map (chaining hash map)"; }
};

// ---------------------------------------------------------------------------
// 2. Linked list -- included specifically to demonstrate why it's the
//    WRONG choice for arbitrary-key lookup. O(n) per find/erase: every
//    call walks the list from the head until it matches (or exhausts it).
//    This is unrelated to the index-linked list used for FIFO ordering
//    WITHIN a price level in order_book.hpp -- that solves a different
//    problem (ordered traversal within a known bucket), where O(1)
//    insert/remove-at-known-position is exactly what's needed and lookup
//    by arbitrary key is never required.
// ---------------------------------------------------------------------------
class LinkedListLookup {
    struct Node {
        OrderId id;
        uint32_t slot;
        uint32_t next;
    };
    std::vector<Node> nodes_;
    uint32_t head_ = UINT32_MAX;
    uint32_t free_head_ = UINT32_MAX;

public:
    explicit LinkedListLookup(size_t capacity_hint = 0) {
        if (capacity_hint) nodes_.reserve(capacity_hint);
    }

    std::optional<uint32_t> find(OrderId id) const {   // O(n) -- the whole point of this class
        uint32_t cur = head_;
        while (cur != UINT32_MAX) {
            if (nodes_[cur].id == id) return nodes_[cur].slot;
            cur = nodes_[cur].next;
        }
        return std::nullopt;
    }

    bool contains(OrderId id) const { return find(id).has_value(); }

    bool insert(OrderId id, uint32_t slot) {
        if (contains(id)) return false;   // O(n), like everything here
        uint32_t idx;
        if (free_head_ != UINT32_MAX) {
            idx = free_head_;
            free_head_ = nodes_[idx].next;
        } else {
            idx = static_cast<uint32_t>(nodes_.size());
            nodes_.push_back({});
        }
        nodes_[idx] = Node{id, slot, head_};
        head_ = idx;
        return true;
    }

    // find + unlink in one walk.
    std::optional<uint32_t> take(OrderId id) {
        uint32_t* prev_next = &head_;
        uint32_t cur = head_;
        while (cur != UINT32_MAX) {
            if (nodes_[cur].id == id) {
                *prev_next = nodes_[cur].next;
                nodes_[cur].next = free_head_;
                free_head_ = cur;
                return nodes_[cur].slot;
            }
            prev_next = &nodes_[cur].next;
            cur = nodes_[cur].next;
        }
        return std::nullopt;
    }

    void erase(OrderId id) { (void)take(id); }

    static constexpr const char* name() { return "linked list (O(n) lookup -- for comparison only)"; }
};

// ---------------------------------------------------------------------------
// 3. Direct array indexing -- the actually-faster alternative to a hash
//    map, available whenever OrderId is assigned sequentially by the
//    system itself (the common case: an OMS or gateway hands out
//    monotonic IDs). No hashing, no probing, no chaining -- one array
//    index. This is what "linked list instead of hash map" should have
//    been proposed as: not a linked list, but a direct-mapped array.
// ---------------------------------------------------------------------------
class DirectArrayLookup {
    // Fixed-size, ring-mapped table: entry (id & mask_) holds {id, slot}.
    // Storing the full id lets find() tell "my order" from "an older order
    // that maps to the same entry", so the table never needs to grow: it works
    // for a whole day of monotonically increasing IDs.
    //
    // Constraint: the span of LIVE ids must stay below table_size(). An insert
    // whose entry is still held by a resting older order is rejected (returns
    // false) instead of overwriting it.
    struct Entry {
        OrderId key;
        uint32_t slot;
    };
    static constexpr OrderId kEmpty = UINT64_MAX;   // reserved; never a valid id here
    std::vector<Entry> table_;
    size_t mask_;

public:
    // 8x headroom over the max number of live orders for the live-id span.
    static constexpr size_t table_size_for(size_t capacity_hint) {
        return std::bit_ceil(capacity_hint < 8 ? size_t{64} : capacity_hint * 8);
    }

    explicit DirectArrayLookup(size_t capacity_hint = 1024)
        : table_(table_size_for(capacity_hint), Entry{kEmpty, UINT32_MAX}), mask_(table_.size() - 1) {}

    bool contains(OrderId id) const { return id != kEmpty && table_[id & mask_].key == id; }

    std::optional<uint32_t> find(OrderId id) const {
        const Entry& e = table_[id & mask_];
        if (id == kEmpty || e.key != id) return std::nullopt;
        return e.slot;
    }

    // false = entry held by another live order (live-id span too wide) or
    // reserved id; the caller must reject the order. Never allocates.
    bool insert(OrderId id, uint32_t slot) {
        Entry& e = table_[id & mask_];
        if (id == kEmpty || e.key != kEmpty) return false;
        e = Entry{id, slot};
        return true;
    }

    std::optional<uint32_t> take(OrderId id) {
        Entry& e = table_[id & mask_];
        if (id == kEmpty || e.key != id) return std::nullopt;
        e.key = kEmpty;
        return e.slot;
    }

    void erase(OrderId id) { (void)take(id); }

    size_t table_size() const { return table_.size(); }

    static constexpr const char* name() { return "direct array (sequential IDs, no hashing)"; }
};

// check each policy
static_assert(OrderIdLookup<HashMapLookup>);
static_assert(OrderIdLookup<LinkedListLookup>);
static_assert(OrderIdLookup<DirectArrayLookup>);
