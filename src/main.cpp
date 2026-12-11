// main.cpp
//
// Wires every piece together into an actual two-thread pipeline:
//
//   [feed thread]  --push-->  [SPSC ring buffer]  --pop-->  [engine thread]
//        |                                                        |
//   generates events                                   owns OrderBook exclusively
//                                                        (single-writer -- no lock
//                                                         needed on the book itself)
//                                                                |
//                                                     publishes TopOfBook
//                                                     under a spinlock
//                                                                |
//                                                     [strategy thread]
//                                                     reads the snapshot concurrently
//
// See README.md for build instructions and the full design rationale.

#include "types.hpp"
#include "lookup_policies.hpp"
#include "order_book.hpp"
#include "spinlock.hpp"
#include "top_of_book.hpp"
#include "spsc_queue.hpp"
#include "thread_utils.hpp"

#include <thread>
#include <atomic>
#include <vector>
#include <iostream>
#include <mutex>

enum class EventType : uint8_t { Add, Cancel, Trade };

struct MarketDataEvent {
    EventType type;
    OrderId id;
    Side side;
    Price price;
    Qty qty;
};

// Production default: unordered_map-based lookup. See src/benchmark_lookup.cpp
// for why this (and not a linked list, and not necessarily a direct array)
// is the right default absent a guarantee that IDs are sequential.
using Book = OrderBook<DirectArrayLookup>;

// Always-on check: assert() is compiled out in Release builds (NDEBUG).
static int g_failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::cerr << "CHECK FAILED: " << what << "\n";
        ++g_failures;
    }
}

