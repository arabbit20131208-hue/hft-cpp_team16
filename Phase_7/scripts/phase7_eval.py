"""Phase 7 strategy evaluation on the paper exchange: Phase 6 strategy vs Phase 7, one change at a time.

    python3 Phase_7/scripts/phase7_eval.py [--bot build/hft_bot] [--steps 3000] [--seed 15]

Builds nothing: pass the bot binary (default build_phase7/hft_bot, built by
phase7_bench.py or by hand). Generates the finale-like tapes (seed 15 for the
report; the parameters were chosen on seed 7, see --tune), runs every
configuration through sim_venue.py and writes Phase_7/results/strategy.json
and the STRATEGY / XVENUE blocks of Phase_7/Phase7_Report.md.
"""
import argparse
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(pathlib.Path(__file__).parent))
import sim_venue  # noqa: E402

MM = dict(STRATEGY_MODE='mm', POSITION_LIMIT='20', SHORT_LOCATE_CAP='600')
P7 = dict(MM, MARKOUT_BOOKS='10', PRICE_IMPROVE_EDGE='0.2')  # MM_FLOOR=-0.1, INV_SKEW=1.0, TOXIC_TICKS=0.3 are the defaults
ONE = [
    ('0 Phase 6 strategy (signal, one side)', {}),
    ('1 + two-sided MM + inventory skew', MM),
    ('2 + markout toxicity filter', dict(MM, MARKOUT_BOOKS='10')),
    ('3 + price improvement (queue front)', P7),
]
TWO = [
    ('4 Phase 6 strategy, both venues', dict(XVENUE='0')),
    ('5 Phase 7 on both venues, no shared cache', dict(P7, XVENUE='0')),
    ('6 + cross-venue cache (NBBO guard + pickoff)', P7),
]
COLS = [('orders', 'orders'), ('fills', 'fills'), ('fill_rate', 'fill rate'), ('passive_pct', 'PASSIVE %'),
        ('avg_queue_frac', 'queue ahead / level'), ('spread_captured', 'spread captured $/sh'),
        ('markout_ticks', 'markout +1s (ticks/sh)'), ('rebates_minus_fees', 'rebates − fees $'),
        ('pnl', 'P&L $'), ('max_drawdown', 'max DD $'), ('otr', 'OTR'), ('rejects', 'quota rejects')]


DEC = dict(orders=0, fills=0, fill_rate=3, passive_pct=1, avg_queue_frac=2, spread_captured=4,
           markout_ticks=3, rebates_minus_fees=2, pnl=2, max_drawdown=2, otr=2, rejects=0)


def table(rows):
    """rows: [(label, [result per seed])] -> mean ± sd per metric (sd omitted for one seed)."""
    import statistics
    out = ['| Configuration | ' + ' | '.join(c for _, c in COLS) + ' |', '|---|' + '---:|' * len(COLS)]
    for label, rs in rows:
        cells = []
        for k, _ in COLS:
            xs = [r[k] for r in rs]
            m = statistics.mean(xs)
            nd = DEC[k]
            cell = f'{m:,.{nd}f}'
            if len(xs) > 1:
                cell += f' ± {statistics.stdev(xs):,.{nd}f}'
            cells.append(cell)
        out.append(f'| {label} | ' + ' | '.join(cells) + ' |')
    return '\n'.join(out)


