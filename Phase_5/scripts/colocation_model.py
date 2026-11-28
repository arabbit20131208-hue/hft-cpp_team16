"""Colocation cost/benefit for the Phase 5 report (§5).

    python3 Phase_5/scripts/colocation_model.py [--saving-us 180] [--default-ms D --colo-ms C]
                                                [--price P --currency credits] [--board board.csv]

What is measured and what is estimated:
  MEASURED   our software latency, Phase 4 and Phase 5 (Phase_5/results/phase5_bench.json:
             in-process tick-to-trade p50 / p99.9 and the course lock-step harness p99.9).
  ESTIMATED  the wire delay colocation removes. The shop is closed this term and its
             listing is not published, so by default we use the course's own figure:
             the colocated tier "would cut roughly 180 us of wire delay per order"
             (Week 13 page, self-check Q3). Pass --default-ms/--colo-ms if the shop's
             advertised LATENCY_MS_DEFAULT / LATENCY_MS_COLOCATED become available.
  PRICE      unknown unless --price is given; the script then reports a break-even
             price instead: what one microsecond of p99.9 is worth if colocation is to
             pay for itself against the software work.
  --board    optional CSV "team,p999_us" of other teams' latency-board p99.9, to
             estimate our rank with and without colocation.

Fills the COLO block of Phase_5/Phase5_Report.md.
"""
import argparse
import csv
import json
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--saving-us', type=float, default=180.0)
    ap.add_argument('--default-ms', type=float)
    ap.add_argument('--colo-ms', type=float)
    ap.add_argument('--price', type=float)
    ap.add_argument('--currency', default='credits')
    ap.add_argument('--board')
    a = ap.parse_args()

    res = json.loads((ROOT / 'Phase_5' / 'results' / 'phase5_bench.json').read_text())
    p4, p5 = res['steps'][0], res['steps'][-1]
    us = lambda r, k: r[k] / 1000  # noqa: E731  (ns -> µs)
    sw4_50, sw4_999 = us(p4, 'st_total_p50'), us(p4, 'st_total_p999')
    sw5_50, sw5_999 = us(p5, 'st_total_p50'), us(p5, 'st_total_p999')
    lk4, lk5 = p4['lock_p999'], p5['lock_p999']

    if a.default_ms is not None and a.colo_ms is not None:
        D, C = a.default_ms * 1000, a.colo_ms * 1000
        save, src = D - C, (f'shop listing: LATENCY_MS_DEFAULT = {a.default_ms} ms, '
                            f'LATENCY_MS_COLOCATED = {a.colo_ms} ms')
    else:
        D, C = a.saving_us, 0.0  # only the difference matters below
        save, src = a.saving_us, f'course estimate: colocation cuts ~{a.saving_us:.0f} µs of wire delay per order (Week 13, Q3)'

    sw_gain = sw4_999 - sw5_999
    out = [
        '| | Source | p50 µs | p99.9 µs |',
        '|---|---|---:|---:|',
        f'| Software, Phase 4 (in-process tick-to-trade) | measured | {sw4_50:,.1f} | {sw4_999:,.1f} |',
        f'| Software, Phase 5 | measured | {sw5_50:,.1f} | {sw5_999:,.1f} |',
        f'| Software gain, Phase 4 → 5 | measured | {sw4_50 - sw5_50:,.1f} | {sw_gain:,.1f} |',
        f'| Lock-step harness p99.9, Phase 4 → 5 | measured | | {lk4:,.1f} → {lk5:,.1f} |',
        f'| Wire delay removed by colocation | **estimated** | {save:,.1f} | {save:,.1f} |',
    ]
    if a.default_ms is not None and a.colo_ms is not None:
        out += [f'| End-to-end, Phase 5, default tier | measured + advertised | {sw5_50 + D:,.1f} | {sw5_999 + D:,.1f} |',
                f'| End-to-end, Phase 5, colocated | measured + **estimated** | {sw5_50 + C:,.1f} | {sw5_999 + C:,.1f} |']

    out.append('')
    if sw_gain > 0:
        out.append(f'- Colocation would remove {save:,.0f} µs from every order, p50 and tail alike: '
                   f'**{save / sw_gain:,.1f}x** the p99.9 that all of Phase 5\'s software work removed '
                   f'({sw_gain:,.1f} µs), and {save / sw5_999:,.2f}x the whole remaining software p99.9.')
    else:
        out.append(f'- Colocation would remove {save:,.0f} µs from every order, {save / sw5_999:,.1f}x the whole '
                   f'remaining software p99.9 (the software p99.9 did not improve on this machine).')
    share = sw5_999 / (sw5_999 + save) * 100
    out.append(f'- Of (software p99.9 + removable wire delay), software is {share:.0f}% and the wire {100 - share:.0f}%: '
               + ('the wire, not our code, is now the larger lever.' if share < 50 else
                  'our own code is still the larger lever.'))
    if a.price is not None:
        out.append(f'- Cost: {a.price:,.0f} {a.currency} for {save:,.0f} µs = {a.price / save:,.3f} {a.currency} per µs; '
                   f'the software gains cost only engineering time.')
    else:
        out.append('- Cost: the price is not published this term, so the decision below is stated as a rule '
                   '(buy if the price fits the budget) rather than a price comparison.')
    if a.board:
        teams = [float(r['p999_us']) for r in csv.DictReader(open(a.board))]
        rank = lambda x: 1 + sum(1 for q in teams if q < x)  # noqa: E731
        out.append(f'- Estimated latency-board rank by p99.9 among {len(teams) + 1} teams: '
                   f'#{rank(sw5_999 + D)} on the default tier, #{rank(sw5_999 + C)} colocated '
                   f'(assumes the other teams stay on the default tier).')
    if sw5_999 < save:
        why = (f'our software p99.9 is now smaller than the wire saving ({sw5_999:,.1f} µs vs {save:,.0f} µs), so the '
               'saving is not hidden by our own jitter, and it moves p50 and p99.9 together, which no further code '
               'change can do.')
        verdict = 'we would buy colocation as soon as its price fits the budget'
    else:
        why = (f'our software p99.9 ({sw5_999:,.1f} µs) is still above the wire saving ({save:,.0f} µs), so our own '
               'tail would hide most of it; cutting the tail (Phase 6) comes first.')
        verdict = 'we would not buy colocation yet'
    out += ['',
            '**Decision.** The shop is closed, so we run on the default tier and every number we report is on it. '
            f'If it were open, {verdict}: {why}',
            '',
            f'Inputs: software numbers from `Phase_5/results/phase5_bench.json` (measured); {src} (estimated).']

    path = ROOT / 'Phase_5' / 'Phase5_Report.md'
    text = path.read_text()
    text = re.sub(r'(<!-- BEGIN:COLO -->).*?(<!-- END:COLO -->)',
                  lambda m: m.group(1) + '\n' + '\n'.join(out) + '\n' + m.group(2), text, flags=re.S)
    path.write_text(text)
    print('\n'.join(out))


if __name__ == '__main__':
    main()