int main() {
    Book book(/*base_price=*/9000, /*tick_size=*/1, /*num_levels=*/2000);

    SpscQueue<MarketDataEvent, 4096> events;
    Spinlock snapshot_lock;
    TopOfBook snapshot;

    std::atomic<bool> feed_done{false};
    // Written only by the engine thread (relaxed stores, no fetch_add: a
    // LOCK-prefixed read-modify-write buys nothing with a single writer).
    std::atomic<uint64_t> events_applied{0};
    std::atomic<uint64_t> fills_total{0};
    uint64_t rejected = 0;   // engine thread only; read after join()

    // Scripted sequence -- delivered through the SPSC queue. With exactly
    // one producer, the engine applies these in this exact order, so the
    // final state is deterministic and checkable.
    const std::vector<MarketDataEvent> script = {
        {EventType::Add, 1, Side::Buy, 9998, 100},   {EventType::Add, 2, Side::Buy, 9999, 50},
        {EventType::Add, 3, Side::Buy, 9999, 25},    {EventType::Add, 4, Side::Sell, 10001, 40},
        {EventType::Add, 5, Side::Sell, 10002, 60},  {EventType::Cancel, 2, Side::Buy, 0, 0},
        {EventType::Trade, 0, Side::Buy, 10002, 70},   // aggressive buy, walks 2 levels
    };

    unsigned hw = std::thread::hardware_concurrency();

    std::thread feed_thread([&] {
        pin_this_thread_to_core(hw > 2 ? 2 : 0);
        for (const auto& ev : script) {
            while (!events.push(ev)) OB_CPU_PAUSE();   // queue momentarily full -- spin
        }
        feed_done.store(true, std::memory_order_release);
    });

    std::thread engine_thread([&] {
        pin_this_thread_to_core(hw > 3 ? 3 : (hw > 1 ? 1 : 0));
        Book::MatchResult mr;
        uint64_t applied = 0, fills = 0;   // engine-local counters

        while (true) {
            MarketDataEvent ev;
            if (events.pop(ev)) {
                switch (ev.type) {
                    case EventType::Add:
                        if (!book.add_order(ev.id, ev.side, ev.price, ev.qty)) ++rejected;
                        break;
                    case EventType::Cancel:
                        if (!book.cancel_order(ev.id)) ++rejected;
                        break;
                    case EventType::Trade: {
                        // match() stops when its fill buffer is full and
                        // returns what's left; keep going until it's done.
                        Qty rem = ev.qty;
                        do {
                            rem = book.match(ev.side, ev.price, rem, mr);
                            fills += mr.count;
                        } while (mr.truncated);
                        fills_total.store(fills, std::memory_order_relaxed);
                        break;
                    }
                }
                events_applied.store(++applied, std::memory_order_relaxed);

                // The only lock in the whole pipeline: a few field writes, a
                // few nanoseconds, once per event. The snapshot is built
                // outside the lock; every field is rewritten each time.
                const TopOfBook tob = make_top_of_book(book);
                {
                    std::scoped_lock guard(snapshot_lock);
                    snapshot = tob;
                }
            } else if (feed_done.load(std::memory_order_acquire) && applied == script.size()) {
                break;
            } else {
                OB_CPU_PAUSE();   // queue empty
            }
        }
    });

    // "Strategy" thread: reads the snapshot while the engine is publishing
    // it, and checks that every copy it sees is internally consistent
    // (never a mix of two different updates).
    std::atomic<bool> engine_done{false};
    uint64_t snapshots_read = 0, inconsistent = 0;   // strategy thread only; read after join()
    std::thread strategy_thread([&] {
        do {
            TopOfBook t;
            {
                std::scoped_lock guard(snapshot_lock);
                t = snapshot;
            }
            ++snapshots_read;
            if (t.has_bid && t.has_ask && t.bid_price >= t.ask_price) ++inconsistent;   // crossed
            if (t.has_bid != (t.bid_qty != 0)) ++inconsistent;                          // flag vs size
            if (t.has_ask != (t.ask_qty != 0)) ++inconsistent;
            OB_CPU_PAUSE();
        } while (!engine_done.load(std::memory_order_acquire));
    });

    feed_thread.join();
    engine_thread.join();
    engine_done.store(true, std::memory_order_release);
    strategy_thread.join();

    TopOfBook read_copy;
    {
        std::scoped_lock guard(snapshot_lock);
        read_copy = snapshot;
    }

    check(book.best_bid() == 9999, "best bid is 9999");
    check(book.qty_at(Side::Buy, 9999) == 25, "25 lots bid at 9999");
    check(book.qty_at(Side::Sell, 10002) == 30, "30 lots offered at 10002");
    check(fills_total.load() == 2, "2 fills");
    check(events_applied.load() == script.size(), "every event applied");
    check(rejected == 0, "no event rejected");
    check(snapshots_read > 0 && inconsistent == 0, "strategy thread saw only consistent snapshots");
    // The snapshot a strategy thread reads must match the book exactly.
    check(read_copy.has_bid && read_copy.bid_price == 9999 && read_copy.bid_qty == 25,
          "snapshot bid 9999 x 25");
    check(read_copy.has_ask && read_copy.ask_price == 10002 && read_copy.ask_qty == 30,
          "snapshot ask 10002 x 30");
    if (g_failures) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }

    std::cout << "All checks passed.\n\n";
    std::cout << "Lookup policy: " << Book::lookup_name() << "\n\n";

    std::cout << "Final book (read via OrderBook directly):\n";
    if (const auto bid = book.best_bid())
        std::cout << "  best bid: " << *bid << " x " << book.best_bid_qty() << "\n";
    if (const auto ask = book.best_ask())
        std::cout << "  best ask: " << *ask << " x " << book.best_ask_qty() << "\n";
    std::cout << "\n";

    std::cout << "Final snapshot (read via cross-thread TopOfBook, as a strategy thread would):\n";
    std::cout << "  bid: " << read_copy.bid_price << " x " << read_copy.bid_qty << "\n";
    std::cout << "  ask: " << read_copy.ask_price << " x " << read_copy.ask_qty << "\n\n";

    std::cout << "events applied: " << events_applied.load() << "\n";
    std::cout << "total fills:    " << fills_total.load() << "\n";
    std::cout << "sizeof(TopOfBook) = " << sizeof(TopOfBook) << "\n";
    return 0;
}
