// benchmark_lookup.cpp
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
//
// Usage:  ./benchmark [--csv results.csv]
//   --csv  also writes one row per (op, policy, book_n) with min, median,
//          p99, p99.9, max, mean and batched mean, for docs/plot_lookup.py.
//
// Coarse clocks: on Apple Silicon the fallback clock ticks every 41.67 ns
// (24 MHz), so a single add/cancel usually reads as 0 or 1 tick and the
// per-op median is a tick count, not a latency. The harness therefore
// (1) measures and prints the clock resolution, and (2) also times batches
// of BATCH operations and reports batch_mean = elapsed / BATCH, which stays
// accurate when one operation is shorter than a tick.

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
#include <fstream>
#include <cstring>
#include <cmath>

struct Stats {
    double min_ns, median_ns, p99_ns, mean_ns;
    double p999_ns = 0, max_ns = 0;
    size_t samples = 0;
};

Stats compute_stats(std::vector<uint64_t> cycles, double cycles_per_ns) {
    std::ranges::sort(cycles);
    size_t n = cycles.size();
    double sum = 0;
    for (auto c : cycles) sum += c;
    Stats s{cycles.front() / cycles_per_ns, cycles[n / 2] / cycles_per_ns,
            cycles[static_cast<size_t>(n * 0.99)] / cycles_per_ns, (sum / n) / cycles_per_ns};
    s.p999_ns = cycles[std::min(n - 1, static_cast<size_t>(n * 0.999))] / cycles_per_ns;
    s.max_ns = cycles.back() / cycles_per_ns;
    s.samples = n;
    return s;
}

// ---- CSV export (optional, --csv <path>) ----------------------------------
std::ofstream g_csv;   // NOLINT(bugprone-throwing-static-initialization)
bool g_emit = true;    // false during the warm-up pass

void csv_row(const char* op, const char* policy, size_t n, const Stats& s, double batch_mean_ns) {
    if (!g_emit || !g_csv.is_open()) return;
    const std::string name(policy,
                           std::strcspn(policy, "("));   // "unordered_map (chaining...)" -> "unordered_map "
    g_csv << op << ',' << name.substr(0, name.find_last_not_of(' ') + 1) << ',' << n << ',' << s.samples
          << ',' << s.min_ns << ',' << s.median_ns << ',' << s.p99_ns << ',' << s.p999_ns << ',' << s.max_ns
          << ',' << s.mean_ns << ',' << batch_mean_ns << '\n';
}

// What the clock can resolve. `floor` = smallest non-zero difference between
// two back-to-back reads (resolution or read overhead, whichever is larger).
// `quantized` = every difference is a whole multiple of the floor, i.e. the
// clock ticks coarsely (Apple Silicon: 41.67 ns) rather than per cycle (x86 TSC).
struct ClockInfo {
    double floor_ns;
    bool quantized;
};
ClockInfo measure_clock(double cycles_per_ns) {
    std::vector<uint64_t> d;
    d.reserve(100000);
    for (int i = 0; i < 100000; ++i) {
        uint64_t a = rdtsc(), b = rdtsc();
        while (b == a) b = rdtsc();
        d.push_back(b - a);
    }
    const uint64_t f = *std::ranges::min_element(d);
    // A coarse clock reported in whole ns reads 41 or 42 for one 41.67 ns tick,
    // so estimate the tick as the mean of the one-tick readings, then check
    // that every reading is a whole number of ticks (to within rounding).
    double sum = 0;
    size_t cnt = 0;
    for (uint64_t x : d)
        if (x <= f + 1) {
            sum += static_cast<double>(x);
            ++cnt;
        }
    const double tick = sum / static_cast<double>(cnt);
    size_t on_grid = 0;
    for (uint64_t x : d) {
        const double k = std::round(static_cast<double>(x) / tick);
        on_grid += std::abs(static_cast<double>(x) - k * tick) <= 1.5;
    }
    return {tick / cycles_per_ns, f >= 8 && on_grid > d.size() * 99 / 100};
}

