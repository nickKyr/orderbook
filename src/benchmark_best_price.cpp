// benchmark_best_price.cpp
//
// Measures the cost of reading the top of book -- what the engine does after
// every event (make_top_of_book: best_bid, best_ask, best_bid_qty,
// best_ask_qty) -- as a function of the price band's width, with the best
// prices in the middle of the band, as in a real book.
//
// Uses only the book's public API, so the same file builds against an older
// version of the headers to compare before/after a change:
//   c++ -std=c++20 -O2 -I<old>/src src/benchmark_best_price.cpp -o /tmp/before
//
// Usage: benchmark_best_price <label> [csv_path]
// Each measurement times 1,000,000 calls with steady_clock and divides, so it
// stays accurate on coarse clocks (Apple Silicon: 41.67 ns per tick).

#include "lookup_policies.hpp"
#include "order_book.hpp"
#include "top_of_book.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <vector>

namespace {

// Stops the compiler from deleting or hoisting the measured call.
template <class T>
void keep(const T& value) {
    asm volatile("" : : "r,m"(value) : "memory");
}

double ns_per_snapshot(const OrderBook<HashMapLookup, 1 << 16>& book) {
    constexpr int kCalls = 1'000'000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kCalls; ++i) {
        asm volatile("" ::: "memory");   // the book "may have changed": no hoisting
        keep(make_top_of_book(book));
    }
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / kCalls;
}

}   // namespace

int main(int argc, char** argv) {
    const char* label = argc > 1 ? argv[1] : "current";
    std::ofstream csv;
    if (argc > 2) {
        csv.open(argv[2], std::ios::app);
        if (csv.tellp() == 0) csv << "variant,band_levels,median_ns,min_ns\n";
    }
    std::printf("%-8s %12s %12s %12s\n", "variant", "band_levels", "median_ns", "min_ns");

    for (size_t width : {1024u, 4096u, 16384u, 65536u, 262144u, 1048576u}) {
        auto book = std::make_unique<OrderBook<HashMapLookup, 1 << 16>>(0, 1, width);
        // 200 bid and 200 ask levels around the middle of the band.
        const Price mid = static_cast<Price>(width / 2);
        OrderId id = 1;
        for (Price off = 0; off < 200; ++off) {
            (void)book->add_order(id++, Side::Buy, mid - 1 - off, 10);
            (void)book->add_order(id++, Side::Sell, mid + off, 10);
        }
        std::vector<double> runs;
        runs.reserve(15);
        for (int r = 0; r < 15; ++r) runs.push_back(ns_per_snapshot(*book));
        std::ranges::sort(runs);
        std::printf("%-8s %12zu %12.2f %12.2f\n", label, width, runs[runs.size() / 2], runs.front());
        if (csv) csv << label << ',' << width << ',' << runs[runs.size() / 2] << ',' << runs.front() << '\n';
    }
}
