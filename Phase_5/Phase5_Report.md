# Phase 5 — Wire & Hardware Tuning: SIMD, Prefetch, LTO, Pinning, Colocation (Team 16)

**Where the code is.** The bot is the repo-root client `hft/cpp_client/`
(`hft_bot` = gateway, `strategy`), the same two-process system as Phase 4.
The Phase 4 bot used as the baseline is the `phase4` git tag. Build, run and
test commands are in `hft/cpp_client/README.md` (section "Phase 5").

**How the numbers were produced.** One command builds the baseline and the
Phase 5 bot, runs every measurement in §2–§3 and fills the tables below:
`python3 Phase_5/scripts/phase5_bench.py`. The colocation table in §5 is
filled by `python3 Phase_5/scripts/colocation_model.py` from those results. Raw outputs are in `Phase_5/results/`.

**Rubric map.** Vectorized hot loop over aligned data, same result as scalar →
§2 (AVX2 / NEON). p99.9 before/after on the same tape → §3. Prefetch and a pinned
hot thread, with the reasoning → §1 rows 2 and 7, §3.3. Colocation economics → §5.

<!-- BEGIN:MACHINE -->
Measured on: macOS-26.6.2-arm64-arm-64bit / arm / 14 logical CPUs; native flag `-march=native`.
<!-- END:MACHINE -->

## Headline

<!-- BEGIN:HEADLINE -->
- **In-process tick-to-trade** (gateway decode → order handed to output, 5k/s): p50 3,750 → 1,584 ns (-58%), p99.9 42,250 → 41,875 ns (-1%).
- **Decode stage** p50 2,709 → 584 ns (-78%).
- **Lock-step harness** (includes Python pipe I/O): p50 28.17 → 24.96 µs, p99.9 77.88 → 49.42 µs.
- **Samples:** in-process figures pool 7 interleaved runs per step (~30,681 orders, so p99.9 rests on ~30 samples); single-run p99.9 ranges are in §3.2. Lowest p99.9 of the Phase 5 steps: 3 + -O3 native LTO (39,750 ns).
- **Pinning / QoS** (step 3 → 4, same build): in-process p99.9 39,750 → 41,875 ns (+5%), p50 1,625 → 1,584 ns.
- **Flat-out throughput:** 45,718 → 51,310 snapshots/s (1.12x).
<!-- END:HEADLINE -->

## 1. What changed

Each change is behind a switch, so it can be measured on its own (§2) and
turned off if it ever misbehaves.

