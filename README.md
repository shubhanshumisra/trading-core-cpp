# Deterministic Low-Latency Trading Core (C++20)

ITCH feed handler, price-time matching engine, and a single-writer event log that
makes every run replayable bit-for-bit. Built and measured on an Apple M5 Pro;
Linux-only paths (io_uring, CPU pinning, NUMA, huge pages) are implemented
behind `#ifdef __linux__` but **not run here** (see RESULTS.md).

```
 UDP (MoldUDP64)        feed thread                                  matching thread
 ┌────────────┐   ┌──────────────────────────────┐   SPSC ring    ┌──────────────────┐
 │ kqueue /   │──▶│ Mold framing ─▶ seq tracker   │──▶ 64 B slots ─▶│ ITCH decode      │
 │ io_uring   │   │  (gap-fill / snapshot FSM)    │  (padded idx)  │ ─▶ order book    │
 └────────────┘   └──────────────────────────────┘                └──────────────────┘
                                                                           │
 gateway orders ──▶ EventLog (write-ahead, single writer) ──▶ Engine ──▶ fills, digest
                           ▲                                   │
                           └──────── tcreplay replay ──────────┘  same log ⇒ same digest
```

## Results summary

Benchmarks were measured on macOS (Apple M5 Pro) by the original author; details and caveats are in [RESULTS.md](RESULTS.md).

- ITCH binary decoder: 200.7 M msgs/s on a 13.4 M message pre-market slice of a real NASDAQ day. This measures decoding only; no book is built.
- Matching engine: p99 250 ns, p99.9 416 ns per order over 10 M synthetic orders. p50 (about 26 ns) is averaged over 16-order blocks because of clock resolution.
- SPSC ring: a before/after experiment on false sharing shows 1.40x better p99 round trip and 3.3x throughput with padded indices.
- Event log: replaying a log gives the same digest, and a deliberately injected bug fails at the same event.

## Updates

Original project by Shubhanshu Mishra. Changes in this copy (December 2026):

### Problems before and their effect

| Problem before | Effect | Now |
|---|---|---|
| ITCH prices were used directly as array indexes, limited to 262,143 | Every order above about $26.21 was rejected | Prices are converted to cents, up to $2,621.43 |
| `feed_demo` and `tcreplay` never checked that the book had orders | Both reported success while comparing empty books, so recovery and market-data replay were not really tested | Both fail on an empty book or rejected orders |
| The feed book ignored the stock code | Orders from different stocks would be mixed into one book | The book keeps one stock only |
| `replace` removed the old order before checking the new one | A bad replace lost the order entirely | The old order stays if the new one is invalid |
| Event log write errors were ignored | A log could be incomplete with no warning | `tcreplay` reports the failure (the log is still not fsynced) |
| The `io_uring` ring was tied to the creating thread but polled from another | On Linux the receiver got no packets | Receives and recovers correctly |
| The data generator stopped tracking orders past its cap | Those orders were never removed and long runs filled the book | It deletes orders once at the cap |
| The generator's random prices could cross | Once orders were accepted, the test book would have been invalid | Bids stay below asks |

### Details

**Bug fixes**

1. **The market-data book rejected normal stock prices.** ITCH prices have 4 decimal places and were used directly as array indexes, limited to 262,143 (about $26.21). The new `include/tc/feedbook.hpp` converts prices to one-cent ticks, covering up to $2,621.43. Prices it cannot hold (sub-cent or larger) are rejected and counted.
2. **The end-to-end checks passed on empty books.** Because of bug 1, `feed_demo` and `tcreplay` compared books containing no orders. `feed_demo` now fails if the reference book is empty or any order is rejected, and `scripts/replay_test.sh` fails in the same cases.
3. **All symbols went into one book.** The feed book now keeps only one stock locate code (1 by default) and ignores the rest.
4. **A failed replace lost the original order.** `Book::replace` now validates the new order before removing the old one.
5. **Event log write errors were ignored.** `EventLogWriter::flush()` now returns `false` if any write failed, and `tcreplay` exits with an error. The log is still not fsynced, so it is not power-cut safe.

**Changes to the synthetic data generator** (`include/tc/gen.hpp`)

- Prices are whole cents from $10.00 to $209.99.
- The mid price is now fixed and a replace keeps the order's side, so the generated book never crosses. Once orders were no longer rejected, the old generator would have produced crossed books.

**Code and tests**

- The duplicate message handlers in `engine.hpp` and `feed_demo.cpp` were merged into `FeedBook`.
- Added `tests/test_feedbook.cpp` (prices, symbol filter, rejection count, generated stream, packet-loss recovery with a populated book) and a test for the replace fix.

**Found by running on Linux for the first time**

6. **The `io_uring` receiver got no packets at all.** The ring was limited to the thread that created it, but another thread polls it. Those flags were removed, the first receive is now armed by the polling thread, and a finished multishot receive is re-armed after any error.
7. **The generator left orders that could never be removed.** Past its live-order cap it kept adding without tracking them, so long `feed_demo` runs filled the book's order pool. It now deletes instead.

**Added**

- CI (`.github/workflows/ci.yml`): build, tests, replay check and `feed_demo` on Ubuntu 24.04, plus AddressSanitizer/UBSan and ThreadSanitizer jobs.
- `tools/check_itch.cpp`: builds one book per symbol from a real ITCH file and fails on unknown order references or a broken book.

**How these changes were checked**

