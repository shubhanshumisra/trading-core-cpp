# RESULTS

Machine: Apple M5 Pro (15 cores, 24 GB), macOS 26 (Darwin 27.2.0), Apple clang 21.0.0,
`-std=c++20 -O3 -march=native`, cmake 4.5.2 + ninja. Date: 2026-12-21. Benchmarks were run
one at a time while other builds were running on the machine; each number below is the
median of the runs stated. Raw outputs are in `results/`.

## Summary of measured values

| Measure | Value | Source |
|---|---|---|
| decoder throughput | **200.7 M msgs/s, 6.5 GB/s** (real NASDAQ ITCH 5.0, 13.4 M msgs) · 173.5 M msgs/s synthetic | `results/decoder_real.json`, `results/decoder_synthetic.json` |
| x = p50 per order | **26 ns** (block-16 average; per-order sample is below one 41.67 ns clock tick) | `results/book.json` |
| y = p99 per order | **250 ns** (true per-order sample; p99.9 = 416 ns) over 10 M orders | `results/book.json`, `results/book_latency_hist.csv` |
| z = false-sharing p99 gain | **1.40x** ping-pong p99 (291 → 208 ns); **3.3x** streaming throughput (155 → 509 M items/s) | `results/ring.json` |
| bulk engine rate | 27.3 ns/order = 36.6 M orders/s, single thread | `results/book.json` |

## 1. Decoder throughput

```
./build/bench_decoder ~/.cache/spo26/datasets/n2/01302019.NASDAQ_ITCH50.prefix.itch --runs 5 --json results/decoder_real.json
file=.../01302019.NASDAQ_ITCH50.prefix.itch bytes=435617792 consumed=435617784 messages=13394010 runs=5
median 0.067 s  ->  200.7 M msgs/s, 6527 MB/s  (best 0.066 s, worst 0.068 s)
by type: A=5137275 C=1478 D=4328377 E=80695 F=707259 H=8716 I=1051216 L=193722 P=22426 Q=8713 R=8714 S=3 U=741213 V=1 X=1095480 Y=8722

./build/bench_decoder ~/.cache/spo26/datasets/n2/synthetic_20M.itch --runs 5 --json results/decoder_synthetic.json
messages=20000258  median 0.115 s -> 173.5 M msgs/s, 5434 MB/s
```

Data: the real file is the first 160 MB (gzip) of NASDAQ's public sample
`01302019.NASDAQ_ITCH50.gz` (4.76 GB), fetched with `scripts/fetch_itch.sh` and decompressed
as a gzip prefix → 435 MB / 13.39 M messages covering the 04:00 pre-market open (hence
the 1.05 M NOII `I` messages). The full day was not downloaded: emi.nasdaq.com served about
150 KB/s from here (8+ hours). The synthetic stream is `gen_itch --msgs 20000000 --symbols 256
--seed 42` (mix: 46 % Add, 37 % Delete, 9 % Replace, 4 % Execute, 2 % Cancel, 2 % Trade).

Caveats: the file is mmap'd and in the page cache, so this is decode+dispatch cost, not disk
or NIC cost. The visitor touches every field of every order message (checksum printed) so the
work is not elided, but it does not build books; `feed_demo` does (see §5).

## 2. Matching engine latency (10 M orders)

```
./build/bench_book --orders 10000000 --runs 3 --csv results/book_latency_hist.csv --json results/book.json
platform=macOS pin=macOS: affinity tag unsupported on Apple Silicon; QOS_CLASS_USER_INTERACTIVE only clock=mach_absolute_time tick=41.67 ns
timer overhead: p50=0 ns p99=41 ns
run 1 (timed): n=10000000 p50=0 p90=83 p99=250 p99.9=416 p99.99=750 max=23791 mean=29.3 ns fills=4609825 resting=445416
run 2 (timed): n=10000000 p50=0 p90=83 p99=250 p99.9=458 p99.99=833 max=895708 mean=32.4 ns
run 3 (timed): n=10000000 p50=0 p90=83 p99=208 p99.9=416 p99.99=666 max=23416 mean=28.2 ns
run 1..3 (block-16 avg): p50=26 p90=41 p99=62..65 p99.9=91..93 mean=26.8..27.3 ns/order
run 1..3 (bulk, no per-op timer): 27.5 / 27.3 / 27.2 ns/op
MEDIAN-RUN per-order latency: p50=0 ns (quantized to 41.67 ns ticks)  p99=250 ns  p99.9=416 ns
MEDIAN-RUN block-16 latency : p50=26 ns  p99=65 ns  p99.9=93 ns per order
MEDIAN-RUN bulk              : 27.3 ns/op = 36.6 M orders/s
  limit    n=5606026   p99= 250 p99.9=  500 ns
  market   n=199872    p99= 250 p99.9=  416 ns
  cancel   n=1199162   p99= 208 p99.9=  291 ns
  delete   n=2196003   p99= 208 p99.9=  333 ns
  replace  n=798937    p99= 250 p99.9=  416 ns
```

