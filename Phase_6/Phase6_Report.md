# Phase 6 — Profile & Kill the Tail (Team 16)

**Where the code is.** The bot is the repo-root client `hft/cpp_client/`
(`hft_bot` = gateway, `strategy`), the Phase 4/5 two-process system. The
"before" is the `phase5` git tag. Build/run/test commands are in
`hft/cpp_client/README.md`.

**How the numbers were produced.**
- p99.9 before/after on the replay tape (§3): `python3 Phase_6/scripts/phase6_bench.py`,
  which builds the `phase5` tag and the current code, replays the same 40,000-snapshot busy
  tape through each step and fills §3 and the headline. Raw output: `Phase_6/results/`.
- Flame graphs, page faults, syscalls per thread (§1–2): `python3 Phase_6/scripts/linux_profile.py`
  (Linux, `perf` + `strace`). Output: `Phase_6/flamegraph/`, `Phase_6/results_linux/`.

<!-- BEGIN:MACHINE -->
Measured on: macOS-26.6.2-arm64-arm-64bit / arm / 14 logical CPUs.
<!-- END:MACHINE -->

## Headline

<!-- BEGIN:HEADLINE -->
- **In-process tick-to-trade p99.9: 2,740.2 → 10.0 µs (-100%)**; p99.99 36,759.3 → 39.3 µs; p50 1.7 → 1.0 µs.
- **Course lock-step harness p99.9:** 38.92 → 28.25 µs (-27%).
- Orders slower than 20 µs: 0.47% → 0.03%.
- Each step pools 9 interleaved runs (~39,447 orders, so p99.9 rests on ~39 samples). Output identical before/after: yes (4,613 order lines).
<!-- END:HEADLINE -->

## 1. How we hunted the tail

Phase 5 left us a clue: on the Mac the median ring hop between the two processes was
**83 ns** but its p99.9 was **17–23 µs**, and single runs had p99.9 spikes from
0.6 to 7.9 ms. A hop that is fast at the median and slow at the tail means that the
consumer thread is sometimes *not running* (descheduled, blocked or in a syscall) when
the message arrives. So we looked for everything a hot thread does besides its work.

| Tool | What it looks for | Where |
|---|---|---|
| `perf record -e cpu-clock --call-graph dwarf` + flame graph | where CPU time goes on the `on_book` path | `Phase_6/flamegraph/` |
| `strace -f`, syscalls counted per thread | syscalls and lock waits (`futex`) on the hot threads | `results_linux/syscalls_per_thread.txt` |
| `perf record -e page-faults -g` | page faults after warm-up, with the stack that faulted | `results_linux/page_faults.txt` |
| `--profile` (6 timestamps per order) | which stage holds the tail | §3 |
| ASan + UBSan, TSan builds | memory errors / data races in the new threads and I/O | §4 |

Limits: cloud VMs and macOS expose no hardware counters to us (`perf stat -e cycles`
reports "not supported"; `perf` does not exist on macOS), so **cache and TLB misses
could not be counted**. Profiles were taken with the software `cpu-clock` event on a
2-vCPU Linux VM; the latency numbers in §3 are from the 14-CPU Mac.

### Flame graphs

`on_book` path only (gateway ingest/decode → strategy `on_book` → tx `deliver`; idle
spin removed), same tape and method, before and after:

![before](flamegraph/flame_onbook_before_phase5.png)

![after](flamegraph/flame_onbook_after_phase6.png)

Full graphs (all threads, interactive SVG): `flamegraph/flame_all_before_phase5.svg`,
`flamegraph/flame_all_after_phase6.svg`.

Reading them:
- **rx (gateway decode):** `decode_book → levels → Parser::number` is the widest block,
  40% of the rx thread. This is steady cost (p50), not tail; see §5.
- **tx (`deliver`):** before, a tall narrow tower under `deliver` ends in `vsnprintf` /
  `__printf_fp`: 22% of `deliver`'s samples were printf (order price/quantity and the
  LAT/PROF log line). After: 0%, and `deliver` uses 87% fewer CPU samples
  (`results_linux/cpu_*.folded`).
- **strategy:** mostly idle spin; the work (`LocalBook::update`, the AVX2 pass) is small.

## 2. What we found and what we changed (tail-reduction changelog)

