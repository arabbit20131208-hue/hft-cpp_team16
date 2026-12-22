# Phase 7 — Tournament Bot & Where the Latency Budget Goes (Team 16)

**Code.** Repo-root client `hft/cpp_client/` (`hft_bot` gateway + `strategy`, the
Phase 4–6 two-process system). Strategy: `include/queue_strategy.hpp`,
`include/quote_policy.hpp`; cross-venue cache: `include/xvenue.hpp`; tournament
launcher: `hft/cpp_client/run_finale.sh`. Every Phase 7 behaviour is a parameter;
with none set the bot is byte-for-byte the Phase 6 bot (checked: identical replay
output, 4,613 order lines).

**Numbers.** `python3 Phase_7/scripts/phase7_bench.py` builds the `phase6` tag and this
code, measures latency (§3) and runs the strategy evaluation (§2,
`Phase_7/scripts/phase7_eval.py`). Raw results: `Phase_7/results/`.

## 1. The strategy, and how it meets the finale scenario

The finale (`hft/scenarios/week10.json`) turns everything on: two venues, opening (15) and
closing (12) auctions, `order_quota` 6 per tick, `position_limit` 1200,
`SHORT_LOCATE_CAP` 600, and the FPGA IPO at tick 550. We kept the Phase 2–6 core (local
book, EWMA signal from order-book imbalance and microprice, queue-aware hold/cancel, a
quota guard with a cancel reserve) and turned it into a **queue-aware market maker**:

| Finale feature | What the bot does | Parameter |
|---|---|---|
| spread + rebates | **Two-sided quoting**: each side is quoted while its signal edge is above a floor (Phase 6 quoted one side, only on a strong signal). Passive orders earn the maker rebate. | `STRATEGY_MODE=mm`, `MM_FLOOR` |
| queue position | **Hold vs requote** from `queue_ahead` / `level_qty` (Phase 2): near the front we keep the spot. New: with a 2+ tick spread and a good edge we **improve by one tick**, first in a new level's queue. | `PRICE_IMPROVE_EDGE` |
| inventory | **Inventory skew**: both edges shift by `INV_SKEW × position / limit`, so a long book stops bidding and keeps offering. | `INV_SKEW`, `POSITION_LIMIT` |
| adverse selection | **Markouts**: every fill is marked against the mid 10 snapshots of that symbol later (~1 s). A symbol whose EWMA markout is below −0.3 ticks is *toxic*: the floor rises by 0.35 until it recovers, so we pull back from informed flow (the IPO and the jumpy names). | `MARKOUT_BOOKS`, `TOXIC_TICKS`, `TOXIC_EXTRA` |
| `multi_venue` | The C++ client talks to one venue per process, so the finale runs **two bots** (`VENUE=0/1`) that share a **touch cache in shared memory** (`xvenue.hpp`: 128 slots, lock-free slot claim, seqlock per venue). Each strategy publishes its top of book and reads the other's. (a) **NBBO guard**: never post a passive bid at or above the other venue's offer (it would be stale on arrival). (b) **Pickoff**: if the books cross by more than both fees (2 × 0.6 ¢), trade our venue's side; the other process takes the mirror leg against its stale quote, from its own order slot so resting quotes don't block it. | `XVENUE_SHM`, `VENUE`, `FEE_PER_SIDE` |
| `order_quota` 6 | Unchanged quota guard: at most 6 messages per window, the last one kept for a cancel; quoting decisions spend messages only where they change fill odds. 0 venue rejects in every run. | `ORDER_QUOTA` |
| scarce borrow | Short side capped at `min(POSITION_LIMIT, SHORT_LOCATE_CAP)`. | `SHORT_LOCATE_CAP` |
| auctions / halts | Gateway maps `SESSION_PREOPEN` and `*AUCTION*` / `*HALT*` events to an auction state in which the strategy does not race the continuous queue, and logs every session event name. | `AUCTION_GATE` |
| FPGA IPO | A new symbol gets a slot on its first snapshot (no allocation); it starts with no markout history, so it is quoted until its markouts turn toxic, then backed off. | — |

Parameters (`MM_FLOOR=-0.1`, `INV_SKEW=1.0`, `TOXIC_TICKS=0.3`) were chosen with a small
sweep on a separate tuning tape (seed 7) and **not** re-tuned on the evaluation tapes.
We quote size 1 and cap inventory at 20 per symbol: the 1,200 limit is not the binding risk.