- Linux CI: 33 unit tests, 5 property tests and the replay check pass, and the sanitizer jobs are clean.
- `feed_demo` over `io_uring`, 2 M messages with 271 packets dropped: the recovered book is identical to the reference (digest `0c9b32a5358fe320`, 8,186 resting orders, 0 rejected).
- `check_itch` on the first 3.2 M messages of NASDAQ's 2019-01-30 sample (pre-market), 10 symbols: no unknown order references and no broken books. NVDA had 2 orders rejected; the others had none.
- **Not covered:** the benchmarks were not rerun, so their figures are the original macOS ones. NUMA pinning, huge pages and a full trading day are untested.

## Build, test, bench (5 commands)

```sh
make                 # cmake + ninja, Release, -O3 -march=native, fetches RapidCheck
make test            # googletest unit tests, RapidCheck properties, replay bit-exactness
make bench           # decoder, ring, 10M-order book latency, UDP feed demo, SVG plot
scripts/fetch_itch.sh                    # optional: 160 MB prefix of a real NASDAQ day
./build/tcreplay record --out run.log --inject-bug && ./build/tcreplay replay --in run.log --inject-bug
```

Dependencies: cmake, ninja, googletest (`/opt/homebrew`), Apple clang 21 (or any C++20
compiler). RapidCheck is fetched with `FetchContent`. Linux: `liburing` and `libnuma` are
picked up if present.

## Layout

| Path | What |
|---|---|
| `include/tc/itch.hpp` | ITCH 5.0 message views (zero-copy, big-endian on access), MoldUDP64 framing, encoder |
| `include/tc/receiver.hpp`, `src/receiver.cpp` | `UdpReceiver` with kqueue (macOS), io_uring multishot + provided buffers (Linux, untested), recvmmsg fallback |
| `include/tc/gapfill.hpp` | `SequenceTracker`: Synced → GapFill (retransmit) / SnapshotWait (snapshot, buffer live, drain from the right seq) |
| `include/tc/book.hpp` | order book / matching engine: pool, intrusive level FIFOs, 3-level price bitmap, open-addressing id map, invariant checker, bug-injection hook |
| `include/tc/ring.hpp` | SPSC ring, `Padded=false` (false sharing) / `Padded=true` (`alignas(128)`) |
| `include/tc/eventlog.hpp`, `src/eventlog.cpp` | append-only write-ahead log, reader |
| `include/tc/engine.hpp` | deterministic engine: matching book + feed book + logical clock + output digest |
| `include/tc/affinity.hpp`, `src/affinity.cpp` | `pin_this_thread` (pthread affinity + NUMA on Linux; QoS/affinity-tag hint on macOS), huge-page arena |
| `tools/` | `gen_itch`, `bench_decoder`, `bench_book`, `bench_ring`, `tcreplay`, `feed_demo` |
| `tests/` | gtest unit tests, `prop_book.cpp` RapidCheck properties |
| `results/` | JSON/CSV/SVG from the runs quoted in RESULTS.md |

## Design notes (the things worth defending in an interview)

**Why intrusive lists.** A price level is a FIFO of orders. With `std::list`/`std::deque`
every add and cancel is a heap allocation and a pointer chase to a node that lives
somewhere else. Here an `Order` is a 32-byte pool slot whose `prev`/`next` are 32-bit pool
indices: cancel is "hash-lookup, unlink two neighbours, push on the free list", and the
nodes are packed four per 128 B line. No allocator is touched after construction. Price
levels are a dense array indexed by tick (O(1) lookup), and a 64-ary bitmap gives the new
best bid/ask in three `clz`s when the touch empties, so there is no tree to rebalance.

**p99 vs p50.** p50 is what the pipeline costs when everything is in cache; p99 is what a
customer sees when a crossing order sweeps several levels, when the id map probes across a
cluster, or when the OS steals the core. The benchmark reports both plus p99.9 and the full
histogram; the p50 here is averaged over 16-order blocks because the macOS clock ticks every
41.67 ns (RESULTS.md explains), while p99/p99.9 are true per-order samples.

**The false-sharing story.** The first ring kept `head`, `tail` and their cached copies in
one 32-byte struct. The producer writes `head`, the consumer writes `tail`: every push
invalidated the line the consumer was spinning on and vice versa, so each side stalled on
a coherence miss per operation. Putting each index on its own 128-byte line
(`alignas(128)`, the M-series line size) is a one-line change that triples throughput and
takes 1.4x off the p99 round trip. `bench_ring` keeps both layouts so the effect is
reproducible, and `test_ring` asserts the padded layout.

**Replay.** The engine never reads a wall clock: time arrives as `Tick` records, orders as
`Order` records, market data as `Feed` records, and each is appended to the log *before* it
is applied (single writer, so the log is the total order). The engine's digest folds in every
fill, every status and the book state at ticks. `tcreplay replay` on the same log yields the
same digest; with `--inject-bug` a deliberately broken partial-cancel path fails the invariant
checker at the same event index on both runs. The log format is host-endian and
per-machine on purpose; it is a crash-dump, not a wire format.

**Gap fill vs snapshot.** Holes up to `max_gapfill` (64 here) are repaired by retransmit
requests while live messages are buffered; larger holes request a snapshot, drop every
buffered message the snapshot already covers, and drain the rest in sequence. New holes found
mid-recovery are requested too (watermark), so overlapping losses never deadlock. `feed_demo`
drops 0.5 % of packets on loopback, some in bursts, and the receiver-side book digest equals
the sender's.

## License

MIT, Shubhanshu Mishra.
