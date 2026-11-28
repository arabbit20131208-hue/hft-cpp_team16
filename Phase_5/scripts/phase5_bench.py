"""Phase 5 optimization log: measure each change on its own, cumulatively.

Run from the repository root on the machine whose numbers go in the report:

    python3 Phase_5/scripts/phase5_bench.py

It builds the Phase 4 bot from the `phase4` git tag (the baseline) and the
current bot twice (portable -O3, and -O3 -march/-mcpu=native -flto), then runs
the same busy tape through each step, adding one optimization at a time:

  0  Phase 4 (tag phase4)                          baseline
  1  + fast SIMD decoder into the shm slot         FAST_DECODE=1 (portable build)
  2  + buffered LAT/PROF logging                   LOG_IMMEDIATE=0
  3  + -O3 -march=native -flto                     native build
  4  + thread pinning / QoS                        PIN=1 (Linux: cores; macOS: QoS)

Per step: course lock-step harness p50/p99.9 (median of 3), paced open-loop runs
(tape_driver) at 20k/s and 40k/s and flat out (median of LOAD_RUNS=3), and a
per-stage breakdown (--profile) at 5k/s pooled over PROF_RUNS=7 interleaved runs.
Plus the decode micro-benchmark in three builds, and the SIMD (AVX2 / NEON)
price->tick pass vs its scalar version (simd_bench, simd_test). Results go to
Phase_5/results/ and the marked blocks of Phase_5/Phase5_Report.md are filled.
Takes about 20-25 minutes; close other heavy apps first.
"""
import json
import os
import pathlib
import platform
import re
import subprocess
import sys
import tarfile
import io

ROOT = pathlib.Path(__file__).resolve().parents[2]
CLIENT = ROOT / 'hft' / 'cpp_client'
OUT = ROOT / 'Phase_5' / 'results'
BUILD = ROOT / 'build_phase5_bench'
JOBS = str(os.cpu_count() or 4)
RATES = [int(r) for r in os.environ.get('RATES', '20000,40000,0').split(',')]
PROF_RUNS = int(os.environ.get('PROF_RUNS', '7'))   # profiled runs per step, samples pooled
LOAD_RUNS = int(os.environ.get('LOAD_RUNS', '3'))   # open-loop runs per rate, median
sys.path.insert(0, str(ROOT / 'scripts'))
from latency_replay import benchmark, percentile  # noqa: E402  (course harness)


def sh(cmd, **kw):
    print('$', ' '.join(map(str, cmd)), flush=True)
    return subprocess.run(list(map(str, cmd)), check=True, text=True, **kw)


def build(src, dst, *flags):
    sh(['cmake', '-S', src, '-B', dst, '-DCMAKE_BUILD_TYPE=Release', *flags], stdout=subprocess.DEVNULL)
    sh(['cmake', '--build', dst, '-j', JOBS], stdout=subprocess.DEVNULL)


def tag(line, key):
    m = re.search(rf'{re.escape(key)}=([-\d.]+)', line)
    return float(m.group(1)) if m else None


def pct(xs, q):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(q / 100 * len(xs)))] if xs else 0