## 2. Measured strategy improvement (paper exchange, same tapes for every row)

The tournament ran live on Dec 9. To compare strategies on identical data we built a
**paper exchange** (`Phase_7/scripts/sim_venue.py`). It drives the real, unmodified bot
in replay mode and plays the venue: order_ack with `queue_ahead`, queue_update,
trade_execution, rate-limit errors. FIFO queues: a shrinking touch eats the queue ahead
of us first; a level traded through fills us. Taker fee 0.6 ¢, maker rebate 0.2 ¢
(our assumption); markout at +10 snapshots of the symbol. The tapes
(`make_finale_tape.py`) put in what the Phase 2 random walk lacks:
- order flow that the book imbalance partly predicts;
- price jumps that trade through stale quotes (adverse selection), with two "toxic" names;
- a slower second venue (stale books, so the venues cross);
- an FPGA listing mid-session.

<!-- BEGIN:TAPEINFO -->
Tapes: seeds 15, 16, 17, 18, 19 (parameters were chosen on seed 7, not used here); 3000 steps each, 19,350 snapshots per venue, symbols NVDA, AMD, AAPL, MSFT, TSLA, META, FPGA (FPGA lists at step 1650); venue 1 shows a 2-step-old book about half the time, so the venues cross on ~352 snapshots per tape. Cells are mean ± standard deviation over the 5 tapes.
<!-- END:TAPEINFO -->

**One venue** (each row adds one change):

<!-- BEGIN:STRATEGY -->
| Configuration | orders | fills | fill rate | PASSIVE % | queue ahead / level | spread captured $/sh | markout +1s (ticks/sh) | rebates − fees $ | P&L $ | max DD $ | OTR | quota rejects |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 Phase 6 strategy (signal, one side) | 2,756 ± 90 | 1,043 ± 53 | 0.378 ± 0.007 | 100.0 ± 0.0 | 1.00 ± 0.00 | 0.0057 ± 0.0000 | -0.273 ± 0.103 | 2.09 ± 0.11 | -0.37 ± 2.27 | 4.50 ± 0.61 | 4.29 ± 0.10 | 0 ± 0 |
| 1 + two-sided MM + inventory skew | 5,542 ± 38 | 2,131 ± 40 | 0.384 ± 0.006 | 100.0 ± 0.0 | 1.00 ± 0.00 | 0.0058 ± 0.0000 | -0.305 ± 0.062 | 4.26 ± 0.08 | -2.69 ± 1.24 | 5.23 ± 1.06 | 4.20 ± 0.09 | 0 ± 0 |
| 2 + markout toxicity filter | 3,974 ± 108 | 1,447 ± 35 | 0.364 ± 0.005 | 100.0 ± 0.0 | 1.00 ± 0.00 | 0.0058 ± 0.0000 | -0.257 ± 0.068 | 2.89 ± 0.07 | 0.12 ± 2.75 | 3.56 ± 1.22 | 4.49 ± 0.07 | 0 ± 0 |
| 3 + price improvement (queue front) | 4,377 ± 70 | 2,015 ± 53 | 0.460 ± 0.008 | 100.0 ± 0.0 | 0.83 ± 0.01 | 0.0047 ± 0.0000 | -0.171 ± 0.027 | 4.03 ± 0.11 | -0.34 ± 2.40 | 4.29 ± 1.06 | 3.34 ± 0.08 | 0 ± 0 |
<!-- END:STRATEGY -->

**Two venues** (two bot processes stepped together):

<!-- BEGIN:XVENUE -->
| Configuration | orders | fills | fill rate | PASSIVE % | queue ahead / level | spread captured $/sh | markout +1s (ticks/sh) | rebates − fees $ | P&L $ | max DD $ | OTR | quota rejects |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 Phase 6 strategy, both venues | 5,611 ± 114 | 2,112 ± 64 | 0.376 ± 0.006 | 100.0 ± 0.0 | 1.00 ± 0.00 | 0.0057 ± 0.0001 | -0.253 ± 0.065 | 4.22 ± 0.13 | -1.66 ± 3.84 | 8.17 ± 1.58 | 4.31 ± 0.08 | 0 ± 0 |
| 5 Phase 7 on both venues, no shared cache | 8,812 ± 229 | 4,073 ± 138 | 0.462 ± 0.007 | 100.0 ± 0.0 | 0.83 ± 0.00 | 0.0047 ± 0.0000 | -0.154 ± 0.051 | 8.14 ± 0.28 | 0.08 ± 2.27 | 7.52 ± 1.10 | 3.33 ± 0.06 | 0 ± 0 |
| 6 + cross-venue cache (NBBO guard + pickoff) | 9,798 ± 36 | 4,919 ± 72 | 0.502 ± 0.008 | 85.1 ± 1.1 | 0.75 ± 0.01 | 0.0031 ± 0.0001 | 0.030 ± 0.038 | 3.99 ± 0.39 | 2.33 ± 2.34 | 7.83 ± 2.15 | 2.98 ± 0.06 | 0 ± 0 |
<!-- END:XVENUE -->

