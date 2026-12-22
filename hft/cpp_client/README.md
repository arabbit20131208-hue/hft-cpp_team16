# Team 16 HFT client — Phases 4–7: gateway + strategy processes, low-latency build, tail fixes, tournament strategy

This directory is our current bot. It is two processes that talk over lock-free
rings in POSIX shared memory:

```
            arena (WebSocket, JSON)
                    │  ▲
     book_snapshot  │  │ place_order / cancel_order
                    ▼  │
 ┌──────────────── hft_bot = Gateway process ───────────────────┐
 │ rx thread: decode → InMsg   tx thread: OutMsg → encode, send  │
 │ supervisor: start / watch / restart strategy, kill switch     │
 └──────┬──────────────────────────────────────────────▲────────┘
        │ in  ring  ShmSpsc<InMsg,1024>    (shm_open    │ out ring  ShmSpsc<OutMsg,1024>
        │ book updates, acks, fills, resync  + mmap)    │ order intents (+ replay "done")
 ┌──────▼──────────────── strategy process ─────────────┴────────┐
 │ QueueStrategy: local book, EWMA signal, queue-aware quoting,   │
 │ order_quota                                                    │
 └────────────────────────────────────────────────────────────────┘
```

The arena still sees one client (the gateway). The strategy has no socket. If
the strategy crashes or hangs, the gateway does three things:
1. keeps the connection,
2. cancels our resting orders,
3. starts a new strategy and resyncs its positions.

Design, measurements and the isolation-vs-latency analysis are in
[`Phase_4/Phase4_Report.md`](../../Phase_4/Phase4_Report.md). The Phase 5
optimization log (AVX2/NEON hot loop, fast SIMD decoder, `-O3 -march=native -flto`, pinning,
buffered logging) and the colocation decision are in
[`Phase_5/Phase5_Report.md`](../../Phase_5/Phase5_Report.md). Earlier phases are
kept in `Phase_1/`…`Phase_3/`.

## Files

| Path | What |
|---|---|
| `../../include/shm_ring.hpp` | `ShmSpsc<T,N>` cross-process ring (claim/commit, peek/release) + the CI `ShmRing` |
| `include/shm_layout.hpp` | `InMsg` / `OutMsg` (fixed-size POD), `Control` block, `Region`, `Mapping` (shm_open + mmap) |
| `src/gateway.cpp` | Gateway process → `hft_bot` |
| `src/strategy.cpp` | Strategy process → `strategy` |
| `include/simd_ticks.hpp` | Phase 5 AVX2 / NEON price->tick pass used by `LocalBook::update` (scalar reference + fallback; `-DHFT_SIMD=0` disables) |
| `include/book_decoder.hpp` | Phase 5 fast `book_snapshot` decoder (SIMD scan, exact numbers, prefetch); falls back to SAX when unsure |
| `include/queue_strategy.hpp` | the trading logic (Phases 2–3), transport-independent |
| `include/local_book.hpp`, `quote_policy.hpp`, `quota.hpp`, `fast_codec.hpp`, `spin.hpp` | book, queue policy, order quota, JSON codec, spin/clock/histogram |
| `launch.sh` | build if needed, then start (live, `--replay`, `--no-spawn`, `strategy`) |
| `tests/` | `decoder_test` (fast decoder == SAX on 40k frames), `simd_test` (SIMD pass == scalar on 300k sides), `book_test`, `shm_test` (cross-process, consumer kill/restart), `replay_test.py` (two-process replay), `resilience_test.py` (SIGKILL + SIGSTOP the strategy live) |
| `tools/` | `shm_ipc_bench` (one-way / round-trip / throughput), `tape_driver` (paced open-loop replay), `decode_bench` (decode cost; built native, portable and no-prefetch), `simd_bench` (SIMD vs scalar price->tick pass) |

## Build and test

```bash
cmake -S hft/cpp_client -B build_phase4 -DCMAKE_BUILD_TYPE=Release -DHFT_USE_TLS=ON
# Phase 5 default: -O3 -march=native (-mcpu=native on Apple clang) + LTO.
# Portable build: add -DHFT_NATIVE=OFF -DHFT_LTO=OFF
cmake --build build_phase4 -j
pip install websockets                       # for the live crash test
ctest --test-dir build_phase4 --output-on-failure

# AddressSanitizer + UndefinedBehaviorSanitizer build (Phase 6)
cmake -S hft/cpp_client -B build_asan -DHFT_ASAN=ON && cmake --build build_asan -j && ctest --test-dir build_asan

# ThreadSanitizer build (both processes and IXWebSocket instrumented)
cmake -S hft/cpp_client -B build_tsan -DHFT_TSAN=ON && cmake --build build_tsan -j
ctest --test-dir build_tsan
```

## Run

```bash
./hft/cpp_client/launch.sh                       # live: gateway starts the strategy
./hft/cpp_client/launch.sh --replay < tape.jsonl # offline, one output line per input line
```

Kill demo (two terminals):