| # | Found (evidence) | Change | Switch for A/B |
|---|---|---|---|
| 1 | **Lock shared by the rx and tx threads.** In replay, rx read with `std::getline(std::cin)`. `cin` is tied to `cout`, so every read first flushes `cout`, taking stdout's FILE lock, which the tx thread holds while it writes answers. strace: **12,693 `futex` calls on rx and 7,805 on tx** per 40k-line run. | Replay I/O on raw file descriptors: rx `read(2)`s 1 MB chunks and splits lines itself; tx assembles the lines a flush answers and `write(2)`s them once. No lock between the two threads. After: **futex 3 on rx, 0 on tx**; rx reads 3,870 → 22. | `REPLAY_IO=stdio` |
| 2 | **printf on the tx thread.** Flame graph: `vsnprintf` tower under `deliver`. The encoder printed each price with `snprintf("%.15g")` plus a `strtod` round-trip check, and the quantity with `snprintf("%d")`. | `std::to_chars(general, 15)` (specified to print exactly what `%.15g` prints) + `std::from_chars` for the check; `to_chars` for the int. Same bytes (checked on 200,000 prices and edge cases; replay output identical), **280 → 81 ns per price**. CMake falls back to the old code where the standard library lacks floating-point `to_chars`/`from_chars`. | build (step 0 → 1 in §3) |
| 3 | **Logging on the tx thread.** After each order tx formatted a LAT/PROF line (`snprintf` with `%f`) and, when idle, `write(2)`-ed the buffer: strace showed **42,198 writes on tx** for 40,000 answers. | tx copies a 64-byte record into an SPSC ring (`ShmSpsc<LogRec,16384>`, never blocks: a full ring counts a drop). A cold logger thread (not pinned, sleeps 1 ms when idle) formats and writes. tx now makes exactly **40,000 writes** (the answers) and no formatting. Dropped records: 0. | `LOG_THREAD=0` |
| 4 | **`sched_yield` in the idle wait.** Hot threads spun 4,096 empty polls and then yielded. On Apple Silicon that is only microseconds of spinning, so at 5k/s the threads yield between most messages; a message that lands during the yield or after the OS took the core waits for the thread to come back. That fits the Mac's 83 ns p50 / 17–23 µs p99.9 hop. | With ≥ 8 logical CPUs (each of rx, tx, strategy, the feed and the OS gets a core) the hot threads **never yield**, they only spin. With fewer cores the Phase 5 rule stays (see §3.1: on 2 vCPUs never yielding is 3–4× worse). | `IDLE_SPINS=4096` |
| — | **Page faults after warm-up: none on hot threads.** 18 faults in `hft_bot`/`strategy` after the first 2 s: 17 in exit handlers, 1 is the logger thread's first `malloc` (cold thread). Phase 5's prefault + `mlock` of the shared memory works. | no change needed | — |

## 3. Measured before/after (same replay tape)

Steps are cumulative; row 0 is the `phase5` tag. In-process tick-to-trade = the
gateway's own stamps from `book_snapshot` decode to the order handed to output
(`--profile`, paced 5k/s). One PROF line per order (~4,400 per run), so every step
pools several runs, interleaved step by step so that drift lands on all steps
alike. Lock-step = the course harness (`scripts/latency_replay.py`, median of 3).

<!-- BEGIN:TAIL -->
| Step | p50 µs | p99 µs | **p99.9 µs** | p99.99 µs | max µs | single-run p99.9 µs (min – med – max) | orders > 20 µs | lock-step p99.9 µs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 Phase 5 (tag phase5) | 1.7 | 9.8 | **2,740.2** | 36,759.3 | 39,545.3 | 26.2 – 65.8 – 34,570.9 | 0.47% | 38.92 |
| 1 + to_chars encoder | 1.4 | 10.7 | **728.2** | 6,050.5 | 8,646.7 | 25.7 – 728.2 – 4,126.3 | 0.47% | 75.79 |
| 2 + fd replay I/O | 2.9 | 15.4 | **2,116.1** | 7,615.6 | 8,880.3 | 37.5 – 55.0 – 7,554.9 | 0.80% | 35.96 |
| 3 + logger thread | 2.9 | 12.3 | **704.2** | 9,584.8 | 9,975.0 | 38.8 – 54.0 – 6,823.0 | 0.72% | 37.63 |
| 4 + spin-only idle (auto) | 1.0 | 4.5 | **10.0** | 39.3 | 67.8 | 6.1 – 9.3 – 14.2 | 0.03% | 28.25 |
<!-- END:TAIL -->

Per stage (p50 / p99.9, ns):

<!-- BEGIN:STAGES -->
| Stage p50 / p99.9 (ns) | 0 | 1 | 2 | 3 | 4 |
|---|---:|---:|---:|---:|---:|
| gateway decode | 625 / 4,500 | 625 / 4,541 | 625 / 3,750 | 625 / 3,791 | 542 / 4,417 |
| in-ring hop | 83 / 23,875 | 83 / 50,666 | 875 / 1,720,583 | 875 / 604,208 | 83 / 3,625 |
| strategy | 208 / 3,834 | 208 / 3,958 | 167 / 3,250 | 167 / 3,375 | 125 / 3,167 |
| out-ring hop | 84 / 2,468,417 | 84 / 60,000 | 125 / 120,416 | 125 / 40,917 | 83 / 3,584 |
| encode + hand-off | 583 / 10,291 | 292 / 10,042 | 333 / 6,167 | 333 / 6,084 | 167 / 4,625 |
| total | 1,708 / 2,740,166 | 1,417 / 728,250 | 2,917 / 2,116,125 | 2,917 / 704,208 | 1,042 / 10,000 |
<!-- END:STAGES -->

