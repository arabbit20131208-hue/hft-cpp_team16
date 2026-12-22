"""Phase 7: the tournament bot's latency budget, and its strategy numbers.

Run from the repository root on the machine whose numbers go in the report:

    python3 Phase_7/scripts/phase7_bench.py

1. Builds the `phase6` tag and the current bot (Release, -O3 native + LTO).
2. Latency: replays the busy tape (paced 5k/s, --profile, PROF_RUNS interleaved
   runs pooled, as in Phase 6) through
     A  the phase6 tag,
     B  the current bot with its defaults (= the Phase 6 strategy),
     C  the current bot in the finale configuration (run_finale.sh settings);
   per-stage p50 / p99 / p99.9 and the course lock-step harness (median of 3).
3. Strategy: runs Phase_7/scripts/phase7_eval.py with the same build (paper
   exchange, finale-like tapes; deterministic, so any machine gives the same
   strategy numbers).
Fills the LATENCY / BUDGET / HEADLINE blocks (and, via phase7_eval, the strategy
blocks) of Phase_7/Phase7_Report.md. About 15 minutes.
"""
import io
import json
import os
import pathlib
import platform
import re
import subprocess
import sys
import tarfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
CLIENT = ROOT / 'hft' / 'cpp_client'
OUT = ROOT / 'Phase_7' / 'results'
BUILD = ROOT / 'build_phase7_bench'
JOBS = str(os.cpu_count() or 4)
PROF_RUNS = int(os.environ.get('PROF_RUNS', '9'))
LOCK_RUNS = int(os.environ.get('LOCK_RUNS', '3'))
sys.path.insert(0, str(ROOT / 'scripts'))
from latency_replay import benchmark  # noqa: E402

NAMES = ['decode', 'in_hop', 'strategy', 'out_hop', 'send', 'total']
FINALE = dict(STRATEGY_MODE='mm', POSITION_LIMIT='20', SHORT_LOCATE_CAP='600', QUOTE_SIZE='1',
              MARKOUT_BOOKS='10', PRICE_IMPROVE_EDGE='0.2', FEE_PER_SIDE='0.006')


def sh(cmd, **kw):
    print('$', ' '.join(map(str, cmd)), flush=True)
    return subprocess.run(list(map(str, cmd)), check=True, text=True, **kw)


def build(src, dst):
    sh(['cmake', '-S', src, '-B', dst, '-DCMAKE_BUILD_TYPE=Release'], stdout=subprocess.DEVNULL)
    sh(['cmake', '--build', dst, '-j', JOBS], stdout=subprocess.DEVNULL)


def pct(xs, q):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(q / 100 * len(xs)))] if xs else 0