def main():
    import statistics
    import subprocess
    ap = argparse.ArgumentParser()
    ap.add_argument('--bot', default=str(ROOT / 'build_phase7' / 'hft_bot'))
    ap.add_argument('--steps', type=int, default=3000)
    ap.add_argument('--seeds', default='15,16,17,18,19')
    ap.add_argument('--no-report', action='store_true')
    a = ap.parse_args()
    seeds = [int(x) for x in a.seeds.split(',')]
    work = ROOT / 'build_phase7_eval'
    res = dict(seeds=seeds, tapes=[], one_venue={}, two_venues={})
    for seed in seeds:
        tape = work / f'tape_seed{seed}'
        subprocess.run([sys.executable, ROOT / 'Phase_7' / 'scripts' / 'make_finale_tape.py', tape,
                        '--steps', str(a.steps), '--seed', str(seed)], check=True, stdout=subprocess.DEVNULL)
        info = json.loads((tape / 'tape_info.json').read_text())
        res['tapes'].append(info)
        for key, venues, cfgs in (('one_venue', 1, ONE), ('two_venues', 2, TWO)):
            for label, env in cfgs:
                r = sim_venue.run(a.bot, tape, venues, env, 10, 6, len(info['symbols']) - 1, 0.006, 0.002, 'team16',
                                  work, re.sub(r'\W+', '_', label)[:40])
                res[key].setdefault(label, []).append(r)
                print(f'seed {seed}', label, {k: r[k] for k, _ in COLS}, flush=True)
    out = ROOT / 'Phase_7' / 'results'
    out.mkdir(parents=True, exist_ok=True)
    (out / 'strategy.json').write_text(json.dumps(res, indent=2) + '\n')
    one = list(res['one_venue'].items())
    two = list(res['two_venues'].items())
    summary = [table(one), '', table(two)]
    (out / 'strategy_summary.md').write_text('\n'.join(summary) + '\n')
    print('\n'.join(summary))
    if a.no_report:
        return
    path = ROOT / 'Phase_7' / 'Phase7_Report.md'
    text = path.read_text()

    def put(k, body):
        nonlocal text
        text = re.sub(rf'(<!-- BEGIN:{k} -->).*?(<!-- END:{k} -->)',
                      lambda m: m.group(1) + '\n' + body.strip() + '\n' + m.group(2), text, flags=re.S)

    put('STRATEGY', table(one))
    put('XVENUE', table(two))
    # Per-seed P&L, so the spread behind the means is visible.
    labels = [l for l, _ in one + two]
    pn = ['| Seed | ' + ' | '.join(l.split(' ', 1)[0] for l in labels) + ' |', '|---|' + '---:|' * len(labels)]
    for i, seed in enumerate(seeds):
        pn.append(f'| {seed} | ' + ' | '.join(f"{(res['one_venue'].get(l) or res['two_venues'][l])[i]['pnl']:.2f}"
                                               for l in labels) + ' |')
    put('PNLSEEDS', '\n'.join(pn))
    # Markout by symbol, pooled over seeds (fill-weighted), Phase 6 vs Phase 7 (one venue).
    def by_symbol(label):
        tot, n = {}, {}
        for r in res['one_venue'][label]:
            for s_, mo in r['markout_ticks_by_symbol'].items():
                f = r['fills_by_symbol'][s_]
                tot[s_] = tot.get(s_, 0) + mo * f
                n[s_] = n.get(s_, 0) + f
        return {s_: (tot[s_] / n[s_], n[s_]) for s_ in tot}
    b6, b7 = by_symbol(ONE[0][0]), by_symbol(ONE[-1][0])
    sym = ['| Symbol | Phase 6: markout ticks/sh | fills | Phase 7: markout ticks/sh | fills |', '|---|---:|---:|---:|---:|']
    for s_ in res['tapes'][0]['symbols']:
        m6, f6 = b6.get(s_, (0, 0))
        m7, f7 = b7.get(s_, (0, 0))
        sym.append(f'| {s_} | {m6:+.2f} | {f6:,} | {m7:+.2f} | {f7:,} |')
    put('BYSYMBOL', '\n'.join(sym))
    t0 = res['tapes'][0]
    put('TAPEINFO', f"Tapes: seeds {', '.join(map(str, seeds))} (parameters were chosen on seed 7, not used here); "
                    f"{t0['steps']} steps each, {t0['lines_per_venue']:,} snapshots per venue, symbols "
                    f"{', '.join(t0['symbols'])} (FPGA lists at step {t0['ipo_step']}); venue 1 shows a "
                    f"{t0['lag']}-step-old book about half the time, so the venues cross on "
                    f"~{sum(t['crossed_books'] for t in res['tapes']) // len(seeds)} snapshots per tape. "
                    f"Cells are mean ± standard deviation over the {len(seeds)} tapes.")
    path.write_text(text)
    print('filled', path)


if __name__ == '__main__':
    main()