```bash
./hft/cpp_client/launch.sh --no-spawn            # terminal 1: gateway only, waits for a strategy
./hft/cpp_client/launch.sh strategy              # terminal 2: start, Ctrl-C / kill -9, start again
```

In the default mode the gateway does this by itself: `kill -9 $(pgrep -f build_phase4/strategy)`.
It logs `strategy lost (killed by signal)` and then `strategy back (epoch N) … ms after the loss`.

Settings (environment):

| Variable | Default | Meaning |
|---|---|---|
| `TEAM_ID`, `EXCHANGE_URL`, `ARENA_TOKEN`, `ARENA_LEVEL` | | venue (also read from `.env`) |
| `ORDER_QUOTA` / `ORDER_QUOTA_MS` | 6 / 1000 | messages per window; the last one is kept for cancels (0 = off) |
| `TICK_SIZE`, `QUEUE_AWARE` | 0.01 / 1 | as in Phase 2 |
| `HFT_SHM` | `/hft16_<gateway pid>` | shared-memory name (`/hft_team16` with `--no-spawn`) |
| `STRATEGY_BIN` | `strategy` next to `hft_bot` | strategy executable the gateway starts |
| `STRATEGY_CORE`, `GATEWAY_RX_CORE`, `GATEWAY_TX_CORE` | last 3 CPUs (Linux, ≥4 CPUs, via `launch.sh`) | core for each busy thread; on macOS threads get `USER_INTERACTIVE` QoS instead |
| `PIN` | 1 | `PIN=0` turns pinning / QoS off |
| `FAST_DECODE` | 1 | `0` = Phase 4 SAX decode for every frame |
| `LOG_IMMEDIATE` | 0 | `1` = write each LAT/PROF line at once (Phase 4 behaviour) instead of buffering |
| `IDLE_SPINS` | never yield with ≥ 8 CPUs, else 4096 | empty polls before an idle hot thread yields (Phase 6; `4096` = Phase 5) |
| `REPLAY_IO` | `fd` | `stdio` = Phase 5 `std::cin`/`std::cout` replay I/O (rx and tx then share stdout's lock) |
| `LOG_THREAD` | 1 | `0` = format and write LAT/PROF on the tx thread (Phase 5) instead of a cold logger thread |

On exit the gateway prints `[gateway]` (including `fast_books` / `fast_fallbacks`), `[ipc] out-ring` and tick-to-trade lines.
The strategy prints `[strategy]`, `[ipc] in-ring`, `[quota]`, `[book]` and `[queue]` lines.
`--profile` adds one `PROF` line per order with six fields: gateway decode,
in-ring hop, strategy, out-ring hop, encode+send, and total (ns).

## Phase 5 measurements

```bash
python3 Phase_5/scripts/phase5_bench.py          # ~15 min; fills Phase_5/Phase5_Report.md
python3 Phase_5/scripts/colocation_model.py --default-ms D --colo-ms C --price P
```

## Phase 6 measurements (tail)

```bash
python3 Phase_6/scripts/phase6_bench.py     # ~15 min; p99.9 before/after, fills Phase_6/Phase6_Report.md
python3 Phase_6/scripts/linux_profile.py    # Linux only: flame graphs, page faults, syscalls per thread
```

## Phase 7: tournament strategy

```bash
./hft/cpp_client/run_finale.sh                       # one venue (EXCHANGE_URL), finale settings
EXCHANGE_URL_0=ws://... EXCHANGE_URL_1=ws://... ./hft/cpp_client/run_finale.sh   # two venues
python3 Phase_7/scripts/phase7_bench.py              # latency budget + strategy evaluation -> Phase_7/Phase7_Report.md
```

Strategy switches (unset = the Phase 6 strategy, byte-identical output):

| Variable | Finale value | Meaning |
|---|---|---|
| `STRATEGY_MODE` | `mm` | two-sided market making (`signal` = Phase 6, one side on a strong signal) |
| `POSITION_LIMIT` / `SHORT_LOCATE_CAP` | 20 / 600 | long limit / short side capped at min(limit, locates) |
| `QUOTE_SIZE` | 1 | shares per quote |
| `MM_FLOOR`, `INV_SKEW` | -0.1, 1.0 | quote a side while edge > floor; edge shift at a full position |
| `MARKOUT_BOOKS`, `TOXIC_TICKS`, `TOXIC_EXTRA` | 10, 0.3, 0.35 | markout horizon (snapshots); toxic below -0.3 ticks; stricter floor while toxic |
| `PRICE_IMPROVE_EDGE` | 0.2 | one tick inside a 2+ tick spread on a good edge (front of the queue); <0 off |
| `VENUE`, `XVENUE_SHM` | 0/1, shared name | cross-venue touch cache: NBBO guard + stale-quote pickoff |
| `FEE_PER_SIDE`, `ARB_MARGIN` | 0.006, 0 | a cross must clear both fees (+ margin) |
| `AUCTION_GATE` | 1 | no continuous quoting during auctions / halts (`0` = Phase 6) |
| `QUOTA_CLOCK=books`, `QUOTA_WINDOW_BOOKS` | (paper exchange only) | quota window counted in snapshots, for deterministic replays |