// Times `count` calls of op(i) in chunks of BATCH and returns the mean ns per op.
// This is a THROUGHPUT figure: consecutive ops overlap in the out-of-order
// core, so it reads lower than single-op latency. Per-op samples, on the other
// hand, include the timer's own floor. The true latency lies between the two.
constexpr size_t BATCH = 50;
template <class Op>
double batched_mean_ns(size_t count, double cycles_per_ns, Op op) {
    uint64_t total = 0;
    size_t done = 0;
    while (done < count) {
        size_t k = std::min(BATCH, count - done);
        uint64_t t0 = rdtsc();
        for (size_t j = 0; j < k; ++j) op(done + j);
        total += rdtsc() - t0;
        done += k;
    }
    return count ? (total / cycles_per_ns) / count : 0.0;
}

void print_row(const char* op, const char* policy, size_t n, const Stats& s) {
    if (!g_emit) return;
    std::cout << std::left << std::setw(10) << op << std::setw(42) << policy << std::right << std::setw(8)
              << n << "   min=" << std::setw(7) << std::fixed << std::setprecision(1) << s.min_ns
              << "  median=" << std::setw(7) << s.median_ns << "  p99=" << std::setw(8) << s.p99_ns
              << "  mean=" << std::setw(7) << s.mean_ns << " ns\n";
}