def tag_source(tag):
    dst = BUILD / f'{tag}_src'
    if not (dst / 'hft' / 'cpp_client' / 'CMakeLists.txt').exists():
        data = subprocess.run(['git', '-C', ROOT, 'archive', tag, 'hft/cpp_client', 'include'],
                              capture_output=True, check=True).stdout
        tar = tarfile.open(fileobj=io.BytesIO(data))
        tar.extractall(dst, **({'filter': 'data'} if hasattr(tarfile, 'data_filter') else {}))
    return dst / 'hft' / 'cpp_client'


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    s = dict(machine=f'{platform.platform()} / {platform.processor() or platform.machine()} / '
                     f'{os.cpu_count()} logical CPUs')
    p6, p7 = BUILD / 'phase6', ROOT / 'build_phase7'
    build(tag_source('phase6'), p6)
    build(CLIENT, p7)
    sh(['ctest', '--test-dir', p7, '--output-on-failure'], stdout=subprocess.DEVNULL)

    tape, raw = BUILD / 'busy.jsonl', BUILD / 'busy_raw.jsonl'
    sh([sys.executable, ROOT / 'Phase_2' / 'scripts' / 'make_tape.py', tape, '--n', '40000', '--symbols', '8'])
    snaps = []
    with open(tape) as f, open(raw, 'w') as g:
        for line in f:
            msg = json.loads(line)['msg']
            snaps.append(msg)
            g.write(json.dumps(msg, separators=(',', ':')) + '\n')

    steps = [('A phase6 tag', p6 / 'hft_bot', {}),
             ('B Phase 7 build, defaults (Phase 6 strategy)', p7 / 'hft_bot', {}),
             ('C Phase 7 finale configuration', p7 / 'hft_bot', FINALE)]
    base = {k: v for k, v in os.environ.items() if k not in FINALE}
    base['ORDER_QUOTA'] = '6'
    rows = [dict(step=l) for l, _, _ in steps]
    for row, (label, bot, extra) in zip(rows, steps):
        saved = dict(os.environ)
        os.environ.clear()
        os.environ.update(base, **extra)
        try:
            rounds = [benchmark(iter(snaps), [str(bot), '--replay'], warmup=2000)['summary'] for _ in range(LOCK_RUNS)]
        finally:
            os.environ.clear()
            os.environ.update(saved)
        for k in ('p50', 'p99', 'p999'):
            row[f'lock_{k}'] = sorted(r[k] for r in rounds)[len(rounds) // 2]
    pooled = [[] for _ in steps]
    log = BUILD / 'prof.log'
    for run in range(PROF_RUNS):
        for k, (label, bot, extra) in enumerate(steps):
            subprocess.run([p7 / 'tape_driver', '--tape', raw, '--rate', '5000', '--warmup', '2000', '--stderr', log,
                            '--', bot, '--replay', '--profile'], capture_output=True, check=True,
                           env=dict(base, **extra, ORDER_QUOTA='0'))
            prof = [list(map(int, l.split()[1:])) for l in log.read_text().splitlines() if l.startswith('PROF ')]
            pooled[k] += prof[len(prof) // 20:]
        print(f'profile run {run + 1}/{PROF_RUNS}', flush=True)
    for k, row in enumerate(rows):
        for i, n in enumerate(NAMES):
            col = [p[i] for p in pooled[k]]
            for q, key in ((50, 'p50'), (99, 'p99'), (99.9, 'p999')):
                row[f'{n}_{key}'] = pct(col, q)
        row['samples'] = len(pooled[k])
    s['steps'] = rows
    (OUT / 'latency.json').write_text(json.dumps(s, indent=2) + '\n')
    fill_report(s)
    sh([sys.executable, ROOT / 'Phase_7' / 'scripts' / 'phase7_eval.py', '--bot', p7 / 'hft_bot'])


def fill_report(s):
    st = s['steps']
    us = lambda ns: f'{ns / 1000:,.2f}'  # noqa: E731
    t = ['| Build / configuration | p50 µs | p99 µs | p99.9 µs | lock-step p50 µs | lock-step p99.9 µs | orders profiled |',
         '|---|---:|---:|---:|---:|---:|---:|']
    for r in st:
        t.append(f"| {r['step']} | {us(r['total_p50'])} | {us(r['total_p99'])} | {us(r['total_p999'])} | "
                 f"{r['lock_p50']:.2f} | {r['lock_p999']:.2f} | {r['samples']:,} |")
    c = st[-1]
    tot50 = max(1, c['total_p50'])
    b = ['| Stage (finale configuration) | p50 ns | p99.9 ns | share of p50 |', '|---|---:|---:|---:|']
    for n, label in (('decode', 'wire in → decode (gateway rx)'), ('in_hop', 'in-ring hop (gateway → strategy)'),
                     ('strategy', 'book update + signal + decide (strategy)'), ('out_hop', 'out-ring hop (strategy → gateway)'),
                     ('send', 'encode + hand-off to the socket (gateway tx)')):
        b.append(f"| {label} | {c[f'{n}_p50']:,} | {c[f'{n}_p999']:,} | {100 * c[f'{n}_p50'] / tot50:.0f}% |")
    b.append(f"| **software tick-to-trade** | **{c['total_p50']:,}** | **{c['total_p999']:,}** | 100% |")
    b.append('| venue outbound delay, default tier (LATENCY_MS_DEFAULT) | 200,000,000 | | — |')
    b.append('| venue outbound delay, colocated (LATENCY_MS_COLOCATED) | 20,000,000 | | — |')
    a = st[0]
    head = [f"- Software tick-to-trade in the finale configuration (in-process, paced 5k/s, {PROF_RUNS} runs pooled): "
            f"p50 {us(c['total_p50'])} µs, p99 {us(c['total_p99'])} µs, p99.9 {us(c['total_p999'])} µs "
            f"(phase6 tag: {us(a['total_p50'])} / {us(a['total_p99'])} / {us(a['total_p999'])} µs). "
            f"The strategy stage costs {c['strategy_p50']:,} ns at p50 with the market-making logic "
            f"vs {a['strategy_p50']:,} ns for the Phase 6 strategy.",
            f"- Against the venue's 200 ms default outbound delay the software is "
            f"{100 * c['total_p999'] / 200e6:.4f}% of the path at p99.9 (and {100 * c['total_p999'] / 20e6:.3f}% "
            f"colocated).",
            f"- Measured on: {s['machine']}."]
    path = ROOT / 'Phase_7' / 'Phase7_Report.md'
    text = path.read_text()

    def put(k, body):
        nonlocal text
        text = re.sub(rf'(<!-- BEGIN:{k} -->).*?(<!-- END:{k} -->)',
                      lambda m: m.group(1) + '\n' + body.strip() + '\n' + m.group(2), text, flags=re.S)

    put('LATENCY', '\n'.join(t))
    put('BUDGET', '\n'.join(b))
    put('LATHEAD', '\n'.join(head))
    path.write_text(text)
    print('\n'.join(head + [''] + t + [''] + b))


if __name__ == '__main__':
    main()
