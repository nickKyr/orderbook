// types.hpp
//
// Core value types shared by every other header. Prices are integers
// (ticks), never floating point -- floating point equality/rounding is a
// real bug source when comparing prices, and integer arithmetic is faster.
// An exchange's tick size defines the conversion, e.g.
//   price_ticks = round(price_dollars / tick_size)

#pragma once
#include <cstdint>

using OrderId = uint64_t;
using Price   = int64_t;
using Qty     = uint32_t;
// Sum of many Qty values (a price level's total, a top-of-book size). Wider
// than Qty so that e.g. two orders of 3e9 at one level don't wrap past 2^32.
using QtyTotal = uint64_t;

enum class Side : uint8_t { Buy, Sell };

struct Order {
    OrderId id;
    Price   price;
    Qty     qty;
    Side    side;
};