// Runs add_order and cancel_order benchmarks for one lookup policy at one
// book size N. Prints one row per operation and, with --csv, writes the
// same data to a file.
template <class LookupPolicy>
void run_for_size(const char* policy_name, size_t n, double cycles_per_ns) {
    constexpr size_t MAX_ORDERS = 1 << 17;   // must exceed largest N + extra ops below
    using Book = OrderBook<LookupPolicy, MAX_ORDERS>;

    Book book(/*base_price=*/1, /*tick_size=*/1, /*num_levels=*/n + 600);

    // Pre-populate with n resting orders, ids 1..n, spread across distinct
    // price levels so none of them match each other. Untimed -- this is
    // setup, not part of the measurement.
    for (size_t i = 1; i <= n; ++i)
        (void)book.add_order(static_cast<OrderId>(i), Side::Buy, static_cast<Price>(i), 10);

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
        (void)book.add_order(new_id, Side::Sell, static_cast<Price>(n + 1 + i), 10);
        uint64_t t1 = rdtsc();
        add_cycles.push_back(t1 - t0);
    }
    Stats add_stats = compute_stats(std::move(add_cycles), cycles_per_ns);
    print_row("add", policy_name, n, add_stats);

    // --- Benchmark: cancel_order across the original n resting orders,
    // visited in shuffled (non-sequential) order to avoid rewarding any
    // policy with a favorable access pattern. ---
    size_t cancel_count = std::min<size_t>(n, 500);
    std::vector<OrderId> ids(n);
    for (size_t i = 0; i < n; ++i) ids[i] = static_cast<OrderId>(i + 1);
    std::mt19937 rng(42);   // NOLINT(bugprone-random-generator-seed)
    std::shuffle(ids.begin(), ids.end(), rng);

    std::vector<uint64_t> cancel_cycles;
    cancel_cycles.reserve(cancel_count);
    for (size_t i = 0; i < cancel_count; ++i) {
        uint64_t t0 = rdtsc();
        (void)book.cancel_order(ids[i]);
        uint64_t t1 = rdtsc();
        cancel_cycles.push_back(t1 - t0);
    }
    Stats cancel_stats = compute_stats(std::move(cancel_cycles), cycles_per_ns);
    print_row("cancel", policy_name, n, cancel_stats);

    // --- Batched pass on an identical fresh book: same ops, timed BATCH at a
    // time, so the mean per op survives a clock coarser than one operation. ---
    Book bbook(/*base_price=*/1, /*tick_size=*/1, /*num_levels=*/n + 600);
    for (size_t i = 1; i <= n; ++i)
        (void)bbook.add_order(static_cast<OrderId>(i), Side::Buy, static_cast<Price>(i), 10);
    double add_batch = batched_mean_ns(ADD_SAMPLES, cycles_per_ns, [&](size_t i) {
        (void)bbook.add_order(static_cast<OrderId>(n + 1 + i), Side::Sell, static_cast<Price>(n + 1 + i), 10);
    });
    double cancel_batch =
        batched_mean_ns(cancel_count, cycles_per_ns, [&](size_t i) { (void)bbook.cancel_order(ids[i]); });
    if (g_emit)
        std::cout << std::left << std::setw(10) << "" << std::setw(42) << "  batched mean (per op)"
                  << std::right << std::setw(8) << n << "   add=" << std::setw(8) << add_batch
                  << "  cancel=" << std::setw(8) << cancel_batch << " ns\n";
    csv_row("add", policy_name, n, add_stats, add_batch);
    csv_row("cancel", policy_name, n, cancel_stats, cancel_batch);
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
        (void)book.add_order(static_cast<OrderId>(i + 1), Side::Sell, static_cast<Price>(i + 1), 10);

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
    Stats st = compute_stats(std::move(cycles), cycles_per_ns);
    print_row("match", policy_name, SAMPLES, st);
    csv_row("match", policy_name, SAMPLES, st, st.mean_ns);
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--csv") == 0 && i + 1 < argc) {
            g_csv.open(argv[++i]);
            g_csv << "op,policy,book_n,samples,min,median,p99,p999,max,mean,batch_mean\n";
        }
    }

    std::cout << "Calibrating TSC...\n";
    double cycles_per_ns = calibrate_cycles_per_ns(100);
    std::cout << "cycles_per_ns = " << cycles_per_ns << "\n";
    const ClockInfo clk = measure_clock(cycles_per_ns);
    if (clk.quantized)
        std::cout << "clock resolution = " << clk.floor_ns
                  << " ns per tick (coarse: single-op values are"
                     " tick counts; compare means and batched means)\n\n";
    else
        std::cout << "timer floor = " << clk.floor_ns
                  << " ns (read overhead included in every per-op sample;"
                     " batched means amortize it)\n\n";

    // Warm-up pass, discarded: the first book built in a process pays for
    // cold allocator pages and caches, which made the smallest book look slowest.
    g_emit = false;
    run_for_size<HashMapLookup>(HashMapLookup::name(), 1000, cycles_per_ns);
    run_for_size<DirectArrayLookup>(DirectArrayLookup::name(), 1000, cycles_per_ns);
    g_emit = true;

    std::cout << std::left << std::setw(10) << "op" << std::setw(42) << "policy" << std::right << std::setw(8)
              << "book_n" << "\n";
    std::cout << std::string(100, '-') << "\n";

    for (size_t n : {size_t{100}, size_t{1000}, size_t{5000}, size_t{20000}, size_t{50000}}) {
        run_for_size<HashMapLookup>(HashMapLookup::name(), n, cycles_per_ns);
        run_for_size<DirectArrayLookup>(DirectArrayLookup::name(), n, cycles_per_ns);
        run_for_size<LinkedListLookup>(LinkedListLookup::name(), n, cycles_per_ns);
        std::cout << "\n";
    }

    std::cout << "--- match() (per fully-filled level walked) ---\n";
    run_match_benchmark<HashMapLookup>(HashMapLookup::name(), cycles_per_ns);
    run_match_benchmark<DirectArrayLookup>(DirectArrayLookup::name(), cycles_per_ns);
    run_match_benchmark<LinkedListLookup>(LinkedListLookup::name(), cycles_per_ns);

    if (g_csv.is_open()) std::cout << "\nCSV written (see docs/plot_lookup.py)\n";
    return 0;
}