Workload: `OrderGen` seed 7: 48 % passive limits within 20 ticks of the mid, 8 % crossing
limits, 2 % market, 12 % partial cancels, 22 % deletes, 8 % replaces; 4.61 M fills; ~445 K
resting orders at the end (pool 1 M, id map 2 M slots). Histogram: `results/book_latency.svg`.

How to read x and y:
- **Clock.** `cntvct_el0` advertises 1 GHz on this chip but barely advances from user space
  and steps backwards (verified; see `include/tc/clock.hpp`), so the benchmark uses
  `mach_absolute_time` (timebase 125/3 → 41.67 ns per tick, ~10 ns per read). A single
  27 ns operation therefore usually reads as 0 ticks: the per-order **p50 is below one tick**.
  The block-16 histogram times 16 consecutive orders per read and divides by 16 (2.6 ns
  resolution) → **p50 = 26 ns**, consistent with the un-instrumented 27.3 ns/op.
- **p99 = 250 ns and p99.9 = 416 ns are genuine per-order samples** (the 41.67 ns
  quantization is ±1 tick at that scale). The block-16 p99 (65 ns) is *not* the tail; blocks
  average the tail away.
- `perf` does not exist on macOS; the built-in histogram is the profile. `xctrace` was not used.
- Run-1 max (0.9 ms in run 2) is a page fault on first touch of the pool/id-map pages
  and OS preemption; p99.99 is 0.67–0.83 µs.
- No CPU pinning is possible on Apple Silicon from user space; the thread runs at
  `QOS_CLASS_USER_INTERACTIVE`. Expect lower tails on a pinned, isolated Linux core.

## 3. SPSC ring: false sharing vs padded (z)

```
./build/bench_ring --runs 5 --json results/ring.json
sizeof(unpadded ring idx block)=32  sizeof(padded)=512  cache line assumed=128
run 1  unpadded: 127.8 Mops/s rtt p50=208 p99=291 p99.9=583 | padded: 535.2 Mops/s rtt p50=166 p99=208 p99.9=333
run 2  unpadded: 154.9 Mops/s rtt p50=208 p99=291 p99.9=500 | padded: 531.7 Mops/s rtt p50=166 p99=208 p99.9=333
run 3  unpadded: 149.5 Mops/s rtt p50=208 p99=291 p99.9=500 | padded: 508.6 Mops/s rtt p50=166 p99=208 p99.9=333
run 4  unpadded: 159.0 Mops/s rtt p50=208 p99=291 p99.9=500 | padded: 447.8 Mops/s rtt p50=166 p99=208 p99.9=333
run 5  unpadded: 159.9 Mops/s rtt p50=208 p99=291 p99.9=458 | padded: 490.9 Mops/s rtt p50=166 p99=250 p99.9=375
MEDIAN  unpadded: 154.9 Mops/s, rtt p50 208 p99 291 p99.9 500 ns
MEDIAN  padded  : 508.6 Mops/s, rtt p50 166 p99 208 p99.9 333 ns
GAIN    throughput x3.28   p50 x1.25   p99 x1.40   p99.9 x1.50
```

Two threads, 1024-slot ring of `uint64_t`, same algorithm, only the index layout differs.
Throughput = one-way stream of 20 M items; RTT = ping-pong through two rings, 2 M iterations,
timed per iteration (so RTT values are multiples of 41.67 ns). z = **1.40x on p99**
(1.5x on p99.9, 3.3x throughput). Threads are not pinned (macOS), so the pair may land on
different clusters between runs; the five runs agree to within one tick.

## 4. Replay bit-exactness and the injected bug

> **Outdated output.** The run below was made before the price fix, when the feed book rejected every order. On Linux after the fix: digest `8fc986f9f00a6ab4`, 16,635 resting feed orders, 86,261 accepted, 0 rejected, injected bug still failing at event 24,800.

