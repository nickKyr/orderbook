// occupancy_bitset.hpp
//
// Tracks which price levels are occupied and finds the best (highest for
// bids, lowest for asks) occupied level using hardware bit-scan
// instructions (ctz/clz), instead of a per-level scan.
//
// Cost model: each 64-bit word summarizes 64 price levels. Finding the
// best occupied level costs one branch + one bit-scan instruction per
// word touched -- O(words), not O(levels). Since activity clusters near
// the top of book, in practice this resolves in one or two words almost
// always.

#pragma once
#include <vector>
#include <optional>
#include <cstdint>
#include <cstddef>
#include <bit>

class OccupancyBitset {
    std::vector<uint64_t> words_;
public:
    explicit OccupancyBitset(size_t n_levels)
        : words_((n_levels + 63) / 64, 0) {}

    void set(size_t idx)   { words_[idx >> 6] |=  (uint64_t{1} << (idx & 63)); }
    void clear(size_t idx) { words_[idx >> 6] &= ~(uint64_t{1} << (idx & 63)); }

    // Lowest set bit overall -- best ask (lowest occupied price).
    std::optional<size_t> find_first() const {
        for (size_t w = 0; w < words_.size(); ++w)
            if (words_[w])
                return w * 64 + static_cast<size_t>(std::countr_zero(words_[w]));
        return std::nullopt;
    }
    // Highest set bit overall -- best bid (highest occupied price).
    std::optional<size_t> find_last() const {
        for (size_t w = words_.size(); w-- > 0; )
            if (words_[w])
                return w * 64 + 63 - static_cast<size_t>(std::countl_zero(words_[w]));
        return std::nullopt;
    }
};