P&L per tape (it is noisy, so here are all of them):

<!-- BEGIN:PNLSEEDS -->
| Seed | 0 | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 15 | 0.13 | -4.51 | -2.04 | -2.53 | -2.62 | -1.97 | -1.51 |
| 16 | -2.62 | -3.14 | -1.47 | -2.17 | -4.25 | -1.91 | 4.19 |
| 17 | -0.64 | -2.33 | 0.98 | -0.84 | -2.27 | 0.92 | 2.32 |
| 18 | -1.92 | -2.27 | -1.45 | 0.46 | -4.18 | -0.17 | 2.39 |
| 19 | 3.20 | -1.18 | 4.57 | 3.39 | 5.03 | 3.51 | 4.24 |
<!-- END:PNLSEEDS -->

Markout by symbol, one venue, pooled over the tapes (TSLA, META and FPGA are the toxic names):

<!-- BEGIN:BYSYMBOL -->
| Symbol | Phase 6: markout ticks/sh | fills | Phase 7: markout ticks/sh | fills |
|---|---:|---:|---:|---:|
| NVDA | -0.23 | 784 | -0.16 | 1,559 |
| AMD | -0.35 | 829 | -0.19 | 1,472 |
| AAPL | -0.13 | 770 | -0.12 | 1,678 |
| MSFT | -0.08 | 713 | -0.05 | 1,627 |
| TSLA | -0.44 | 860 | -0.28 | 1,458 |
| META | -0.43 | 841 | -0.20 | 1,637 |
| FPGA | -0.18 | 416 | -0.29 | 645 |
<!-- END:BYSYMBOL -->

**What this shows, honestly.**
- **Two-sided quoting alone (row 1) makes things worse.** About twice the fills, but a
  more negative markout and lower P&L: quoting both sides all the time lets informed
  flow pick us off.
- **The markout filter (row 2) is what makes market making safe.** It gives back the
  toxic fills.
- **Price improvement (row 3) is the queue lever.** We sit at the front of a new level
  instead of the back of an old one (queue ahead/level 1.00 → 0.83). Fill rate rises and
  markout improves again.
- **One venue, Phase 6 → Phase 7, consistently better:** markout, fill rate, queue
  position, order-to-trade ratio, and rebates net of fees about doubled.
- **One venue, not better: P&L.** It is unchanged within the tape-to-tape noise; the
  standard deviation is larger than the difference. We do not claim a P&L gain there.
- **The cross-venue cache is the clearest win.** The NBBO guard stops us posting quotes
  that are already stale, and the pickoff takes the other side's stale quotes. Markout
  turns from negative to about zero, P&L rises, and OTR falls. PASSIVE% drops below 100%
  because pickoffs are taker trades that pay the fee: the edge has to clear both fees
  before we send.
- **Caveat: this is our model of the venue, not AlgoArena's.** Absolute dollars mean
  little; the comparisons between rows (same tapes, same fill rules) are the result.
- **The IPO is the exception.** FPGA's markout got worse (−0.18 → −0.29 ticks/sh): a new listing has no markout history, so the filter needs a few bad fills before it backs off, and two-sided quoting collects those fills faster. A wider floor for the first minutes of a listing is the obvious next fix.

## 3. Where the latency budget goes

Software tick-to-trade, measured in-process on the same busy replay tape as Phase 6,
paced at 5k/s, with several runs pooled per configuration. The finale configuration
runs the market-making logic above:

<!-- BEGIN:LATHEAD -->
- Software tick-to-trade in the finale configuration (in-process, paced 5k/s, 9 runs pooled): p50 1.00 µs, p99 4.21 µs, p99.9 11.17 µs (phase6 tag: 0.96 / 4.12 / 12.25 µs). The strategy stage costs 125 ns at p50 with the market-making logic vs 125 ns for the Phase 6 strategy.
- Against the venue's 200 ms default outbound delay the software is 0.0056% of the path at p99.9 (and 0.056% colocated).
- Measured on: macOS-26.6.2-arm64-arm-64bit / arm / 14 logical CPUs.
<!-- END:LATHEAD -->

<!-- BEGIN:LATENCY -->
| Build / configuration | p50 µs | p99 µs | p99.9 µs | lock-step p50 µs | lock-step p99.9 µs | orders profiled |
|---|---:|---:|---:|---:|---:|---:|
| A phase6 tag | 0.96 | 4.12 | 12.25 | 7.33 | 16.29 | 39,447 |
| B Phase 7 build, defaults (Phase 6 strategy) | 1.00 | 4.33 | 14.92 | 7.38 | 15.38 | 39,447 |
| C Phase 7 finale configuration | 1.00 | 4.21 | 11.17 | 7.29 | 13.88 | 99,072 |
<!-- END:LATENCY -->

Budget by stage, finale configuration:

<!-- BEGIN:BUDGET -->
| Stage (finale configuration) | p50 ns | p99.9 ns | share of p50 |
|---|---:|---:|---:|
| wire in → decode (gateway rx) | 541 | 4,125 | 54% |
| in-ring hop (gateway → strategy) | 42 | 5,083 | 4% |
| book update + signal + decide (strategy) | 125 | 3,125 | 12% |
| out-ring hop (strategy → gateway) | 83 | 4,792 | 8% |
| encode + hand-off to the socket (gateway tx) | 167 | 3,208 | 17% |
| **software tick-to-trade** | **1,000** | **11,167** | 100% |
| venue outbound delay, default tier (LATENCY_MS_DEFAULT) | 200,000,000 | | — |
| venue outbound delay, colocated (LATENCY_MS_COLOCATED) | 20,000,000 | | — |
<!-- END:BUDGET -->

**Reading the budget.**
- **Phases 1–6 brought software tick-to-trade down to about a microsecond at p50**,
  with a tail of about ten. Decoding the feed is the largest single stage (Phase 6's
  flame graph: number parsing is 40% of the receive thread); the two
  shared-memory hops cost ~40–80 ns each at p50.
- **The venue then adds 200 ms to every order (20 ms colocated).** That is five orders of
  magnitude more than all our code. So for fill rate and queue position in the arena,
  **colocation** (Phase 5: $50,000 on the MY TEAM page) and the **quality of decisions**
  — which quote to hold, which fill was toxic, which venue is stale — matter far more
  than shaving another 100 ns. That is why Phase 7 spent its effort on the strategy.
- **Within software, the tail is what matters for races.** The Phase 6 work (no shared
  locks, no syscalls or printf on the hot threads, no yield) keeps p99.9 near 10 µs, so
  a burst does not turn into a missed pickoff.

**What we would cut next.**
1. **Decode:** a parser for the venue's fixed price format (fixed-point digits, no
   general float parsing). The biggest remaining stage, and it sits in front of everything.
2. **One process per venue → one process, two sockets:** the cross-venue touch would be
   a cache-line read in the same address space instead of a shared-memory seqlock across
   processes, and both legs of a pickoff could leave from one decision.
3. **Kernel bypass on Linux** for the receive path (the wire-in stage); not possible on
   the Mac we measure on.
4. **Colocation**, if the budget allows: it is the only lever on the 200 ms that
   dominates the arena's path.

## 4. Correctness

- **Tests:** 7 `ctest` tests pass. New this phase is `mm_test` (9 checks):
  - Phase 6 mode is unchanged;
  - MM quotes both sides;
  - skew drops the bid when long;
  - the locate cap stops shorting;
  - bad markouts make a symbol toxic;
  - the shared cache maps in two strategies;
  - a crossed book fires both pickoff legs at the right prices;
  - a locked NBBO blocks the passive bid.
- **Phase 6 behaviour is preserved:** replay output with defaults is identical to the
  `phase6` tag. The paper exchange runs with 0 quota rejects.
- **Not measurable offline:** the arena's own composite (PASSIVE%, REBATES, MARKOUT 1s,
  MM SCORE, OTR) comes from the live session. The paper exchange computes the same
  quantities under our venue model.
