"""Phase 7 paper exchange: drive the real bot (hft_bot --replay) with venue messages.

The bot runs unmodified in replay mode (gateway + strategy processes, shared
memory, everything). This script plays the venue around it: it feeds book
snapshots one line at a time, reads the orders the bot answers with, keeps
them resting in a simulated book and sends back what a venue sends:
order_ack (with queue_ahead / level_qty), queue_update, trade_execution and
error (rate limit). One or two venues: with two, one bot process per venue
(VENUE=0/1) sharing the cross-venue cache (XVENUE_SHM), stepped in lock-step.

Fill model (per venue, per symbol, applied when a new snapshot arrives):
  * a resting buy at p fills if the new best ask <= p (an aggressive seller
    came through) or the new best bid < p (the level traded away);
  * at the touch, a shrinking level is traded volume: it eats the queue ahead
    of us first, then us (queue_update on every change);
  * a new order that crosses the book fills at once at the touch (taker).
Fees: TAKER_FEE per share paid on taker fills, MAKER_REBATE per share earned
on maker fills (defaults 0.006 / 0.002: the course's 0.6 c per side; the
rebate is our assumption). Quota: at most QUOTA messages per QUOTA_WINDOW
snapshots of a venue; more are rejected with RATE_LIMITED.

Metrics (per run, all venues together): orders, cancels, rejects, fills, fill
rate (filled orders / orders), PASSIVE% (maker share of filled qty), average
queue_ahead / level_qty at placement, spread captured, markout at +H
snapshots of the symbol (signed, per share, in ticks and $), rebates - fees,
P&L (cash + inventory at the last mid + rebates - fees), max drawdown of the
equity curve, order-to-trade ratio, end inventory.

    python3 Phase_7/scripts/sim_venue.py --bot build/hft_bot --tape DIR [--venues 1|2] [--env K=V ...]
"""
import argparse
import collections
import json
import os
import pathlib
import subprocess
import sys

TICK = 0.01


class Bot:
    def __init__(self, bot, env, stderr_path):
        self.err = open(stderr_path, 'w')
        self.p = subprocess.Popen([bot, '--replay'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=self.err, env=env, text=True, bufsize=1)

    def send(self, msg):
        self.p.stdin.write(json.dumps(msg, separators=(',', ':')) + '\n')
        self.p.stdin.flush()
        line = self.p.stdout.readline()
        if not line:
            raise RuntimeError('bot exited')
        return json.loads(line) if line.strip() else []

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=60)
        self.err.close()