```
./scripts/replay_test.sh ./build/tcreplay
record:       events=450451 fills=96837 digest=55cb78696bdc6ac4 failed_at=-1
replay:       events=450451 fills=96837 digest=55cb78696bdc6ac4 failed_at=-1
record+bug:   digest=1455d74965ded0e6 failed_at=24800 why="level qty != sum(order qty)" digest_at_failure=0494b4d8abd40544
replay+bug:   digest=1455d74965ded0e6 failed_at=24800 why="level qty != sum(order qty)" digest_at_failure=0494b4d8abd40544
replay fixed: digest=55cb78696bdc6ac4 failed_at=-1
OK: replay bit-exact; injected bug reproduces at event 24800
```

300 K gateway orders + 150 K feed messages + a tick every 997 events, write-ahead logged.
The injected bug (`Book::set_bug_injection`: a partial cancel of exactly 42 shares forgets
the level aggregate) is caught by the invariant checker at event 24,800 both live and on
replay, with identical digests at that point; replaying the same log with the bug off is clean.
Also covered by `EventLog.*` in `unit_tests`.

## 5. Feed path end to end (UDP, gap fill, snapshot, ring, book)

> **Invalid result below.** It was made before the price fix, with both books empty. Current Linux run (`io_uring`, 500K msgs/s): 2,000,000 messages, 271 packets dropped, 251 retransmit requests, 5 snapshots, reference and receiver digest `0c9b32a5358fe320`, 8,186 resting orders.

```
./build/feed_demo --msgs 2000000 --rate 1000000 --drop-permille 5
backend=kqueue+recvfrom msgs=2000000 rate=1000000/s packets=45950 dropped_packets=275 (5 permille, burst every 50 drops) secs=2.08
tracker: applied=1994361 dups=0 gaps=260 retransmit_req=255 snapshot_req=5 snapshots_applied=5 dropped_by_snapshot=4774 buffered_peak=2172 next_seq=2000001
sender: retransmitted=11080 snapshots_served=5 | book thread applied=1994361 msgs
reference digest=08328807b4eb6fed receiver digest=08328807b4eb6fed => RECOVERED, IDENTICAL
```

At 3 M msgs/s the same run takes 0.74 s with the same recovery counts and identical digest.
Unpaced (sender at ~9 M msgs/s) the loopback socket buffer overflows, every loss becomes a
burst, and recovery degenerates to the snapshot path; the digest still matches, which is
the point of the snapshot path, but the gap-fill path is what the paced run shows.

## 6. Tests

```
make test
unit_tests : 26 tests (ITCH round trip, lengths, Mold framing, generator; IdMap, bitmap, book
             semantics incl. cancel-after-fill idempotence, pool recycling, injected bug;
             gap-fill FSM incl. second gap mid-recovery and snapshot leaving a hole; ring;
             event log replay + bug reproduction)                       -> PASSED
prop_tests : 5 RapidCheck properties x 100 cases (invariants after every command, no
             crossed book / no negative qty, fills credited to exactly two sides,
             cancel-after-fill idempotent, level qty == sum of orders)  -> PASSED
replay_test: bit-exact replay + same-index bug reproduction             -> OK
```

RapidCheck was fetched from github.com/emil-e/rapidcheck (master) via FetchContent; no
fallback harness was needed.

## Caveats (what differs from the bullet)

- **Linux-only code is untested here**: `IoUringReceiver` (liburing multishot recv +
  provided buffer ring), `RecvmmsgReceiver`, `pthread_setaffinity_np` + libnuma binding,
  `madvise(MADV_HUGEPAGE)`. They compile only on Linux and were written against the
  documented APIs; run `make test && ./build/feed_demo` on a Linux box with liburing to
  validate. On macOS the receiver is kqueue + `recvfrom`, pinning is a QoS hint, and the arena
  is plain `mmap`.
- **"NUMA-pinned threads, huge pages"** is therefore implemented but not measured; the
  machine has one memory domain and no user-space pinning.
- **p50 is block-averaged** (clock resolution); p99 and p99.9 are per-order. Say "p50 ≈ 26 ns"
  rather than quoting it as a single-sample percentile.
- No `perf`; `xctrace` not used. The histogram CSVs and SVG in `results/` are the profile.
- Real market data is a 435 MB prefix of one NASDAQ day (pre-market), not the full day; the
  synthetic generator is seeded and documented.
- Benchmarks used at most 2 threads (ring) / 3 threads (feed demo); the machine was shared.
- The event log stores host-endian structs; it is intended for same-machine replay.
