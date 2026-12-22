"""Finale-like tapes for the Phase 7 paper exchange: two venues, informed flow, an IPO.

    python3 Phase_7/scripts/make_finale_tape.py OUTDIR [--steps 3000] [--seed 15]

Writes OUTDIR/venue0.jsonl and OUTDIR/venue1.jsonl: raw book_snapshot lines,
aligned (line k of each file is the same symbol at the same step), plus
OUTDIR/tape_info.json. A "step" is one arena tick: every listed symbol updates
once on each venue.

What the generator puts in (so that strategy choices show up in the numbers;
the Phase 2 tape is a pure random walk where no signal and no adverse
selection exist):
  * fair value per symbol: small noise plus a hidden order-flow pressure z
    (AR(1)) that drifts the price; z also tilts the touch sizes, so OBI and the
    microprice carry real (noisy) information about the next move;
  * jumps: with a per-symbol probability the fair value jumps several ticks in
    one step (informed flow); a resting quote on the wrong side is traded
    through, which is adverse selection. Two symbols are "toxic" (frequent
    jumps), as is the IPO;
  * touch queues: an unchanged touch loses size to trades and gains size from
    new orders, so queue position matters;
  * venue 1 is the slower venue: with probability STALE it shows venue 0's book
    from LAG steps ago, so the two venues cross for a step or two after a move
    (the cross-venue pickoff window);
  * an IPO ("FPGA", offer range 40-46 like the finale's Gateway Silicon)
    starts trading 55% of the way through, volatile and toxic.
"""
import argparse
import json
import math
import pathlib
import random

ap = argparse.ArgumentParser()
ap.add_argument('outdir')
ap.add_argument('--steps', type=int, default=3000)
ap.add_argument('--seed', type=int, default=15)
ap.add_argument('--lag', type=int, default=2)
ap.add_argument('--stale', type=float, default=0.5)
a = ap.parse_args()
rng = random.Random(a.seed)
out = pathlib.Path(a.outdir)
out.mkdir(parents=True, exist_ok=True)

# name: (start price, noise sd in ticks, jump prob per step, pressure drift)
SYMS = {
    'NVDA': (180.00, 0.25, 0.004, 0.35),
    'AMD': (150.00, 0.25, 0.004, 0.35),
    'AAPL': (230.00, 0.20, 0.003, 0.30),
    'MSFT': (420.00, 0.20, 0.003, 0.30),
    'TSLA': (250.00, 0.35, 0.030, 0.30),   # toxic: frequent jumps
    'META': (560.00, 0.35, 0.030, 0.30),   # toxic
}
IPO = ('FPGA', 43.00, 0.45, 0.040, 0.30)
IPO_STEP = int(0.55 * a.steps)
TICK = 0.01


class Sym:
    def __init__(self, name, px, sd, jump, drift):
        self.name, self.sd, self.jump, self.drift = name, sd, jump, drift
        self.v = px / TICK            # fair value in ticks
        self.z = 0.0                  # hidden pressure
        self.bid = None
        self.bq = self.aq = 0
        self.hist = []                # venue-0 books, for venue 1's lag

    def step(self):
        self.z = 0.85 * self.z + rng.gauss(0, 0.35)
        self.z = max(-1.0, min(1.0, self.z))
        dv = rng.gauss(0, self.sd) + self.drift * self.z
        if rng.random() < self.jump:
            dv += rng.choice((-1, 1)) * rng.randint(3, 6)
        self.v += dv
        bid = math.floor(self.v - 0.5 + 1e-9)
        spread = 1 if rng.random() < 0.75 else 2
        tilt = max(-0.8, min(0.8, 0.6 * self.z))
        if bid != self.bid:  # new touch: fresh queues
            self.bid = bid
            self.bq = int(rng.randint(40, 160) * (1 + tilt))
            self.aq = int(rng.randint(40, 160) * (1 - tilt))
        else:                # same touch: trades eat the queue, new orders join
            self.bq = max(1, self.bq - rng.randint(0, 30) + rng.randint(0, 25) + int(10 * tilt))
            self.aq = max(1, self.aq - rng.randint(0, 30) + rng.randint(0, 25) - int(10 * tilt))
        ask = bid + spread
        bids = [[round((bid - i) * TICK, 2), self.bq if i == 0 else rng.randint(20, 200)] for i in range(10)]
        asks = [[round((ask + i) * TICK, 2), self.aq if i == 0 else rng.randint(20, 200)] for i in range(10)]
        self.hist.append((bids, asks))
        return bids, asks


def snapshot(name, bids, asks):
    bp, bq = bids[0]
    ap_, aq = asks[0]
    mid = (bp + ap_) / 2
    return dict(type='book_snapshot', symbol=name, bids=bids, asks=asks, mid_price=round(mid, 4),
                spread=round(ap_ - bp, 4), ref_price=round(mid, 4),
                microprice=round((bp * aq + ap_ * bq) / (bq + aq), 6),
                obi=round((bq - aq) / (bq + aq), 6), asset_type='equity')


syms = [Sym(n, *p) for n, p in SYMS.items()]
f0 = open(out / 'venue0.jsonl', 'w')
f1 = open(out / 'venue1.jsonl', 'w')
stale_steps = crosses = 0
for k in range(a.steps):
    if k == IPO_STEP:
        syms.append(Sym(*IPO))
    for s in syms:
        bids, asks = s.step()
        f0.write(json.dumps(snapshot(s.name, bids, asks), separators=(',', ':')) + '\n')
        if len(s.hist) > a.lag and rng.random() < a.stale:
            b1, a1 = s.hist[-1 - a.lag]   # venue 1 still shows an old book
            stale_steps += 1
        else:
            b1, a1 = bids, asks
        crosses += b1[0][0] > asks[0][0] or bids[0][0] > a1[0][0]
        f1.write(json.dumps(snapshot(s.name, b1, a1), separators=(',', ':')) + '\n')
        if len(s.hist) > a.lag + 1:
            s.hist.pop(0)
f0.close()
f1.close()
info = dict(steps=a.steps, seed=a.seed, lag=a.lag, stale=a.stale, ipo_step=IPO_STEP,
            symbols=list(SYMS) + [IPO[0]], lines_per_venue=sum(1 for _ in open(out / 'venue0.jsonl')),
            venue1_stale_books=stale_steps, crossed_books=crosses)
(out / 'tape_info.json').write_text(json.dumps(info, indent=2) + '\n')
print(json.dumps(info))
