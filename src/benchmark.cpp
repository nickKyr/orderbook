// benchmark.cpp
//
// Microbenchmark harness: RDTSC-timed add_order/cancel_order/match, run
// across all three OrderId lookup policies (see lookup_policies.hpp) at
// increasing book sizes, to answer directly: "how much faster/slower is
// unordered_map vs a linked list vs direct array indexing for order
// lookup, as the book grows?"
//
// Expectation before running: HashMapLookup and DirectArrayLookup should
// stay roughly flat as N grows (O(1) per operation); LinkedListLookup
// should grow roughly linearly with N (O(n) per operation), because both
// add_order's duplicate-id check and cancel_order's lookup are a full
// list scan for that policy.
//
// See README.md for how to run this and how to read the output.

#include "types.hpp"
#include "lookup_policies.hpp"
#include "order_book.hpp"
#include "rdtsc.hpp"

#include <vector>
#include <algorithm>
#include <random>
#include <iostream>
#include <iomanip>
#include <string>

struct Stats {
    double min_ns, median_ns, p99_ns, mean_ns;
};

Stats compute_stats(std::vector<uint64_t> cycles, double cycles_per_ns) {
    std::sort(cycles.begin(), cycles.end());
    size_t n = cycles.size();
    double sum = 0;
    for (auto c : cycles) sum += c;
    return Stats{
        cycles.front() / cycles_per_ns,
        cycles[n / 2] / cycles_per_ns,
        cycles[static_cast<size_t>(n * 0.99)] / cycles_per_ns,
        (sum / n) / cycles_per_ns
    };
}

void print_row(const char* op, const char* policy, size_t n, const Stats& s) {
    std::cout << std::left  << std::setw(10) << op
              << std::setw(42) << policy
              << std::right << std::setw(8)  << n
              << "   min="    << std::setw(7) << std::fixed << std::setprecision(1) << s.min_ns
              << "  median="  << std::setw(7) << s.median_ns
              << "  p99="     << std::setw(8) << s.p99_ns
              << "  mean="    << std::setw(7) << s.mean_ns << " ns\n";
}

// Runs add_order and cancel_order benchmarks for one lookup policy at one
// book size N. Returns nothing -- prints directly, matching the style of
// a quick interview-style benchmark rather than a full harness with
// structured output.
template <class LookupPolicy>
void run_for_size(const char* policy_name, size_t n, double cycles_per_ns) {
    constexpr size_t MAX_ORDERS = 1 << 17;   // must exceed largest N + extra ops below
    using Book = OrderBook<LookupPolicy, MAX_ORDERS>;

    Book book(/*base_price=*/1, /*tick_size=*/1, /*num_levels=*/static_cast<int>(n) + 600);

    // Pre-populate with n resting orders, ids 1..n, spread across distinct
    // price levels so none of them match each other. Untimed -- this is
    // setup, not part of the measurement.
    for (size_t i = 1; i <= n; ++i)
        book.add_order(static_cast<OrderId>(i), Side::Buy, static_cast<Price>(i), 10);

    // --- Benchmark: add_order on a book that already holds n orders ---
    // For LinkedListLookup, add_order's duplicate-id check scans the
    // existing n-entry list -- this should show the O(n) cost even though
    // we are only ever inserting (never scanning on purpose).
    constexpr size_t ADD_SAMPLES = 300;
    std::vector<uint64_t> add_cycles;
    add_cycles.reserve(ADD_SAMPLES);
    for (size_t i = 0; i < ADD_SAMPLES; ++i) {
        OrderId new_id = static_cast<OrderId>(n + 1 + i);
        uint64_t t0 = rdtsc();
        book.add_order(new_id, Side::Sell, static_cast<Price>(n + 1 + i), 10);
        uint64_t t1 = rdtsc();
        add_cycles.push_back(t1 - t0);
    }
    print_row("add", policy_name, n, compute_stats(std::move(add_cycles), cycles_per_ns));

    // --- Benchmark: cancel_order across the original n resting orders,
    // visited in shuffled (non-sequential) order to avoid rewarding any
    // policy with a favorable access pattern. ---
    size_t cancel_count = std::min<size_t>(n, 500);
    std::vector<OrderId> ids(n);
    for (size_t i = 0; i < n; ++i) ids[i] = static_cast<OrderId>(i + 1);
    std::mt19937 rng(42);
    std::shuffle(ids.begin(), ids.end(), rng);

    std::vector<uint64_t> cancel_cycles;
    cancel_cycles.reserve(cancel_count);
    for (size_t i = 0; i < cancel_count; ++i) {
        uint64_t t0 = rdtsc();
        book.cancel_order(ids[i]);
        uint64_t t1 = rdtsc();
        cancel_cycles.push_back(t1 - t0);
    }
    print_row("cancel", policy_name, n, compute_stats(std::move(cancel_cycles), cycles_per_ns));
}

// match() benchmark: independent of lookup policy for the walk itself,
// but erasing a fully-filled resting order still calls lookup_.erase(),
// so it's included per-policy too for completeness.
template <class LookupPolicy>
void run_match_benchmark(const char* policy_name, double cycles_per_ns) {
    constexpr size_t MAX_ORDERS = 1 << 17;
    constexpr size_t LEVELS = 2000;
    using Book = OrderBook<LookupPolicy, MAX_ORDERS>;

    Book book(/*base_price=*/1, /*tick_size=*/1, /*num_levels=*/LEVELS);
    for (size_t i = 0; i < LEVELS; ++i)
        book.add_order(static_cast<OrderId>(i + 1), Side::Sell, static_cast<Price>(i + 1), 10);

    typename Book::MatchResult mr;
    constexpr size_t SAMPLES = 200;
    std::vector<uint64_t> cycles;
    cycles.reserve(SAMPLES);

    // Each call walks and fully consumes exactly one price level (qty=10
    // matches the resting qty exactly), so per-call cost isolates "walk
    // one level, fully fill one order, erase it from the lookup policy."
    for (size_t i = 0; i < SAMPLES && i < LEVELS; ++i) {
        uint64_t t0 = rdtsc();
        book.match(Side::Buy, static_cast<Price>(i + 1), 10, mr);
        uint64_t t1 = rdtsc();
        cycles.push_back(t1 - t0);
    }
    print_row("match", policy_name, SAMPLES, compute_stats(std::move(cycles), cycles_per_ns));
}

int main() {
    std::cout << "Calibrating TSC...\n";
    double cycles_per_ns = calibrate_cycles_per_ns(100);
    std::cout << "cycles_per_ns = " << cycles_per_ns << "\n\n";

    std::cout << std::left << std::setw(10) << "op"
              << std::setw(42) << "policy"
              << std::right << std::setw(8) << "book_n" << "\n";
    std::cout << std::string(100, '-') << "\n";

    for (size_t n : {size_t{100}, size_t{1000}, size_t{5000}, size_t{20000}, size_t{50000}}) {
        run_for_size<HashMapLookup>   (HashMapLookup::name(),    n, cycles_per_ns);
        run_for_size<DirectArrayLookup>(DirectArrayLookup::name(), n, cycles_per_ns);
        run_for_size<LinkedListLookup> (LinkedListLookup::name(), n, cycles_per_ns);
        std::cout << "\n";
    }

    std::cout << "--- match() (per fully-filled level walked) ---\n";
    run_match_benchmark<HashMapLookup>(HashMapLookup::name(), cycles_per_ns);
    run_match_benchmark<DirectArrayLookup>(DirectArrayLookup::name(), cycles_per_ns);
    run_match_benchmark<LinkedListLookup>(LinkedListLookup::name(), cycles_per_ns);

    return 0;
}