class Venue:
    def __init__(self, vid, bot, team, quota, window, taker_fee, rebate, horizon, stats):
        self.vid, self.bot, self.team = vid, bot, team
        self.quota, self.window = quota, window
        self.taker_fee, self.rebate, self.horizon = taker_fee, rebate, horizon
        self.st = stats
        self.books = {}            # symbol -> (bids, asks)
        self.resting = {}          # id -> dict
        self.next_id = 1
        self.nbooks = 0
        self.win_start, self.win_used = -10**9, 0
        self.inbox = collections.deque()
        self.sym_books = collections.Counter()

    # ---- venue -> bot ---------------------------------------------------
    def deliver(self):
        while self.inbox:
            for o in self.bot.send(self.inbox.popleft()):
                self.handle(o)

    def on_snapshot(self, snap):
        sym = snap['symbol']
        prev = self.books.get(sym)
        self.books[sym] = (snap['bids'], snap['asks'])
        self.nbooks += 1
        self.sym_books[sym] += 1
        self.st.mid_path[(self.vid, sym)].append((self.sym_books[sym], (snap['bids'][0][0] + snap['asks'][0][0]) / 2))
        self.match_resting(sym, prev)
        self.deliver()                       # fills / queue updates first
        for o in self.bot.send(snap):        # then the new book
            self.handle(o)
        self.deliver()                       # acks and fills caused by the answer

    def match_resting(self, sym, prev):
        """Fill resting orders against the new snapshot. The tape does not contain our
        own orders, so an order priced better than the displayed touch is alone at
        its price: it fills when the other side reaches it, when the level it was
        quoted against trades away, or when sellers (buyers) trade at the displayed
        touch, since they would have hit our better price first."""
        bids, asks = self.books[sym]
        bb, bq = bids[0]
        ba, aq = asks[0]
        eps = 1e-9
        for oid, o in list(self.resting.items()):
            if o['symbol'] != sym:
                continue
            p = o['price']
            buy = o['side'] == 'buy'
            d = 1 if buy else -1                   # work in "buy" orientation
            touch, tq = (bb, bq) if buy else (ba, aq)
            opp = ba if buy else bb
            ptouch, ptq = (prev[0][0] if buy else prev[1][0]) if prev else (None, 0)
            if d * (opp - p) <= eps:               # the other side reached our price
                self.fill(oid, o, p, maker=True)
                continue
            if d * (p - touch) > eps:              # we are better than the displayed touch
                swept = ptouch is not None and d * (ptouch - p) >= -eps      # our level traded away
                hit = ptouch is not None and abs(ptouch - touch) < eps and ptq > tq  # trading at the touch
                if swept or hit:
                    self.fill(oid, o, p, maker=True)
                continue
            if abs(p - touch) < eps:               # at the touch: FIFO queue
                traded = max(0, ptq - tq) if (ptouch is not None and abs(ptouch - p) < eps) else 0
                if traded:
                    before = o['ahead']
                    o['ahead'] -= traded
                    if o['ahead'] < 0:
                        self.fill(oid, o, p, maker=True)
                        continue
                    if o['ahead'] != before:
                        self.inbox.append(dict(type='queue_update', order_id=oid, symbol=sym, side=o['side'],
                                               price=p, queue_ahead=o['ahead'], level_qty=tq))
            # behind the touch: waits (the strategy rejoins at the new touch)

    def fill(self, oid, o, price, maker):
        self.resting.pop(oid, None)
        q = o['qty']
        buy = o['side'] == 'buy'
        # Passive fills happen as the new book arrives: measure them against the book before it.
        book_no = self.sym_books[o['symbol']] - (1 if maker else 0)
        self.st.record_fill(self.vid, o['symbol'], buy, q, price, maker, book_no,
                            self.rebate if maker else -self.taker_fee)
        self.inbox.append(dict(type='trade_execution', symbol=o['symbol'], quantity=q, price=price,
                               buyer_id=self.team if buy else 'MM_X', seller_id='MM_X' if buy else self.team,
                               maker_id=self.team if maker else 'MM_X'))

    # ---- bot -> venue ---------------------------------------------------
    def allow(self):
        if self.quota <= 0:
            return True
        if self.nbooks - self.win_start >= self.window:
            self.win_start, self.win_used = self.nbooks, 0
        if self.win_used >= self.quota:
            return False
        self.win_used += 1
        return True

    def handle(self, o):
        t = o.get('type')
        if t not in ('place_order', 'cancel_order'):
            return
        if not self.allow():
            self.st.rejects += 1
            self.inbox.append(dict(type='error', code='RATE_LIMITED', message='order_quota exceeded'))
            return
        if t == 'cancel_order':
            self.st.cancels += 1
            self.resting.pop(o.get('order_id', ''), None)
            return
        sym, side, px, qty = o['symbol'], o['side'], float(o['price']), int(o['quantity'])
        self.st.orders += 1
        oid = f'V{self.vid}-{self.next_id}'
        self.next_id += 1
        bids, asks = self.books[sym]
        if side == 'buy':
            cross = px >= asks[0][0] - 1e-9
            touch_px, touch_q = bids[0]
            exec_px = asks[0][0]
        else:
            cross = px <= bids[0][0] + 1e-9
            touch_px, touch_q = asks[0]
            exec_px = bids[0][0]
        if cross:
            self.inbox.append(dict(type='order_ack', order_id=oid, symbol=sym, side=side, price=px,
                                   quantity=qty, queue_ahead=0, level_qty=qty))
            self.st.queue_frac.append(0.0)
            self.fill(oid, dict(symbol=sym, side=side, price=exec_px, qty=qty), exec_px, maker=False)
            self.st.filled_orders += 1
            return
        ahead = touch_q if abs(px - touch_px) < 1e-9 else 0
        level = touch_q if abs(px - touch_px) < 1e-9 else qty
        self.st.queue_frac.append(ahead / max(1, level))
        self.resting[oid] = dict(symbol=sym, side=side, price=px, qty=qty, ahead=ahead)
        self.inbox.append(dict(type='order_ack', order_id=oid, symbol=sym, side=side, price=px,
                               quantity=qty, queue_ahead=ahead, level_qty=level))


