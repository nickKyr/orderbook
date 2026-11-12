// occupancy_bitset.hpp
//
// Tracks which price levels are occupied and finds the nearest occupied
// level in either direction using hardware bit-scan instructions
// (std::countr_zero / std::countl_zero), instead of a per-level scan.
//
// Cost model: each 64-bit word summarizes 64 price levels. A search costs
// one branch + one bit-scan per word touched. The book calls find_next /
// find_prev starting at the level that just emptied, so the search almost
// always resolves inside the first word: the common case is one masked
// bit-scan, independent of the band width.

#pragma once
#include <vector>
#include <optional>
#include <cstdint>
#include <cstddef>
#include <bit>

class OccupancyBitset {
    std::vector<uint64_t> words_;
    size_t n_levels_;

public:
    explicit OccupancyBitset(size_t n_levels) : words_((n_levels + 63) / 64, 0), n_levels_(n_levels) {}

    void set(size_t idx) { words_[idx >> 6] |= (uint64_t{1} << (idx & 63)); }
    void clear(size_t idx) { words_[idx >> 6] &= ~(uint64_t{1} << (idx & 63)); }
    bool test(size_t idx) const { return (words_[idx >> 6] >> (idx & 63)) & 1; }

    // Lowest occupied level >= idx (asks: the next best level after idx empties).
    std::optional<size_t> find_next(size_t idx) const {
        if (idx >= n_levels_) return std::nullopt;
        size_t w = idx >> 6;
        // First word: mask off the bits below idx.
        uint64_t m = words_[w] & (~uint64_t{0} << (idx & 63));
        while (true) {
            if (m) return w * 64 + static_cast<size_t>(std::countr_zero(m));
            if (++w == words_.size()) return std::nullopt;
            m = words_[w];
        }
    }

    // Highest occupied level <= idx (bids: the next best level after idx empties).
    std::optional<size_t> find_prev(size_t idx) const {
        if (idx >= n_levels_) idx = n_levels_ - 1;
        size_t w = idx >> 6;
        // First word: mask off the bits above idx.
        uint64_t m = words_[w] & (~uint64_t{0} >> (63 - (idx & 63)));
        while (true) {
            if (m) return w * 64 + 63 - static_cast<size_t>(std::countl_zero(m));
            if (w-- == 0) return std::nullopt;
            m = words_[w];
        }
    }

    // Whole-band searches, kept for tests and for callers without a hint.
    std::optional<size_t> find_first() const { return find_next(0); }
    std::optional<size_t> find_last() const { return n_levels_ ? find_prev(n_levels_ - 1) : std::nullopt; }
};