def phase4_source():
    """Extract hft/cpp_client + include/ at tag phase4 (needs `git fetch --tags`)."""
    dst = BUILD / 'phase4_src'
    if (dst / 'hft' / 'cpp_client' / 'CMakeLists.txt').exists():
        return dst / 'hft' / 'cpp_client'
    data = subprocess.run(['git', '-C', ROOT, 'archive', 'phase4', 'hft/cpp_client', 'include'],
                          capture_output=True, check=True).stdout
    tar = tarfile.open(fileobj=io.BytesIO(data))
    if hasattr(tarfile, 'data_filter'):
        tar.extractall(dst, filter='data')
    else:
        tar.extractall(dst)
    return dst / 'hft' / 'cpp_client'


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    s = dict(machine=f'{platform.platform()} / {platform.processor() or platform.machine()} / '
                     f'{os.cpu_count()} logical CPUs')

    # ── builds ────────────────────────────────────────────────────────────
    p4, port, nat = BUILD / 'phase4', BUILD / 'portable', BUILD / 'native'
    build(phase4_source(), p4)
    build(CLIENT, port, '-DHFT_NATIVE=OFF', '-DHFT_LTO=OFF')
    build(CLIENT, nat)
    sh(['ctest', '--test-dir', nat, '--output-on-failure'], stdout=subprocess.DEVNULL)
    s['ctest'] = 'native build: all tests passed'
    cache = (nat / 'CMakeCache.txt').read_text()
    s['native_flag'] = (re.search(r'HFT_HAS_MARCH_NATIVE:INTERNAL=1', cache) and '-march=native') or \
                       (re.search(r'HFT_HAS_MCPU_NATIVE:INTERNAL=1', cache) and '-mcpu=native') or 'none'

    # ── tape ──────────────────────────────────────────────────────────────
    tape, raw = BUILD / 'busy.jsonl', BUILD / 'busy_raw.jsonl'
    sh([sys.executable, ROOT / 'Phase_2' / 'scripts' / 'make_tape.py', tape, '--n', '40000', '--symbols', '8'])
    snaps = []
    with open(tape) as f, open(raw, 'w') as g:
        for line in f:
            msg = json.loads(line)['msg']
            snaps.append(msg)
            g.write(json.dumps(msg, separators=(',', ':')) + '\n')

    # ── decode micro-benchmark ────────────────────────────────────────────
    dec = []
    for variant in ('portable', 'native', 'noprefetch'):
        r = sh([nat / f'decode_bench_{variant}', tape], capture_output=True)
        dec += [l for l in r.stdout.splitlines() if l.startswith(('decode_bench', 'sax+copy', 'fast'))]
    (OUT / 'decode_bench.txt').write_text('\n'.join(dec) + '\n')
    s['decode_bench'] = dec
    r = sh([nat / 'simd_bench', tape], capture_output=True)
    s['simd_bench'] = [l for l in r.stdout.splitlines() if l.strip()]
    (OUT / 'simd_bench.txt').write_text(r.stdout)
    r = sh([nat / 'simd_test'], capture_output=True)
    s['simd_test'] = r.stdout.strip()

    # ── cumulative steps ──────────────────────────────────────────────────
    base_env = dict(os.environ, ORDER_QUOTA='6')
    steps = [
        ('0 Phase 4 (tag phase4)', p4 / 'hft_bot', {}),
        ('1 + fast SIMD decoder', port / 'hft_bot', dict(FAST_DECODE='1', LOG_IMMEDIATE='1', PIN='0')),
        ('2 + buffered logging', port / 'hft_bot', dict(FAST_DECODE='1', LOG_IMMEDIATE='0', PIN='0')),
        ('3 + -O3 native LTO', nat / 'hft_bot', dict(FAST_DECODE='1', LOG_IMMEDIATE='0', PIN='0')),
        ('4 + pinning / QoS', nat / 'hft_bot', dict(FAST_DECODE='1', LOG_IMMEDIATE='0', PIN='1')),
    ]
    if platform.system() == 'Linux' and (os.cpu_count() or 0) >= 4:
        n = os.cpu_count()
        steps[4][2].update(STRATEGY_CORE=str(n - 1), GATEWAY_TX_CORE=str(n - 2), GATEWAY_RX_CORE=str(n - 3))

    results = []
    for label, bot, extra in steps:
        env = dict(base_env, **extra)
        row = dict(step=label)
        # lock-step (course harness), 3 rounds, median
        old = dict(os.environ)
        os.environ.update(env)
        try:
            rounds = [benchmark(iter(snaps), [str(bot), '--replay'], warmup=2000)['summary'] for _ in range(3)]
        finally:
            os.environ.clear()
            os.environ.update(old)
        for k in ('p50', 'p99', 'p999'):
            row[f'lock_{k}'] = sorted(r[k] for r in rounds)[1]
        # paced open loop, LOAD_RUNS runs per rate, median of each figure
        for rate in RATES:
            lines = [subprocess.run([nat / 'tape_driver', '--tape', raw, '--rate', str(rate), '--warmup', '2000',
                                     '--', bot, '--replay'], capture_output=True, text=True, check=True,
                                    env=env).stdout.strip() for _ in range(LOAD_RUNS)]
            key = 'flat' if rate == 0 else f'{rate // 1000}k'
            for name, k in (('achieved', 'achieved'), ('p50', 'p50'), ('p999', 'p99.9'), ('lag', 'final_lag')):
                vals = sorted(v for v in (tag(l, k) for l in lines) if v is not None)
                row[f'{key}_{name}'] = vals[len(vals) // 2] if vals else None
        print(json.dumps(row), flush=True)
        results.append(row)

    # Per-stage, in-process (gateway decode -> order handed to output), paced 5k/s.
    # One PROF line per order (~4,400 per run), so one run's p99.9 rests on ~4
    # samples. We pool PROF_RUNS runs per step (p99.9 then rests on ~30) and
    # interleave the steps run by run, so drift (heat, background load) is spread
    # over all steps instead of landing on one.
    names = ['decode', 'in_hop', 'strategy', 'out_hop', 'send', 'total']
    pooled = [[] for _ in steps]
    per_run = [[] for _ in steps]
    log = BUILD / 'prof.log'
    for run in range(PROF_RUNS):
        for k, (label, bot, extra) in enumerate(steps):
            subprocess.run([nat / 'tape_driver', '--tape', raw, '--rate', '5000', '--warmup', '2000', '--stderr',
                            log, '--', bot, '--replay', '--profile'], capture_output=True, text=True, check=True,
                           env=dict(base_env, **extra, ORDER_QUOTA='0'))
            prof = [list(map(int, l.split()[1:])) for l in log.read_text().splitlines() if l.startswith('PROF ')]
            prof = prof[len(prof) // 20:]
            pooled[k] += prof
            per_run[k].append(pct([p[5] for p in prof], 99.9))
        print(f'profile run {run + 1}/{PROF_RUNS} done', flush=True)
    for k, row in enumerate(results):
        prof = pooled[k]
        for i, n in enumerate(names):
            row[f'st_{n}_p50'] = pct([p[i] for p in prof], 50)
            row[f'st_{n}_p999'] = pct([p[i] for p in prof], 99.9)
        row['st_samples'] = len(prof)
        row['st_total_p999_runs'] = sorted(per_run[k])
        print(json.dumps({x: row[x] for x in ('step', 'st_total_p50', 'st_total_p999', 'st_samples')}), flush=True)
    s['prof_runs'], s['load_runs'] = PROF_RUNS, LOAD_RUNS
    s['steps'] = results
    (OUT / 'phase5_bench.json').write_text(json.dumps(s, indent=2) + '\n')
    write_summary(s)
    fill_report(s)


def fmt(v, digits=2):
    return '—' if v is None else f'{v:,.{digits}f}'


def tables(s):
    st = s['steps']
    t1 = ['| Step | Lock-step p50 µs | Lock-step p99.9 µs | In-process tick-to-trade p50 ns | p99.9 ns (pooled) | '
          'p99.9 ns, single runs (min – median – max) | Decode stage p50 ns |',
          '|---|---:|---:|---:|---:|---:|---:|']
    for r in st:
        runs = r['st_total_p999_runs']
        t1.append(f"| {r['step']} | {fmt(r['lock_p50'])} | {fmt(r['lock_p999'])} | {r['st_total_p50']:,} | "
                  f"{r['st_total_p999']:,} | {runs[0]:,} – {runs[len(runs) // 2]:,} – {runs[-1]:,} | "
                  f"{r['st_decode_p50']:,} |")
    t2 = ['| Step | 20k/s p50 µs | 20k/s p99.9 µs | 40k/s achieved | 40k/s p50 µs | 40k/s p99.9 µs | 40k/s final lag µs | Flat-out /s |',
          '|---|---:|---:|---:|---:|---:|---:|---:|']
    for r in st:
        t2.append(f"| {r['step']} | {fmt(r.get('20k_p50'))} | {fmt(r.get('20k_p999'))} | {fmt(r.get('40k_achieved'), 0)} | "
                  f"{fmt(r.get('40k_p50'))} | {fmt(r.get('40k_p999'))} | {fmt(r.get('40k_lag'))} | {fmt(r.get('flat_achieved'), 0)} |")
    t3 = ['| Stage (ns, paced 5k/s) | ' + ' | '.join(r['step'].split(' ', 1)[0] for r in st) + ' |',
          '|---|' + '---:|' * len(st)]
    for n, label in (('decode', 'gateway decode'), ('in_hop', 'in-ring hop'), ('strategy', 'strategy'),
                     ('out_hop', 'out-ring hop'), ('send', 'encode + send'), ('total', 'total')):
        t3.append(f'| {label} p50 / p99.9 | ' + ' | '.join(f"{r[f'st_{n}_p50']:,} / {r[f'st_{n}_p999']:,}" for r in st) + ' |')
    return '\n'.join(t1), '\n'.join(t2), '\n'.join(t3)


def write_summary(s):
    t1, t2, t3 = tables(s)
    md = [f"Machine: {s['machine']} (native flag: {s['native_flag']})", '', 'Decode micro-benchmark:', '```',
          *s['decode_bench'], '```', '', 'SIMD price->tick pass:', '```', *s['simd_bench'], s['simd_test'], '```',
          '', t1, '', t2, '', t3]
    (OUT / 'summary.md').write_text('\n'.join(md) + '\n')
    print('\n'.join(md))


def fill_report(s):
    path = ROOT / 'Phase_5' / 'Phase5_Report.md'
    text = path.read_text()

    def put(key, body):
        nonlocal text
        text = re.sub(rf'(<!-- BEGIN:{key} -->).*?(<!-- END:{key} -->)',
                      lambda m: m.group(1) + '\n' + body.strip() + '\n' + m.group(2), text, flags=re.S)

    t1, t2, t3 = tables(s)
    put('MACHINE', f"Measured on: {s['machine']}; native flag `{s['native_flag']}`.")
    put('DECODE', '```\n' + '\n'.join(s['decode_bench']) + '\n```')
    put('SIMD', '```\n' + '\n'.join(s['simd_bench']) + '\n' + s['simd_test'] + '\n```')
    put('STEPS_E2E', t1)
    put('STEPS_LOAD', t2)
    put('STEPS_STAGES', t3)
    st = s['steps']
    first, last = st[0], st[-1]

    def change(a, b):
        return f'{(b - a) / a * 100:+.0f}%' if a else 'n/a'

    lines = [
        f"- **In-process tick-to-trade** (gateway decode → order handed to output, 5k/s): p50 "
        f"{first['st_total_p50']:,} → {last['st_total_p50']:,} ns ({change(first['st_total_p50'], last['st_total_p50'])}), "
        f"p99.9 {first['st_total_p999']:,} → {last['st_total_p999']:,} ns ({change(first['st_total_p999'], last['st_total_p999'])}).",
        f"- **Decode stage** p50 {first['st_decode_p50']:,} → {last['st_decode_p50']:,} ns "
        f"({change(first['st_decode_p50'], last['st_decode_p50'])}).",
        f"- **Lock-step harness** (includes Python pipe I/O): p50 {fmt(first['lock_p50'])} → {fmt(last['lock_p50'])} µs, "
        f"p99.9 {fmt(first['lock_p999'])} → {fmt(last['lock_p999'])} µs.",
    ]
    best = min(st[1:], key=lambda r: r['st_total_p999'])
    lines.append(f"- **Samples:** in-process figures pool {s['prof_runs']} interleaved runs per step "
                 f"(~{last['st_samples']:,} orders, so p99.9 rests on ~{last['st_samples'] // 1000} samples); "
                 f"single-run p99.9 ranges are in §3.2. Lowest p99.9 of the Phase 5 steps: "
                 f"{best['step']} ({best['st_total_p999']:,} ns).")
    a, b = st[3], st[4]
    lines.append(f"- **Pinning / QoS** (step 3 → 4, same build): in-process p99.9 {a['st_total_p999']:,} → "
                 f"{b['st_total_p999']:,} ns ({change(a['st_total_p999'], b['st_total_p999'])}), "
                 f"p50 {a['st_total_p50']:,} → {b['st_total_p50']:,} ns.")
    if first.get('flat_achieved') and last.get('flat_achieved'):
        lines.append(f"- **Flat-out throughput:** {first['flat_achieved']:,.0f} → {last['flat_achieved']:,.0f} snapshots/s "
                     f"({last['flat_achieved'] / first['flat_achieved']:.2f}x).")
    if (os.cpu_count() or 0) < 6:
        lines.append(f"- **Caveat:** {os.cpu_count()} logical CPUs is fewer than the busy threads (gateway rx/tx, "
                     "strategy, tape driver); stage timings include OS rescheduling and are not representative.")
    put('HEADLINE', '\n'.join(lines))
    path.write_text(text)
    print(f'filled {path}')


if __name__ == '__main__':
    main()