class Stats:
    def __init__(self, horizon):
        self.h = horizon
        self.orders = self.cancels = self.rejects = self.filled_orders = 0
        self.fills = []            # (venue, sym, buy, qty, price, maker, book_no, fee)
        self.queue_frac = []
        self.mid_path = collections.defaultdict(list)   # (venue, sym) -> [(book_no, mid)]
        self.cash = 0.0
        self.pos = collections.Counter()
        self.equity = []

    def record_fill(self, v, sym, buy, q, px, maker, book_no, fee_per_share):
        self.fills.append((v, sym, buy, q, px, maker, book_no, fee_per_share * q))
        self.cash += (-px if buy else px) * q
        self.pos[sym] += q if buy else -q
        if maker:
            self.filled_orders += 1

    def mark(self, mids):
        fees = sum(f[7] for f in self.fills)
        self.equity.append(self.cash + fees + sum(self.pos[s] * mids.get(s, 0) for s in self.pos))

    def summary(self, mids):
        qty = sum(f[3] for f in self.fills)
        maker_q = sum(f[3] for f in self.fills if f[5])
        fees = sum(f[7] for f in self.fills)
        mo, spread_cap, by_sym = [], [], collections.defaultdict(list)
        for v, sym, buy, q, px, maker, n, _ in self.fills:
            path = self.mid_path[(v, sym)]
            mid_now = next((m for k, m in path if k >= n), path[-1][1])
            mid_later = next((m for k, m in path if k >= n + self.h), path[-1][1])
            d = 1 if buy else -1
            mo.append((d * (mid_later - px), q))
            spread_cap.append((d * (mid_now - px), q))
            by_sym[sym].append(d * (mid_later - px) / TICK)
        def wavg(xs):
            return sum(x * q for x, q in xs) / max(1, sum(q for _, q in xs))
        peak, mdd = -1e18, 0.0
        for e in self.equity:
            peak = max(peak, e)
            mdd = max(mdd, peak - e)
        inv_value = sum(self.pos[s] * mids.get(s, 0) for s in self.pos)
        pnl = self.cash + fees + inv_value
        return dict(
            orders=self.orders, cancels=self.cancels, rejects=self.rejects, fills=len(self.fills),
            filled_qty=qty, fill_rate=round(len(self.fills) / max(1, self.orders), 4),
            passive_pct=round(100 * maker_q / max(1, qty), 1),
            avg_queue_frac=round(sum(self.queue_frac) / max(1, len(self.queue_frac)), 3),
            spread_captured=round(wavg(spread_cap), 5), markout=round(wavg(mo), 5),
            markout_ticks=round(wavg(mo) / TICK, 3), rebates_minus_fees=round(fees, 2),
            pnl=round(pnl, 2), max_drawdown=round(mdd, 2),
            otr=round((self.orders + self.cancels) / max(1, len(self.fills)), 2),
            end_inventory=dict((s, p) for s, p in self.pos.items() if p),
            markout_ticks_by_symbol={s: round(sum(x) / len(x), 2) for s, x in sorted(by_sym.items())},
            fills_by_symbol={s: len(x) for s, x in sorted(by_sym.items())})


def run(bot, tape, venues, env_extra, horizon, quota, window, taker_fee, rebate, team, logdir, label):
    tape = pathlib.Path(tape)
    lines = [open(tape / f'venue{v}.jsonl').read().splitlines() for v in range(venues)]
    st = Stats(horizon)
    vs = []
    xv = f'/h7_{os.getpid()}_{os.urandom(4).hex()}'
    for v in range(venues):
        env = dict(os.environ, TEAM_ID=team, QUOTA_CLOCK='books', QUOTA_WINDOW_BOOKS=str(window),
                   ORDER_QUOTA=str(quota), **env_extra)
        if venues == 2 and env_extra.get('XVENUE', '1') != '0':
            env.update(VENUE=str(v), XVENUE_SHM=xv)
        b = Bot(bot, env, pathlib.Path(logdir) / f'{label}_venue{v}.stderr')
        vs.append(Venue(v, b, team, quota, window, taker_fee, rebate, horizon, st))
    n = len(lines[0])
    nsym_seen = set()
    for k in range(n):
        for v in range(venues):
            snap = json.loads(lines[v][k])
            nsym_seen.add(snap['symbol'])
            vs[v].on_snapshot(snap)
        if (k + 1) % max(1, len(nsym_seen)) == 0:  # one arena tick: mark equity at venue-0 mids
            st.mark({s: (b[0][0][0] + b[1][0][0]) / 2 for s, b in vs[0].books.items()})
    for v in vs:
        v.bot.close()
    try:
        os.unlink('/dev/shm' + xv)
    except OSError:
        pass
    mids = {s: (b[0][0][0] + b[1][0][0]) / 2 for s, b in vs[0].books.items()}
    st.mark(mids)
    out = st.summary(mids)
    mm = []
    for v in range(venues):
        mm += [l.strip() for l in open(pathlib.Path(logdir) / f'{label}_venue{v}.stderr') if l.startswith(('[mm]', '[quota]', '[queue]'))]
    out['bot_stats'] = mm
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--bot', required=True)
    ap.add_argument('--tape', required=True)
    ap.add_argument('--venues', type=int, default=1)
    ap.add_argument('--env', nargs='*', default=[])
    ap.add_argument('--horizon', type=int, default=10)
    ap.add_argument('--quota', type=int, default=6)
    ap.add_argument('--window', type=int, default=7)
    ap.add_argument('--taker-fee', type=float, default=0.006)
    ap.add_argument('--rebate', type=float, default=0.002)
    ap.add_argument('--team', default='team16')
    ap.add_argument('--logdir', default='.')
    ap.add_argument('--label', default='run')
    a = ap.parse_args()
    env = dict(kv.split('=', 1) for kv in a.env)
    res = run(a.bot, a.tape, a.venues, env, a.horizon, a.quota, a.window, a.taker_fee, a.rebate, a.team,
              a.logdir, a.label)
    print(json.dumps(res, indent=2))


if __name__ == '__main__':
    main()
