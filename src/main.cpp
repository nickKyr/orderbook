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
//                                                     [main / "strategy" thread]
//                                                     reads the snapshot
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
#include <cassert>
#include <iostream>

enum class EventType : uint8_t { Add, Cancel, Trade };

struct MarketDataEvent {
    EventType type;
    OrderId   id;
    Side      side;
    Price     price;
    Qty       qty;
};

// Production default: unordered_map-based lookup. See bench/benchmark.cpp
// for why this (and not a linked list, and not necessarily a direct array)
// is the right default absent a guarantee that IDs are sequential.
using Book = OrderBook<HashMapLookup>;

int main() {
    Book book(/*base_price=*/9000, /*tick_size=*/1, /*num_levels=*/2000);

    SpscQueue<MarketDataEvent, 4096> events;
    Spinlock  snapshot_lock;
    TopOfBook snapshot;

    std::atomic<bool>     feed_done{false};
    std::atomic<uint64_t> events_applied{0};
    std::atomic<uint64_t> fills_total{0};

    // Scripted sequence -- delivered through the SPSC queue. With exactly
    // one producer, the engine applies these in this exact order, so the
    // final state is deterministic and checkable with assert().
    const std::vector<MarketDataEvent> script = {
        {EventType::Add,    1, Side::Buy,  9998, 100},
        {EventType::Add,    2, Side::Buy,  9999, 50},
        {EventType::Add,    3, Side::Buy,  9999, 25},
        {EventType::Add,    4, Side::Sell, 10001, 40},
        {EventType::Add,    5, Side::Sell, 10002, 60},
        {EventType::Cancel, 2, Side::Buy,  0, 0},
        {EventType::Trade,  0, Side::Buy,  10002, 70},   // aggressive buy, walks 2 levels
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

        while (true) {
            MarketDataEvent ev;
            if (events.pop(ev)) {
                switch (ev.type) {
                    case EventType::Add:    book.add_order(ev.id, ev.side, ev.price, ev.qty); break;
                    case EventType::Cancel: book.cancel_order(ev.id); break;
                    case EventType::Trade: {
                        // match() stops when its fill buffer is full and
                        // returns what's left; keep going until it's done.
                        Qty rem = ev.qty;
                        do {
                            rem = book.match(ev.side, ev.price, rem, mr);
                            fills_total.fetch_add(mr.count, std::memory_order_relaxed);
                        } while (mr.truncated);
                        break;
                    }
                }
                events_applied.fetch_add(1, std::memory_order_relaxed);

                // The only lock in the whole pipeline: four fields, a few
                // nanoseconds, once per event.
                snapshot_lock.lock();
                if (auto bb = book.best_bid()) snapshot.bid_price = *bb;
                if (auto ba = book.best_ask()) snapshot.ask_price = *ba;
                snapshot.bid_qty = book.best_bid_qty();
                snapshot.ask_qty = book.best_ask_qty();
                snapshot_lock.unlock();
            } else if (feed_done.load(std::memory_order_acquire)
                       && events_applied.load(std::memory_order_relaxed) == script.size()) {
                break;
            }
        }
    });

    feed_thread.join();
    engine_thread.join();

    assert(book.best_bid() == 9999);
    assert(book.qty_at(Side::Buy, 9999) == 25);
    assert(book.qty_at(Side::Sell, 10002) == 30);
    assert(fills_total.load() == 2);

    std::cout << "All checks passed.\n\n";
    std::cout << "Lookup policy: " << Book::lookup_name() << "\n\n";

    std::cout << "Final book (read via OrderBook directly):\n";
    std::cout << "  best bid: " << *book.best_bid() << " x " << book.best_bid_qty() << "\n";
    std::cout << "  best ask: " << *book.best_ask() << " x " << book.best_ask_qty() << "\n\n";

    snapshot_lock.lock();
    TopOfBook read_copy = snapshot;
    snapshot_lock.unlock();

    std::cout << "Final snapshot (read via cross-thread TopOfBook, as a strategy thread would):\n";
    std::cout << "  bid: " << read_copy.bid_price << " x " << read_copy.bid_qty << "\n";
    std::cout << "  ask: " << read_copy.ask_price << " x " << read_copy.ask_qty << "\n\n";

    std::cout << "events applied: " << events_applied.load() << "\n";
    std::cout << "total fills:    " << fills_total.load() << "\n";
    std::cout << "sizeof(TopOfBook) = " << sizeof(TopOfBook) << "\n";
    return 0;
}