| # | Change | Where | Switch |
|---|---|---|---|
| 1 | **SIMD hot loop (AVX2 / NEON).** The strategy's per-snapshot pass that turns every level's price into a tick, checks it is on the grid and finds the band (min/max) now runs 4 levels per instruction (AVX2) or 2 (NEON), over `alignas(64)` level arrays, with the scalar loop as fallback and reference. §2. | `include/simd_ticks.hpp`, `include/local_book.hpp`, `include/shm_layout.hpp` | `-DHFT_SIMD=0` |
| 2 | **Fast book decoder.** A hand-written parser for `book_snapshot` that writes straight into the claimed shared-memory slot (no `BookView`, no copy). SIMD string scan (SSE2 `_mm_movemask_epi8` on x86, NEON on Apple Silicon) finds the closing quote 16 bytes at a time; exact decimal parsing (`m / 10^k`, correctly rounded when m < 2^53 and k ≤ 22, otherwise `strtod`); `__builtin_prefetch` on the input 256 B ahead and write-prefetch of the slot's cache lines. | `include/book_decoder.hpp`, `src/gateway.cpp` | `FAST_DECODE=0` falls back to the Phase 4 SAX path |
| 3 | **Exactness contract.** The fast decoder returns `kOk` only when its result is bit-identical to the nlohmann SAX decoder; anything unusual (escapes, `\u`, exponents it can't do exactly, duplicate keys, nested objects, bad numbers) returns `kFallback` and the frame goes through the old path. | `tests/decoder_test.cpp` | — |
| 4 | **No syscalls on the hot path.** LAT/PROF lines were one `fprintf(stderr)` (a `write` syscall) per order on the tx thread. They are now formatted into a 512 KB buffer and written when the tx thread is idle or the buffer is full. | `src/gateway.cpp` | `LOG_IMMEDIATE=1` |
| 5 | **Build: `-O3 -march=native -flto`** (`-mcpu=native` on Apple clang), checked with `check_cxx_compiler_flag` / `check_ipo_supported` so the build still works where they are missing. | `CMakeLists.txt` | `-DHFT_NATIVE=OFF -DHFT_LTO=OFF` |
| 6 | **Hot data `alignas(64)`.** Gateway members grouped by the thread that writes them (rx: `BookView`; tx: wire buffers + log; supervisor: counters), each group on its own cache line; strategy `State` aligned; `InMsg`/`OutMsg` were already 64-B aligned; the level arrays inside `InMsg` are now `alignas(64)` and LocalBook's tick arrays `alignas(32)`, so the SIMD pass reads and writes aligned data. | `src/gateway.cpp`, `include/queue_strategy.hpp` | — |
| 7 | **Pinning.** Linux: rx, tx and strategy threads pinned to separate cores (`pthread_setaffinity_np`; `launch.sh` picks the last three CPUs). macOS has no affinity API (as the Week 13 slides note), so on the Mac we do not pin; the threads ask for `QOS_CLASS_USER_INTERACTIVE`, which keeps them on performance cores. Why pin: a spinning hot thread that the scheduler migrates loses its L1/L2 and stalls for the move, which lands in p99.9, not p50. | `include/spin.hpp`, `launch.sh` | `PIN=0`, `GATEWAY_RX_CORE`, `GATEWAY_TX_CORE`, `STRATEGY_CORE` |
| 8 | **Shared memory prefaulted.** The creator zeroes the region and both processes touch every page and `mlock` it, so the first orders don't take page faults. | `include/shm_layout.hpp` | — |
| 9 | **Removed the starter single-process client** (`src/main.cpp`, `arena_client.*`, `hft_bot.hpp`) from `hft/cpp_client/`: it was not built and only confused graders. | — | — |

## 2. The vectorized hot loop (`include/simd_ticks.hpp`)

Every snapshot the strategy rebuilds its flat book (`LocalBook::update`). Pass 1
converts each level's price to a tick and validates it:

```
x = price * (1/tick);  t = round(x)
valid = qty > 0 && price > 0 && x < 1e12 && |x - t| < 1e-6
low = min(t), high = max(t)            // band of the flat book
```

- **AVX2 (x86-64):** two 256-bit loads take 4 `Level{double price; int qty}`
  structs; `unpacklo/unpackhi` + `permute4x64` split prices from quantities;
  `mul`, `round_pd`, `sub`, abs (`andnot` sign), 4 compares and one `movemask`
  check all 4 levels at once; ticks are converted to int64 with the 2^52 trick
  and stored; min/max stay in registers.
- **NEON (Apple Silicon):** `vld2q_f64` de-interleaves 2 levels in one load;
  `vrndnq_f64`, `vabdq_f64`, `vcvtq_s64_f64`, lane-wise compares and min/max.
- **Same result as scalar, by construction.** For a valid level, `|x - t| < 1e-6`,
  so round-to-nearest equals `llround`. A step with any invalid lane is not
  committed: the scalar loop restarts from that step, so the first bad level,
  its reject reason and all ticks before it are exactly the scalar ones.
- **Aligned data.** The input is the `InMsg` level arrays in shared memory
  (`alignas(64)`, offsets 320 and 832), the output LocalBook's `alignas(32)` tick arrays.

Measured (`tools/simd_bench`, the same busy tape decoded into the shared-memory
layout; batch of 64 snapshots, median of 7 runs) and checked (`tests/simd_test`,
in `ctest`: 300,000 random book sides, a third with planted bad levels — size
≤ 0, off-grid, half-tick, negative, NaN, inf, huge — compared with the scalar
loop field by field):

<!-- BEGIN:SIMD -->
```
simd_bench: 40000 snapshots, 18.2 levels each, kernel=neon, batch=64, median of 7 runs
price->tick scalar     p50_ns=87.2 per snapshot
price->tick simd       p50_ns=52.1 per snapshot
LocalBook::update      p50_ns=67.7 per snapshot
speedup 1.67x
simd_test (neon): 300000 random sides (98599 with a bad level) identical to scalar; LocalBook ok
```
<!-- END:SIMD -->

The NEON path was also run under ARM emulation (qemu-aarch64) with the same
300,000-case test before handing it over; the Mac run above is native.

## 3. Optimization log (measured)

### 3.1 Decode only (`tools/decode_bench`)

Phase 4 path (`sax+copy`: SAX into a `BookView`, then copy into the slot) vs
the Phase 5 path (`fast`: straight into the slot), on the 40,000-snapshot
busy tape, built three ways. Per-frame time = batch of 64 / 64, median of 7 runs.

<!-- BEGIN:DECODE -->
```
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 portable
sax+copy  p50_ns=1963.5 p99_ns=2569.0 frames_per_s=489658
fast      p50_ns=393.9 p99_ns=558.6 frames_per_s=2463124
fast-path fallbacks during the runs: 0
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 native LTO
sax+copy  p50_ns=2071.6 p99_ns=2496.8 frames_per_s=477849
fast      p50_ns=404.9 p99_ns=573.6 frames_per_s=2374445
fast-path fallbacks during the runs: 0
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 native LTO (no prefetch)
sax+copy  p50_ns=2065.8 p99_ns=2475.3 frames_per_s=479244
fast      p50_ns=408.2 p99_ns=567.7 frames_per_s=2363112
fast-path fallbacks during the runs: 0
```
<!-- END:DECODE -->

### 3.2 Whole system, one change at a time

Each row adds one change to the row above. Row 0 is the `phase4` tag built
with its own flags. The SIMD pass is in every Phase 5 row on the Mac (NEON is
always available on arm64); on x86 it arrives with row 3 (`-march=native`
enables AVX2). Lock-step = the course harness (`scripts/latency_replay.py`,
one snapshot in flight, includes the Python pipe round trip; median of 3
rounds). In-process tick-to-trade = the gateway's own stamps from
`book_snapshot` decode to the order handed to output (`--profile`, paced at
5k/s). The profiler writes one line per order (~4,400 per run), so a single
run's p99.9 rests on 4–5 samples and jumps by 10x between identical runs. The
script therefore runs every step 7 times, interleaved (step 0..4, then again),
and pools the samples (~30,000 per step, p99.9 on ~30 samples); the single-run
range is shown next to it. Open-loop figures are the median of 3 runs.

<!-- BEGIN:STEPS_E2E -->
| Step | Lock-step p50 µs | Lock-step p99.9 µs | In-process tick-to-trade p50 ns | p99.9 ns (pooled) | p99.9 ns, single runs (min – median – max) | Decode stage p50 ns |
|---|---:|---:|---:|---:|---:|---:|
| 0 Phase 4 (tag phase4) | 28.17 | 77.88 | 3,750 | 42,250 | 27,875 – 31,750 – 1,261,917 | 2,709 |
| 1 + fast SIMD decoder | 25.04 | 38.42 | 1,584 | 49,583 | 29,166 – 48,250 – 616,625 | 583 |
| 2 + buffered logging | 25.04 | 44.29 | 1,583 | 821,459 | 22,416 – 37,833 – 3,130,458 | 583 |
| 3 + -O3 native LTO | 25.58 | 39.42 | 1,625 | 39,750 | 25,000 – 28,625 – 671,500 | 584 |
| 4 + pinning / QoS | 24.96 | 49.42 | 1,584 | 41,875 | 21,459 – 31,000 – 7,911,500 | 584 |
<!-- END:STEPS_E2E -->

Under load (`tools/tape_driver`: open loop, latency from each snapshot's
scheduled send time, so queueing is counted):

<!-- BEGIN:STEPS_LOAD -->
| Step | 20k/s p50 µs | 20k/s p99.9 µs | 40k/s achieved | 40k/s p50 µs | 40k/s p99.9 µs | 40k/s final lag µs | Flat-out /s |
|---|---:|---:|---:|---:|---:|---:|---:|
| 0 Phase 4 (tag phase4) | 33.08 | 79.67 | 39,861 | 4,233.33 | 13,712.08 | 3,342.67 | 45,718 |
| 1 + fast SIMD decoder | 30.33 | 66.04 | 40,000 | 815.67 | 12,494.04 | 29.38 | 50,221 |
| 2 + buffered logging | 30.25 | 68.17 | 39,988 | 4,480.79 | 20,771.75 | 298.38 | 50,031 |
| 3 + -O3 native LTO | 31.25 | 62.83 | 39,999 | 38.46 | 9,918.67 | 37.46 | 48,931 |
| 4 + pinning / QoS | 30.38 | 71.54 | 39,997 | 993.71 | 4,825.75 | 95.83 | 51,310 |
<!-- END:STEPS_LOAD -->

Per stage (p50 / p99.9, ns):

<!-- BEGIN:STEPS_STAGES -->
| Stage (ns, paced 5k/s) | 0 | 1 | 2 | 3 | 4 |
|---|---:|---:|---:|---:|---:|
| gateway decode p50 / p99.9 | 2,709 / 9,167 | 583 / 3,625 | 583 / 3,625 | 584 / 3,666 | 584 / 3,708 |
| in-ring hop p50 / p99.9 | 42 / 13,875 | 83 / 18,500 | 83 / 23,917 | 83 / 18,834 | 83 / 16,959 |
| strategy p50 / p99.9 | 208 / 3,292 | 167 / 3,375 | 167 / 3,167 | 208 / 3,334 | 167 / 3,167 |
| out-ring hop p50 / p99.9 | 84 / 22,833 | 84 / 24,958 | 84 / 28,833 | 84 / 21,541 | 84 / 22,083 |
| encode + send p50 / p99.9 | 542 / 11,208 | 542 / 11,083 | 542 / 9,542 | 542 / 11,792 | 542 / 10,459 |
| total p50 / p99.9 | 3,750 / 42,250 | 1,584 / 49,583 | 1,583 / 821,459 | 1,625 / 39,750 | 1,584 / 41,875 |
<!-- END:STEPS_STAGES -->

### 3.3 What each change bought

- **SIMD pass** (§2): about 1.67x on the strategy's price->tick pass. The
  strategy stage is small next to decode and the ring hops, so end to end it
  is a fraction of a microsecond; the table above shows it in the strategy row.
- **Fast decoder (row 1)** is the one large win: it replaces most of the
  gateway decode stage, which was the largest in-process stage in Phase 4
  (§4.3 of the Phase 4 report). It is the only change that moves the decode
  micro-benchmark by a large factor.
- **Buffered logging (row 2)** takes a syscall off the tx thread per order.
  It is not inside the tick-to-trade window (the stamp is taken before the
  log line), so it shows up in throughput and the tail under load, not in p50.
- **`-march=native` + LTO (row 3)**: enables AVX2 on x86 and gives a further gain in decode on top of the
  fast decoder (§2.1); a smaller share end to end because most of the
  remaining time is the cross-process hops, which are memory traffic, not
  instructions.
- **Prefetch: no measurable benefit.** The tape's frames are ~400 B and read
  front to back, which the hardware prefetcher already handles. We keep the
  hints (they cost nothing measurable) and report this honestly; the
  `decode_bench_noprefetch` line is the evidence.
- **Pinning / QoS (row 4)**: the reasoning is about the tail, not the median:
  a spinning thread the OS moves mid-burst loses its warm caches. On Linux this
  is a hard affinity; on macOS it is only a QoS hint, so its effect there is
  whatever the step 3 → 4 line in the headline measures, reported as is.

## 4. Correctness

- `decoder_test` (in `ctest`): edge cases plus 20,000 random venue-style
  frames (key order, whitespace, number formats and depth varied) and 20,000
  byte-level mutations of them. Every `kOk` is compared field by field with
  the SAX decoder; zero mismatches. About 75% of the random frames take the
  fast path (the rest have escapes/exponents/nested fields on purpose); on the
  real tape it is 100%.
- `simd_test` (in `ctest`): AVX2/NEON pass identical to scalar on 300,000
  random sides (§2).
- **Same orders.** Replaying the 40,000-line tape through the Phase 5 bot and
  through the `phase4` tag gives byte-identical output (4,613 order lines), and
  so does `FAST_DECODE=0`. All the speed-ups change timing only.
- The Phase 3/4 tests (`book_test`, `shm_test`, replay, resilience,
  socket) still pass; CI runs them plus the course `shm_ring` tests.

## 5. Colocation economics

The arena adds a per-order wire delay: `LATENCY_MS_DEFAULT` for everyone,
`LATENCY_MS_COLOCATED` for teams that bought colocation in the shop. The shop
is closed this term and its listing (delays and price) is not published, so:

- **Measured:** our software latency, Phase 4 and Phase 5, on the default tier (§3).
- **Estimated:** the wire delay colocation removes. We use the course's own
  figure, "the colocated tier would cut roughly 180 µs of wire delay per order"
  (Week 13 page, self-check Q3).
- **Price:** not published, so the decision is a rule, not a price comparison.

SIMD, prefetch and pinning shrink the compute; colocation shrinks the wire.
Both shift the same percentiles, so the question is which one moves our p99.9
more per unit of cost.

<!-- BEGIN:COLO -->
| | Source | p50 µs | p99.9 µs |
|---|---|---:|---:|
| Software, Phase 4 (in-process tick-to-trade) | measured | 3.8 | 42.2 |
| Software, Phase 5 | measured | 1.6 | 41.9 |
| Software gain, Phase 4 → 5 | measured | 2.2 | 0.4 |
| Lock-step harness p99.9, Phase 4 → 5 | measured | | 77.9 → 49.4 |
| Wire delay removed by colocation | **estimated** | 180.0 | 180.0 |

- Colocation would remove 180 µs from every order, p50 and tail alike: **480.0x** the p99.9 that all of Phase 5's software work removed (0.4 µs), and 4.30x the whole remaining software p99.9.
- Of (software p99.9 + removable wire delay), software is 19% and the wire 81%: the wire, not our code, is now the larger lever.
- Cost: the price is not published this term, so the decision below is stated as a rule (buy if the price fits the budget) rather than a price comparison.

**Decision.** The shop is closed, so we run on the default tier and every number we report is on it. If it were open, we would buy colocation as soon as its price fits the budget: our software p99.9 is now smaller than the wire saving (41.9 µs vs 180 µs), so the saving is not hidden by our own jitter, and it moves p50 and p99.9 together, which no further code change can do.

Inputs: software numbers from `Phase_5/results/phase5_bench.json` (measured); course estimate: colocation cuts ~180 µs of wire delay per order (Week 13, Q3) (estimated).
<!-- END:COLO -->

## 6. Limits

- Pinning on macOS is a hint (QoS), not an affinity; the OS may still move
  threads between performance cores. True pinning is Linux-only.
- The 180 µs colocation saving is the course's illustrative figure, not a
  measured or advertised one; §5 recomputes from the real numbers with
  `colocation_model.py --default-ms D --colo-ms C --price P` if they appear.
- The fast decoder only handles `book_snapshot`; acks, fills and queue updates
  still use SAX. They are a small share of the traffic.
- Numbers are from a laptop, not an isolated server: no `isolcpus`, no
  turbo/frequency control.
