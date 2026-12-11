# Low-Latency Order Book
[![pipeline status](https://gitlab.com/NikolausK/orderbook/badges/main/pipeline.svg)](https://gitlab.com/NikolausK/orderbook/-/pipelines)
[![coverage](https://gitlab.com/NikolausK/orderbook/badges/main/coverage.svg)](https://gitlab.com/NikolausK/orderbook/-/pipelines)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)

A limit order book in C++20 (a proof of concept for latency-sensitive trading):
no memory allocation on the order path, contiguous data structures
instead of node-based containers, and a single thread owning the book so it
needs no locks. It keeps orders in price-time priority, matches incoming orders
against the opposite side, and publishes the top of book to other threads.
Each design choice is measured rather than assumed: the repo includes benchmarks
comparing alternative data structures, and the numbers below come from them.

**What's inside**

- **Order book:** orders in a preallocated pool, linked per price level by
  32-bit indices; price levels in a flat array indexed by price.
- **O(1) best bid/ask:** the best level of each side is cached and updated on
  change, backed by an occupancy bitset with hardware bit-scan search.
- **Allocation-free matching:** fills go into a fixed buffer owned by the caller.
- **Pluggable order-id lookup:** hash map, direct-indexed array and linked list
  behind one interface (a C++20 concept), benchmarked against each other.
- **Three-thread pipeline:** feed handler → matching engine over a lock-free
  single-producer/single-consumer ring buffer; a strategy thread reads a
  cache-line-sized top-of-book snapshot.
- **Verified:** 71 GoogleTest tests, including a randomized comparison against a
  reference book and a contract test for every lookup policy; AddressSanitizer,
  UndefinedBehaviorSanitizer and ThreadSanitizer builds; clang-tidy with warnings
  as errors; line coverage; GitLab CI and pre-commit hooks.

**Results** (Apple M2; details below)

- **Top-of-book read:** 12.3 µs → 1.6 ns at a million price levels, after caching
  the best level; now independent of the band width ([figure](#top-of-book-read-cached-best-price)).
- **Order-id lookup:** a linked list costs ~100 µs per cancel at 50,000 resting
  orders; a hash map or direct array, tens of nanoseconds ([figures](#order-id-lookup-add-and-cancel-vs-book-size)).

## Contents

```
src/
  types.hpp                Core value types: OrderId, Price, Qty, Side, Order
  occupancy_bitset.hpp     Occupied-level bitset with directional bit-scan search
  lookup_policies.hpp      OrderIdLookup concept + HashMapLookup, LinkedListLookup, DirectArrayLookup
  order_book.hpp           OrderBook<LookupPolicy> -- the book itself
  spinlock.hpp             TTAS spinlock for the snapshot publish
  top_of_book.hpp          Cache-line-padded cross-thread snapshot struct
  spsc_queue.hpp           Lock-free single-producer/single-consumer queue
  thread_utils.hpp         Core-pinning helper (Linux)
  rdtsc.hpp                Cycle-accurate timing + cycles-to-ns calibration
  main.cpp                 Three-thread pipeline demo (feed -> engine -> snapshot)
  benchmark_lookup.cpp     Microbenchmark across all three lookup policies (--csv export)
  benchmark_best_price.cpp Microbenchmark for reading the top of the book
tests/
  concurrency_test.cpp     SPSC queue and spinlock tests (run under ThreadSanitizer)
  order_book_test.cpp      Unit and randomized differential tests (GoogleTest)
docs/
  plot_lookup.py                             CSV (or saved text run) -> figures
  plot_best_price.py                         CSV -> figure
  baseline_lookup.csv                        Baseline benchmark data for the figures
  baseline_lookup.txt                        Console output of the same run
  lookup_add_cancel_vs_book_size[_dark].png  Mean add/cancel latency vs book size
  lookup_tail_spread[_dark].png              Median and min..p99 spread per policy
CMakeLists.txt             Build, tests, sanitizer switch
.clang-format              Code style, applied on commit
.pre-commit-config.yaml    Git hooks: format on commit, build and test on push
.gitlab-ci.yml             CI: Release, ASan+UBSan, TSan, format, clang-tidy, coverage
.clang-tidy Static-analysis checks, run in CI
LICENSE                    MIT license
```

## Building

Requires a C++20 compiler (GCC 12+ / Clang 16+) and CMake 3.20+. GoogleTest
is downloaded by CMake on first configure.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/unit_tests            # unit + randomized differential tests
ctest --test-dir build        # the same tests through CTest
./build/main_demo
./build/benchmark_lookup
./build/benchmark_best_price
```

Sanitizer builds:

```bash
cmake -S . -B build-asan -DOB_SANITIZE=address,undefined -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
cmake -S . -B build-tsan -DOB_SANITIZE=thread -DCMAKE_BUILD_TYPE=Debug
cmake --build build-tsan -j && ctest --test-dir build-tsan --output-on-failure && ./build-tsan/main_demo
```

Static analysis (clang-tidy; checks and exceptions are in `.clang-tidy`):

```bash
cmake -S . -B build-tidy -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_CXX_COMPILER=clang++
run-clang-tidy -p build-tidy -quiet 'src/.*\.cpp$'
```

Only the configure step is needed: clang-tidy reads the compile flags from
`build-tidy/compile_commands.json`, so re-run it after adding a source file.
The headers in `src/` are checked through the `.cpp` files that include them;
the tests are excluded because GoogleTest macros trigger many false positives.
On macOS, Homebrew's LLVM is not on `PATH`; run
`$(brew --prefix llvm)/bin/run-clang-tidy -clang-tidy-binary $(brew --prefix llvm)/bin/clang-tidy ...`
instead. CI uses an older clang-tidy than recent Homebrew, so it runs a
subset of the checks you get locally.

Coverage (GCC + [gcovr](https://gcovr.com), as in CI):

```bash
cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_CXX_FLAGS="--coverage -O0" -DCMAKE_EXE_LINKER_FLAGS="--coverage"
cmake --build build-cov -j && ctest --test-dir build-cov && ./build-cov/main_demo
mkdir -p coverage
gcovr --root . build-cov --filter 'src/.*\.hpp$' --print-summary --html-details coverage/index.html
```

With Apple clang instead of GCC, add `--gcov-executable "xcrun llvm-cov gcov"` to
the `gcovr` call.

Thread pinning (`thread_utils.hpp`) is Linux-only via
`pthread_setaffinity_np`; it silently no-ops (returns `false`) on other
platforms, so all targets still build and run.

## Development

Formatting and tests run automatically through [pre-commit](https://pre-commit.com):

```bash
brew install pre-commit clang-format     # once per machine
pre-commit install                       # once per clone
```

- **On every commit:** staged C++ files are formatted with clang-format
  (style in `.clang-format`), and trailing whitespace and missing final
  newlines are fixed.
- **On every push:** the project is built and all tests plus `main_demo` run;
  the push is aborted if anything fails.

Run the hooks by hand with `pre-commit run --all-files`, or skip them once with
`--no-verify`.

**CI** (`.gitlab-ci.yml`) runs on every push to GitLab:

| Job | What it checks |
|---|---|
| `release` | Release build, all tests |
| `asan-ubsan` | tests under AddressSanitizer + UndefinedBehaviorSanitizer |
| `tsan` | tests and the demo under ThreadSanitizer |
| `format` | every C++ file matches `.clang-format` |
| `clang-tidy` | bugprone, performance and modernize checks on `src/`, warnings as errors |
| `coverage` | line coverage of `src/` headers; HTML report as a job artifact, Cobertura report shown in merge-request diffs |

Deliberate exceptions to clang-tidy are marked with `NOLINTNEXTLINE(check-name)`
and a comment giving the reason.

## Exporting and plotting benchmark results

There are two benchmarks. Each writes a CSV, and a matching script turns it
into the figures in this README (needs `matplotlib`).

### Lookup policies: add and cancel vs book size, plus match

```bash
./build/benchmark_lookup --csv docs/lookup.csv
python3 docs/plot_lookup.py docs/lookup.csv docs/            # from the CSV
python3 docs/plot_lookup.py --from-log old_output.txt docs/  # or from a saved text run
```

The CSV has one row per (op, policy, book size): `samples, min, median,
p99, p999, max, mean, batch_mean` (ns). `batch_mean` times 50 operations at
once, so it stays accurate when a single operation is shorter than the clock
can resolve. On Apple Silicon the clock ticks every 41.67 ns, so single-op
medians there are tick counts. The plot script detects the tick and shades
the region below it.

### Top-of-book read vs price-band width

`benchmark_best_price` times `make_top_of_book()`, the read the engine does
after every event, on books whose best prices sit in the middle of bands from
1,024 to 1,048,576 levels. Each measurement times a batch of calls lasting
about 20 ms and divides, so the coarse Apple clock doesn't matter.

It uses only the book's public API, so the same file can be built against an
older version of the code to compare before and after a change. The first
argument labels the rows, the second is the CSV to append to:

```bash
rm -f docs/best_price.csv                                    # the program appends
git worktree add ../ob-before <commit>                       # the old code, in a separate folder
cp src/benchmark_best_price.cpp ../ob-before/src/            # next to the OLD headers
c++ -std=c++20 -O2 -I../ob-before/src ../ob-before/src/benchmark_best_price.cpp -o /tmp/bench_before
/tmp/bench_before before docs/best_price.csv
./build/benchmark_best_price after docs/best_price.csv
python3 docs/plot_best_price.py docs/best_price.csv docs/
git worktree remove --force ../ob-before
```

The copy into `../ob-before/src/` matters: a quoted `#include` looks in the
compiled file's own folder first, so compiling the file from `src/` would
always pick up the current headers. The CSV has one row per (variant, band
width): `variant, band_levels, median_ns, min_ns`.

## Running

```bash
./build/main_demo     # runs the three-thread pipeline, prints the final book state
./build/benchmark_lookup    # runs the lookup-policy comparison, prints a latency table
./build/benchmark_best_price    # top-of-book read cost vs price-band width
./build/unit_tests    # runs the test suite
```

`main_demo` replays a short deterministic script through the pipeline: five
adds on two bid and two ask levels, one cancel, and one aggressive buy of 70
that takes all 40 at 10001 and 30 of the 60 at 10002. Expected final state:
best bid 9999 × 25, best ask 10002 × 30, 2 fills, no rejected events.

`main_demo` checks the final book state and the snapshot the strategy thread reads,
with checks that run in every build type (not `assert()`), and exits with status 1 if any fails.
That makes it a correctness check as well as a demo.

To check for data races, use the ThreadSanitizer build from **Building**
(`-DOB_SANITIZE=thread`) and run `ctest --test-dir build-tsan` and `./build-tsan/main_demo`.

## Architecture

```
[feed thread]  --push-->  [SPSC ring buffer]  --pop-->  [engine thread]
     |                                                        |
generates events                                   owns OrderBook exclusively
                                                    (single-writer -- no lock
                                                     needed on the book itself)
                                                            |
                                                 publishes TopOfBook
                                                 under a spinlock
                                                            |
                                                 [strategy thread]
                                                 reads the snapshot concurrently
```
![Threading ownership](docs/threading_ownership_map.svg)

The design principle throughout: **push synchronization to the edges.**
The `OrderBook` itself holds no locks or atomics internally, because
exactly one thread (the engine) ever touches it. The only shared,
lock-protected state in the entire system is the `TopOfBook`
snapshot — everything else is either single-writer or lock-free.

All orders live in one preallocated pool, `pool_` (`std::vector<OrderNode>`).
Orders at the same price are not stored next to each other; each `OrderNode`
holds the 32-bit indices of the previous and next order at its level, forming
a doubly linked FIFO list inside the pool. Nothing is ever inserted into or
erased from the vector: a cancelled or filled order's slot goes onto a free
list threaded through the pool, and the next add reuses it.

The price levels, `bids_` and `asks_` (`std::vector<PriceLevel>`, one entry per
price in the band), store each level's `head` and `tail` index and its total
quantity. Matching starts at `head` (time priority) and follows `next`; a new
order is appended at `tail`.

![Order book structure](docs/orderbook_structure.svg)

### Why an array of price levels, not `std::map<Price, Level>`

`std::map` is a red-black tree — O(log n) *cache misses* per lookup,
because each node is a separate heap allocation with no locality. Order
book activity clusters overwhelmingly near the top of book, which is
exactly what a contiguous array is good at: O(1) index, sequential in
cache, trivially prefetchable. The array only covers a bounded price band
around `base_price`; a production system either widens the window
dynamically or falls back to a spillover structure for the rare deep order.

### Why an index-linked list for orders within one price level

Price-time priority requires FIFO ordering within a level, with O(1)
insert/remove at a known position. `std::list` would allocate one node per
order; instead, `OrderNode` objects live in a pre-allocated pool
(`std::vector<>`), linked by `uint32_t` indices rather than
pointers, with a free list threaded through the same pool, so the pool
never allocates after startup. (`HashMapLookup` still does:
`std::unordered_map` allocates one node per order. See the lookup policies
below.)

**This solves a different problem than OrderId lookup below** — here we
always already know which price level (bucket) to look in; the list only
needs ordered traversal within that known bucket, never a search by
arbitrary key.

### Why the occupancy bitset instead of scanning price levels

Finding the best bid/ask by scanning every price level is O(levels).
`OccupancyBitset` tracks one bit per level and uses `std::countr_zero` /
`std::countl_zero` — hardware bit-scan instructions — to find the best
occupied level in one instruction per 64-bit word touched, rather than one
branch per level.

The best level of each side is cached in the book. Adding a better level is one comparison;
when the best level empties, the bitset search starts from that level,
so it almost always ends in the same 64-bit word.
`best_bid()`/`best_ask()` are a load and a multiply, independent of the band width.

### Why `match()` takes an output parameter instead of returning `std::vector<Fill>`

Returning by value means a heap allocation on every aggressive order —
disqualifying on a hot path. `MatchResult` is a fixed
`std::array<Fill, 64>` with a count; the caller owns the storage, nothing
is allocated during matching.

When the 64 slots are full, `match()` sets `truncated` and returns the
unfilled quantity; the caller calls again with it, so a large order is
matched in batches and no fill is lost.

### Why `TopOfBook` is `alignas(64)`

Prevents false sharing: without padding, a struct this small could share a
64-byte cache line with an unrelated neighboring object, causing
unnecessary cross-core cache-line invalidation. `static_assert(sizeof(TopOfBook) == 64)`
in the header catches any future change that would undo this.

### Why a spinlock (not a mutex) around the snapshot publish

The critical section is a single 64-byte copy — tens of nanoseconds. A
contended mutex costs a futex syscall plus a context switch (roughly
1–10 µs), which would dwarf the work it protects. A spinlock is
appropriate here specifically because: the section is short, and the two
threads involved are meant to be pinned to dedicated cores (see
`pin_this_thread_to_core`), so the lock holder can't be preempted
mid-section — the condition under which spinlocks are actually
appropriate, not just fast-looking.

### Why the SPSC queue's `head_`/`tail_` are each `alignas(64)`

`head_` is written only by the consumer, `tail_` only by the producer —
two single-writer variables that would otherwise sit 8 bytes apart on one
cache line, causing the same false-sharing ping-pong described above,
purely by coincidence of declaration order.

## The lookup-policy question

An earlier version of this project used `std::unordered_map<OrderId,
uint32_t>` for order lookup and flagged it as a possible weak point (hash
maps that chain through separately allocated nodes have the same
pointer-chasing problem `std::map` has). The natural follow-up question —
"you convinced me arrays beat trees for locality; shouldn't a linked list
beat a hash map for lookup too?" — has a concrete, benchmarkable answer:
**no**, and the reason is worth being precise about.

The array-beats-tree argument was about *price levels*, where the key is
already a small dense integer (`price - base_price`) that can be used to
index directly. OrderId lookup is a different problem: OrderId is an
**arbitrary key**, not a compact index, so a linked list can only find a
given ID by walking from the head — O(n) per lookup, and it gets worse as
the book grows. This is fundamentally unrelated to the intra-level linked
list described above, which never searches by key at all.

`lookup_policies.hpp` implements three strategies so this can be measured
rather than argued:

| Policy | Mechanism | Expected complexity |
|---|---|---|
| `HashMapLookup` | `std::unordered_map` | O(1) average, chained nodes, one allocation per order |
| `LinkedListLookup` | walk from head | **O(n)** — included to demonstrate why it's wrong here |
| `DirectArrayLookup` | fixed table indexed by `id & mask`, full id stored to verify | O(1), no hashing, never resizes |

All three implement one interface, spelled out as a C++20 concept,
`OrderIdLookup`: `insert`, `find`, `take`, `contains`, `erase` and a static
`name()`. `OrderBook` is constrained on it, so a policy with a missing or
mistyped member fails to compile with the unsatisfied requirement named, and
each policy is checked with `static_assert` where it is defined. The interface
needs one probe per operation: `insert()` rejects a duplicate id itself (no
separate `contains()` check), and `take()` finds and removes an entry in the
same lookup, which `cancel_order` uses.

`DirectArrayLookup` is the one *actually* faster than the hash map, and
it's a legitimate real-world option whenever OrderId is assigned
sequentially by your own system (an OMS or gateway handing out monotonic
IDs) — a very common case in practice.

## Benchmark results

Both benchmarks ran on an Apple M2, macOS 27.0.1, Apple clang 21.0.0, Release
build. Absolute numbers depend on the machine; the shapes of the curves are the
reproducible part.

### Order-id lookup: add and cancel vs book size

Measured with `benchmark_lookup`. These figures are a baseline recorded before
later changes to the lookup interface (single-probe insert and cancel); they're
kept as the reference those changes are compared against.

- **Command:** `./build/benchmark_lookup --csv docs/baseline_lookup.csv | tee docs/baseline_lookup.txt`
- **Figures:** `python3 docs/plot_lookup.py docs/baseline_lookup.csv docs/`

**Methodology.** Each book is pre-populated with `book_n` resting orders, each
on its own price level. `add` inserts a *new* order into that book; for
`LinkedListLookup` this also pays for the O(n) duplicate-id scan even though
nothing is found. `cancel` removes up to 500 of the resting orders in
shuffled order. Each operation is timed individually, and the same operations
are also timed in batches of 50 on an identical fresh book. A discarded
warm-up pass runs first.

**About the clock.** On Apple Silicon the timer ticks every 41.67 ns
(24 MHz), so a single add or cancel usually reads as 0 or 1 tick, and a
per-operation median there is a tick count, not a latency. The figures
therefore plot the **batched mean** (elapsed time for 50 operations ÷ 50),
which stays accurate below one tick. The shaded band marks everything shorter
than one tick. Batched means measure throughput: consecutive operations
overlap in the CPU, so they read somewhat lower than single-operation
latency. On x86 the cycle counter resolves well below 1 ns, and the
per-operation numbers can be read directly.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/lookup_add_cancel_vs_book_size_dark.png">
  <img alt="Mean add_order and cancel_order latency vs book size for unordered_map, linked list and direct array" src="docs/lookup_add_cancel_vs_book_size.png">
</picture>

Both axes are logarithmic, because the linked list spans more than two orders
of magnitude over the tested range. On log-log axes its line is close to
straight, which is the visual signature of O(n) growth: each 5–10× increase in
book size gives a roughly proportional increase in latency, reaching around
100 µs per cancel at 50,000 resting orders. That's comparable to a contended
mutex wait, for what should be a nanosecond-scale operation. `unordered_map`
and `direct array` stay roughly flat across a 500× growth in book size, the
signature of O(1).

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/lookup_tail_spread_dark.png">
  <img alt="Per-operation median with whiskers from min to p99, per policy and book size" src="docs/lookup_tail_spread.png">
</picture>

The second figure shows how predictable each policy is: dot = median, whisker =
min to p99. For a trading system the p99 matters as much as the median: it's
what a strategy pays on a bad tick. The linked list's spread widens with book
size, since a cancel's cost depends on where the order sits in the list. Points
inside the shaded band are below the clock's resolution and read as 0 or 1 tick.

The raw numbers for every operation, policy and book size, including p99.9,
max and batched means, are in `docs/baseline_lookup.csv`.

`add_order` shows the same pattern as `cancel_order` (the duplicate-ID check
pays the same O(n) cost for `LinkedListLookup` even on a pure insert), and
`match()` shows it too, since fully filling a resting order calls
`lookup_.erase()` internally.

**`direct array` beats `unordered_map` at every book size** in this run, the
expected result of skipping hashing and bucket indirection entirely when the
key is already dense and sequential.

**Takeaway.** The original instinct — "arrays beat pointer-chasing structures
for locality" — was correct and is exactly why price levels are an array. It
does not transfer to arbitrary-key lookup, where a linked list is a
regression, not an improvement, and the actual win available is direct
array indexing when the key permits it, not a linked list under any
circumstance. `HashMapLookup` is the right choice absent a guarantee
that IDs are sequential; `DirectArrayLookup` is the better
choice when that guarantee holds.

### Top-of-book read: cached best price

Before, `best_bid()`/`best_ask()` scanned the occupancy bitset from the edge of the
price band, so their cost grew with the band's width. Now the best level of each
side is cached. Measured with `src/benchmark_best_price.cpp`, run against the code
before and after the change:

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/best_price_vs_band_dark.png">
  <img alt="Top-of-book read cost vs price-band width, before and after caching the best level" src="docs/best_price_vs_band.png">
</picture>

Reading the top of book took 14.6 ns at 1,024 levels and 12.3 µs at a million
levels before the change; with the cached best level it takes about 1.6 ns at
every width.


## Known limitations

- Price levels are bounded to a fixed band around `base_price`; a
  production book would widen the window dynamically or use a spillover
  structure for orders far from the touch.
- `thread_utils.hpp` pinning is Linux-only.
- The benchmark's absolute nanosecond numbers are machine- and
  load-dependent; the *shape* of the O(1) vs O(n) comparison is the
  reproducible result, not the exact figures above.
- On Apple Silicon the 41.67 ns clock can't resolve a single add or cancel;
  use the batched means (CSV column `batch_mean`) there.
- `add_order` rests an order without matching it (market-data mirror semantics):
  a crossing order leaves the book crossed. A matching engine needs a
  match-then-rest entry point.
- `HashMapLookup` allocates one `std::unordered_map` node per order;
  `DirectArrayLookup` avoids that but requires sequential ids.
- `main_demo` replays a short scripted event list, not real market data. Replaying
  NASDAQ TotalView-ITCH 5.0 is planned.
- Single instrument: one `OrderBook` holds one symbol. A multi-instrument
  system keeps one book per instrument, e.g. indexed by the exchange's
  instrument id (ITCH stock locate).
- No in-place reduce or modify: changing an order's size is cancel + add,
  which loses its time priority.

## License

MIT. See [LICENSE](LICENSE).