What each step did to the tail:

<!-- BEGIN:STEPWISE -->
- 1 + to_chars encoder: p99.9 2,740.2 → 728.2 µs (-73%), out-ring hop p99.9 2,468,417 → 60,000 ns, in-ring hop p99.9 23,875 → 50,666 ns, encode+hand-off p50 583 → 292 ns.
- 2 + fd replay I/O: p99.9 728.2 → 2,116.1 µs (+191%), out-ring hop p99.9 60,000 → 120,416 ns, in-ring hop p99.9 50,666 → 1,720,583 ns, encode+hand-off p50 292 → 333 ns.
- 3 + logger thread: p99.9 2,116.1 → 704.2 µs (-67%), out-ring hop p99.9 120,416 → 40,917 ns, in-ring hop p99.9 1,720,583 → 604,208 ns, encode+hand-off p50 333 → 333 ns.
- 4 + spin-only idle (auto): p99.9 704.2 → 10.0 µs (-99%), out-ring hop p99.9 40,917 → 3,584 ns, in-ring hop p99.9 604,208 → 3,625 ns, encode+hand-off p50 333 → 167 ns.
<!-- END:STEPWISE -->

**Reading the table honestly.** Pooled p99.9 for steps 0–3 is driven by a few runs
with millisecond stalls (single-run p99.9 up to 34.6 ms), so its step-to-step moves
are mostly noise; the robust comparison is the median single-run p99.9:
**65.8 µs (Phase 5) → 9.3 µs (Phase 6), about 7x**, and the share of orders slower
than 20 µs fell from 0.47% to 0.03%. Step 2 (fd replay I/O) removed the rx/tx lock
(strace: futex 12,693 + 7,805 → 3 + 0) but on its own raised the in-ring hop p50
from 83 to 875 ns: with the yield-based idle wait still on, the strategy thread is
often not spinning when a message arrives. Step 4 (spin-only idle on ≥ 8 CPUs) is
the change that removes that wait; with it every hop is back to 83 ns at p50 and
~3.6 µs at p99.9, and all 9 runs land between 6.1 and 14.2 µs. Steps 1–3 matter
mainly for CPU on the tx thread (flame graphs, §1) and syscalls (§2); the
idle-wait change is what cut the tail.

### 3.1 Why the idle rule depends on the core count (2-vCPU Linux VM)

On the 2-vCPU development VM, three busy threads (rx, tx, strategy) and the feed
share two cores, so the tail is the Linux scheduler's time slice: in-process p99.9 is
**~3.7 ms for every variant** (Phase 5, fd I/O, logger thread), well above the
microsecond effects of §2. The idle rule is the one thing that matters there:

| IDLE_SPINS (2 vCPUs) | in-ring hop p50 | total p50 | total p99.9 |
|---|---:|---:|---:|
| 64 (yield early) | 1.6 µs | 24 µs | 3.9 ms |
| 4096 (Phase 5) | 0.3 µs | 100 µs | 4.0 ms |
| never yield | 174 µs | 1,510 µs | 9.1 ms |

Never yielding is 3–4x worse there, because a spinning thread steals the core its peer
needs. So spin-only is enabled only when the machine has ≥ 8 logical CPUs; below that
the Phase 5 rule stays. These VM numbers are not comparable with the Mac numbers in §3.

## 4. Correctness

- **Same orders.** The bench replays the tape through the `phase5` tag and the current
  bot and compares the output byte for byte (result in the headline); also checked on
  Linux for every switch combination (4,613 order lines).
- **Tests:** all 6 `ctest` tests pass (book, shm ring + crash/restart, fast decoder ==
  SAX, SIMD == scalar, two-process replay, strategy crash recovery).
- **Sanitizers:** `-DHFT_ASAN=ON` (AddressSanitizer + UndefinedBehaviorSanitizer, new in
  this phase) and `-DHFT_TSAN=ON`: all tests pass, and a full replay with `--profile`
  (logger thread, fd I/O) reports no errors and gives identical output.
- Every LAT/PROF record arrives (4,613 of 4,613); `[gateway] ... log_dropped=0`.

## 5. What is left

- **Decode** (`Parser::number`, 40% of rx CPU) is now the largest block on the path. It
  shapes p50 more than the tail (decode p99.9 is a few µs on the Mac). Next step: a
  specialised parser for the venue's fixed price format.
- **The answer write.** Replay mode must write one answer per input line; that `write(2)`
  stays on tx. In live mode it is the WebSocket send.
- macOS cannot pin threads to cores (§2 #4 relies on enough cores, not on affinity),
  and no counters for cache/TLB misses were available to us.
