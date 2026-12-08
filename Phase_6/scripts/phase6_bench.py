"""Phase 6 tail-reduction log: p99.9 before/after, one change at a time.

Run from the repository root on the machine whose numbers go in the report:

    python3 Phase_6/scripts/phase6_bench.py

Builds the Phase 5 bot from the `phase5` git tag (the "before") and the current
bot, then replays the same busy tape through each step. Each step adds one
change to the one above:

  0  Phase 5 (tag phase5)                                         before
  1  + to_chars order encoder (no printf on the tx thread)        build change
  2  + replay I/O on raw fds (rx and tx no longer share a lock)   REPLAY_IO=fd
  3  + logger thread (no formatting / write(2) on the tx thread)  LOG_THREAD=1
  4  + spin-only idle wait when cores allow (no sched_yield)      IDLE_SPINS auto

Measured per step:
  * in-process tick-to-trade (gateway decode -> order handed to output) and its
    six stages, from --profile at 5k/s. One PROF line per order, ~4,400 per run,
    so PROF_RUNS runs (default 9) are pooled and the steps are interleaved run
    by run (drift lands on all steps alike). p50 / p99 / p99.9 / p99.99 / max,
    the single-run p99.9 range, and the share of orders slower than 20 µs.
  * the course lock-step harness (scripts/latency_replay.py), median of 3.
Results go to Phase_6/results/, the marked blocks of Phase_6/Phase6_Report.md
are filled. About 15 minutes; plug in the laptop and close other heavy apps.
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
OUT = ROOT / 'Phase_6' / 'results'
BUILD = ROOT / 'build_phase6_bench'
JOBS = str(os.cpu_count() or 4)
PROF_RUNS = int(os.environ.get('PROF_RUNS', '9'))
LOCK_RUNS = int(os.environ.get('LOCK_RUNS', '3'))
SLOW_NS = 20_000  # "hiccup" threshold for the share-of-slow-orders column
sys.path.insert(0, str(ROOT / 'scripts'))
from latency_replay import benchmark  # noqa: E402  (course harness)

NAMES = ['decode', 'in_hop', 'strategy', 'out_hop', 'send', 'total']


def sh(cmd, **kw):
    print('$', ' '.join(map(str, cmd)), flush=True)
    return subprocess.run(list(map(str, cmd)), check=True, text=True, **kw)


def build(src, dst, *flags):
    sh(['cmake', '-S', src, '-B', dst, '-DCMAKE_BUILD_TYPE=Release', *flags], stdout=subprocess.DEVNULL)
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
    p5, p6 = BUILD / 'phase5', BUILD / 'phase6'
    build(tag_source('phase5'), p5)
    build(CLIENT, p6)
    sh(['ctest', '--test-dir', p6, '--output-on-failure'], stdout=subprocess.DEVNULL)

    tape, raw = BUILD / 'busy.jsonl', BUILD / 'busy_raw.jsonl'
    sh([sys.executable, ROOT / 'Phase_2' / 'scripts' / 'make_tape.py', tape, '--n', '40000', '--symbols', '8'])
    snaps = []
    with open(tape) as f, open(raw, 'w') as g:
        for line in f:
            msg = json.loads(line)['msg']
            snaps.append(msg)
            g.write(json.dumps(msg, separators=(',', ':')) + '\n')

    # Same output before and after: the tail fixes must not change a single order.
    outs = []
    for bot, env in ((p5 / 'hft_bot', {}), (p6 / 'hft_bot', {})):
        with open(raw) as f:
            outs.append(subprocess.run([bot, '--replay'], stdin=f, capture_output=True, check=True,
                                       env=dict(os.environ, ORDER_QUOTA='0', **env)).stdout)
    s['same_output'] = outs[0] == outs[1]
    s['order_lines'] = sum(1 for l in outs[1].splitlines() if l.strip() != b'[]')

    old = dict(REPLAY_IO='stdio', LOG_THREAD='0', IDLE_SPINS='4096')
    steps = [
        ('0 Phase 5 (tag phase5)', p5 / 'hft_bot', dict(IDLE_SPINS='4096')),
        ('1 + to_chars encoder', p6 / 'hft_bot', dict(old)),
        ('2 + fd replay I/O', p6 / 'hft_bot', dict(old, REPLAY_IO='fd')),
        ('3 + logger thread', p6 / 'hft_bot', dict(old, REPLAY_IO='fd', LOG_THREAD='1')),
        ('4 + spin-only idle (auto)', p6 / 'hft_bot', dict(REPLAY_IO='fd', LOG_THREAD='1')),
    ]
    base_env = {k: v for k, v in os.environ.items() if k not in ('IDLE_SPINS', 'REPLAY_IO', 'LOG_THREAD')}
    base_env['ORDER_QUOTA'] = '6'

    results = [dict(step=label) for label, _, _ in steps]
    # Lock-step harness, LOCK_RUNS rounds per step, median.
    for row, (label, bot, extra) in zip(results, steps):
        saved = dict(os.environ)
        os.environ.clear()
        os.environ.update(base_env, **extra)
        try:
            rounds = [benchmark(iter(snaps), [str(bot), '--replay'], warmup=2000)['summary'] for _ in range(LOCK_RUNS)]
        finally:
            os.environ.clear()
            os.environ.update(saved)
        for k in ('p50', 'p99', 'p999'):
            row[f'lock_{k}'] = sorted(r[k] for r in rounds)[len(rounds) // 2]
        print(json.dumps({k: row[k] for k in ('step', 'lock_p50', 'lock_p999')}), flush=True)

    # In-process profile, pooled over PROF_RUNS interleaved runs.
    pooled = [[] for _ in steps]
    per_run = [[] for _ in steps]
    log = BUILD / 'prof.log'
    for run in range(PROF_RUNS):
        for k, (label, bot, extra) in enumerate(steps):
            subprocess.run([p6 / 'tape_driver', '--tape', raw, '--rate', '5000', '--warmup', '2000', '--stderr', log,
                            '--', bot, '--replay', '--profile'], capture_output=True, check=True,
                           env=dict(base_env, **extra, ORDER_QUOTA='0'))
            prof = [list(map(int, l.split()[1:])) for l in log.read_text().splitlines() if l.startswith('PROF ')]
            prof = prof[len(prof) // 20:]
            pooled[k] += prof
            per_run[k].append(pct([p[5] for p in prof], 99.9))
        print(f'profile run {run + 1}/{PROF_RUNS} done', flush=True)
    for k, row in enumerate(results):
        prof = pooled[k]
        for i, n in enumerate(NAMES):
            col = [p[i] for p in prof]
            for q, key in ((50, 'p50'), (99, 'p99'), (99.9, 'p999'), (99.99, 'p9999')):
                row[f'{n}_{key}'] = pct(col, q)
            row[f'{n}_max'] = max(col)
        row['samples'] = len(prof)
        row['slow_share'] = sum(1 for p in prof if p[5] > SLOW_NS) / len(prof)
        row['p999_runs'] = sorted(per_run[k])
    s['steps'] = results
    s['prof_runs'], s['lock_runs'] = PROF_RUNS, LOCK_RUNS
    (OUT / 'phase6_bench.json').write_text(json.dumps(s, indent=2) + '\n')
    fill_report(s)


def fmt(v, digits=2):
    return '—' if v is None else f'{v:,.{digits}f}'


def us(ns):
    return f'{ns / 1000:,.1f}'


def fill_report(s):
    st = s['steps']
    t1 = ['| Step | p50 µs | p99 µs | **p99.9 µs** | p99.99 µs | max µs | single-run p99.9 µs (min – med – max) '
          f'| orders > {SLOW_NS // 1000} µs | lock-step p99.9 µs |',
          '|---|---:|---:|---:|---:|---:|---:|---:|---:|']
    for r in st:
        runs = r['p999_runs']
        t1.append(f"| {r['step']} | {us(r['total_p50'])} | {us(r['total_p99'])} | **{us(r['total_p999'])}** | "
                  f"{us(r['total_p9999'])} | {us(r['total_max'])} | {us(runs[0])} – {us(runs[len(runs) // 2])} – "
                  f"{us(runs[-1])} | {r['slow_share'] * 100:.2f}% | {fmt(r['lock_p999'])} |")
    t2 = ['| Stage p50 / p99.9 (ns) | ' + ' | '.join(r['step'].split(' ', 1)[0] for r in st) + ' |',
          '|---|' + '---:|' * len(st)]
    for n, label in (('decode', 'gateway decode'), ('in_hop', 'in-ring hop'), ('strategy', 'strategy'),
                     ('out_hop', 'out-ring hop'), ('send', 'encode + hand-off'), ('total', 'total')):
        t2.append(f'| {label} | ' + ' | '.join(f"{r[f'{n}_p50']:,} / {r[f'{n}_p999']:,}" for r in st) + ' |')

    def change(a, b):
        return f'{(b - a) / a * 100:+.0f}%' if a else 'n/a'

    a, b = st[0], st[-1]
    head = [
        f"- **In-process tick-to-trade p99.9: {us(a['total_p999'])} → {us(b['total_p999'])} µs "
        f"({change(a['total_p999'], b['total_p999'])})**; p99.99 {us(a['total_p9999'])} → {us(b['total_p9999'])} µs; "
        f"p50 {us(a['total_p50'])} → {us(b['total_p50'])} µs.",
        f"- **Course lock-step harness p99.9:** {fmt(a['lock_p999'])} → {fmt(b['lock_p999'])} µs "
        f"({change(a['lock_p999'], b['lock_p999'])}).",
        f"- Orders slower than {SLOW_NS // 1000} µs: {a['slow_share'] * 100:.2f}% → {b['slow_share'] * 100:.2f}%.",
        f"- Each step pools {s['prof_runs']} interleaved runs (~{b['samples']:,} orders, so p99.9 rests on "
        f"~{b['samples'] // 1000} samples). Output identical before/after: "
        f"{'yes' if s['same_output'] else '**NO**'} ({s['order_lines']:,} order lines).",
    ]
    steps_txt = []
    for prev, cur in zip(st, st[1:]):
        steps_txt.append(f"- {cur['step']}: p99.9 {us(prev['total_p999'])} → {us(cur['total_p999'])} µs "
                         f"({change(prev['total_p999'], cur['total_p999'])}), out-ring hop p99.9 "
                         f"{prev['out_hop_p999']:,} → {cur['out_hop_p999']:,} ns, in-ring hop p99.9 "
                         f"{prev['in_hop_p999']:,} → {cur['in_hop_p999']:,} ns, encode+hand-off p50 "
                         f"{prev['send_p50']:,} → {cur['send_p50']:,} ns.")
    path = ROOT / 'Phase_6' / 'Phase6_Report.md'
    text = path.read_text()

    def put(key, body):
        nonlocal text
        text = re.sub(rf'(<!-- BEGIN:{key} -->).*?(<!-- END:{key} -->)',
                      lambda m: m.group(1) + '\n' + body.strip() + '\n' + m.group(2), text, flags=re.S)

    put('MACHINE', f"Measured on: {s['machine']}.")
    put('HEADLINE', '\n'.join(head))
    put('TAIL', '\n'.join(t1))
    put('STAGES', '\n'.join(t2))
    put('STEPWISE', '\n'.join(steps_txt))
    path.write_text(text)
    (OUT / 'summary.md').write_text('\n'.join(head + [''] + t1 + [''] + t2 + [''] + steps_txt) + '\n')
    print('\n'.join(head + [''] + t1 + [''] + t2 + [''] + steps_txt))
    print(f'filled {path}')


if __name__ == '__main__':
    main()
