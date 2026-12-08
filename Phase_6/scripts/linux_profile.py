"""Phase 6 Linux evidence: flame graph, page faults after warm-up, syscalls per hot thread.

    python3 Phase_6/scripts/linux_profile.py [--perf PERF] [--flamegraph DIR]

Linux only (perf, strace). Needs Brendan Gregg's FlameGraph scripts
(git clone https://github.com/brendangregg/FlameGraph; default ../FlameGraph).
Writes Phase_6/flamegraph/*.svg|png and Phase_6/results_linux/*.txt.

1. Flame graph: a frame-pointer build (-g -fno-omit-frame-pointer, -O3) replays
   the busy tape 15x flat out under `perf record -e cpu-clock --call-graph
   dwarf` (cpu-clock: cloud VMs do not expose hardware cycle counters). Two
   graphs each for the phase5 tag (before) and the current code (after):
   everything, and only stacks on the on_book path with the idle spin
   (cpu_relax) removed.
2. Page faults: `perf record -e page-faults` with stacks over a paced 5k/s run;
   counts faults in hft_bot / strategy after the first 2 s (startup excluded).
3. Syscalls per thread: `strace -f` over a flat-out replay, Phase 5 I/O
   (REPLAY_IO=stdio LOG_THREAD=0) vs Phase 6 defaults.
"""
import argparse
import collections
import io
import tarfile
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
CLIENT = ROOT / 'hft' / 'cpp_client'
BUILD = ROOT / 'build_phase6_prof'
FG_OUT = ROOT / 'Phase_6' / 'flamegraph'
RES = ROOT / 'Phase_6' / 'results_linux'


def run(cmd, **kw):
    print('$', ' '.join(map(str, cmd)), flush=True)
    return subprocess.run(list(map(str, cmd)), check=True, **kw)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--perf', default=shutil.which('perf') or 'perf')
    ap.add_argument('--flamegraph', default=str(ROOT.parent / 'FlameGraph'))
    a = ap.parse_args()
    FG_OUT.mkdir(parents=True, exist_ok=True)
    RES.mkdir(parents=True, exist_ok=True)
    fgdir = pathlib.Path(a.flamegraph)

    def fp_build(src, dst):
        run(['cmake', '-S', src, '-B', dst, '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_FLAGS=-g -fno-omit-frame-pointer'],
            stdout=subprocess.DEVNULL)
        run(['cmake', '--build', dst, '-j', str(os.cpu_count() or 2), '--target', 'hft_bot', 'strategy', 'tape_driver'],
            stdout=subprocess.DEVNULL)

    fp_build(CLIENT, BUILD)
    bot = BUILD / 'hft_bot'
    # The same frame-pointer build of the phase5 tag, for the "before" flame graph.
    p5src = BUILD / 'phase5_src'
    if not (p5src / 'hft' / 'cpp_client').exists():
        data = subprocess.run(['git', '-C', ROOT, 'archive', 'phase5', 'hft/cpp_client', 'include'],
                              capture_output=True, check=True).stdout
        tar = tarfile.open(fileobj=io.BytesIO(data))
        tar.extractall(p5src, **({'filter': 'data'} if hasattr(tarfile, 'data_filter') else {}))
    fp_build(p5src / 'hft' / 'cpp_client', BUILD / 'phase5')
    tape = BUILD / 'busy.jsonl'
    raw, raw15 = BUILD / 'raw.jsonl', BUILD / 'raw15.jsonl'
    run([sys.executable, ROOT / 'Phase_2' / 'scripts' / 'make_tape.py', tape, '--n', '40000', '--symbols', '8'],
        stdout=subprocess.DEVNULL)
    lines = [json.dumps(json.loads(l)['msg'], separators=(',', ':')) + '\n' for l in open(tape)]
    raw.write_text(''.join(lines))
    raw15.write_text(''.join(lines) * 15)
    env = dict(os.environ, ORDER_QUOTA='0')

    # 1. flame graphs: Phase 5 (before) and Phase 6 (after), same tape and method
    script = ''
    for which, b in (('before_phase5', BUILD / 'phase5' / 'hft_bot'), ('after_phase6', bot)):
        data = BUILD / f'cpu_{which}.data'
        with open(raw15) as f:
            run([a.perf, 'record', '-e', 'cpu-clock', '-F', '4999', '--call-graph', 'dwarf,16384', '-o', data, '--',
                 b, '--replay'], stdin=f, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        script = subprocess.run([a.perf, 'script', '-i', data], capture_output=True, text=True).stdout
        folded = subprocess.run(['perl', fgdir / 'stackcollapse-perf.pl'], input=script, capture_output=True,
                                text=True, check=True).stdout
        (RES / f'cpu_{which}.folded').write_text(folded)
        hot = '\n'.join(l for l in folded.splitlines()
                        if re.search(r'ingest|on_book|deliver|LocalBook|decode', l) and 'cpu_relax' not in l) + '\n'
        label = 'Phase 5 (before)' if which.startswith('before') else 'Phase 6 (after)'
        for name, body, title in (
                (f'flame_all_{which}', folded,
                 f'{label}: gateway (hft_bot) + strategy, flat-out replay, perf cpu-clock 4999 Hz'),
                (f'flame_onbook_{which}', hot,
                 f'{label}, on_book path only: gateway ingest/decode -> strategy on_book -> tx deliver '
                 '(idle spin removed)')):
            svg = subprocess.run(['perl', fgdir / 'flamegraph.pl', '--title', title, '--width', '1600'], input=body,
                                 capture_output=True, text=True, check=True).stdout
            (FG_OUT / f'{name}.svg').write_text(svg)
            if shutil.which('rsvg-convert'):
                run(['rsvg-convert', '-w', '1600', '-b', 'white', FG_OUT / f'{name}.svg', '-o', FG_OUT / f'{name}.png'])
    # top self time per thread
    per = collections.defaultdict(collections.Counter)
    tid_folded = subprocess.run(['perl', fgdir / 'stackcollapse-perf.pl', '--tid'], input=script,
                                capture_output=True, text=True, check=True).stdout
    for l in tid_folded.splitlines():
        stack, n = l.rsplit(' ', 1)
        fr = stack.split(';')
        per[fr[0]][fr[-1][:80]] += int(n)
    out = []
    for th, c in sorted(per.items(), key=lambda kv: -sum(kv[1].values()))[:4]:
        tot = sum(c.values())
        out.append(f'== {th}')
        out += [f'  {100 * n / tot:5.1f}%  {f}' for f, n in c.most_common(8)]
    (RES / 'top_self_per_thread.txt').write_text('\n'.join(out) + '\n')
    print('\n'.join(out))

    # 2. page faults after warm-up
    pf = BUILD / 'pf.data'
    run([a.perf, 'record', '-e', 'page-faults', '-c', '1', '-g', '-o', pf, '--', BUILD / 'tape_driver', '--tape', raw,
         '--rate', '5000', '--warmup', '2000', '--stderr', '/dev/null', '--', bot, '--replay', '--profile'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    txt = subprocess.run([a.perf, 'script', '-i', pf, '-F', 'comm,tid,time,ip,sym'], capture_output=True, text=True).stdout
    ev = []
    for block in txt.split('\n\n'):
        head, *stack = (block.strip().split('\n') or [''])
        m = re.match(r'\s*(\S+)\s+(\d+)\s+([\d.]+):', head)
        if m:
            ev.append((m.group(1), float(m.group(3)), ' <- '.join(x.strip().split(None, 1)[-1] for x in stack[:3])))
    t0 = min(e[1] for e in ev)
    late = [e for e in ev if e[1] - t0 > 2.0 and e[0] in ('hft_bot', 'strategy')]
    c = collections.Counter((e[0], e[2]) for e in late)
    pf_txt = [f'page faults, whole run (all processes incl. driver and startup): {len(ev)}',
              f'page faults in hft_bot/strategy after the first 2 s: {len(late)}']
    pf_txt += [f'  {n}  {k[0]}: {k[1]}' for k, n in c.most_common(10)]
    (RES / 'page_faults.txt').write_text('\n'.join(pf_txt) + '\n')
    print('\n'.join(pf_txt))

    # 3. syscalls per thread, Phase 5 I/O vs Phase 6
    rows = []
    for label, extra in (('Phase 5 I/O (REPLAY_IO=stdio LOG_THREAD=0 IDLE_SPINS=4096)',
                          dict(REPLAY_IO='stdio', LOG_THREAD='0', IDLE_SPINS='4096')),
                         ('Phase 6 (defaults; IDLE_SPINS=4096 kept so only the I/O differs)', dict(IDLE_SPINS='4096'))):
        st = BUILD / 'strace.txt'
        with open(raw) as f:
            run(['strace', '-f', '-qq', '-o', st, '-e', 'trace=write,sched_yield,futex,read,clock_nanosleep',
                 bot, '--replay', '--profile'], stdin=f, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                env=dict(env, **extra))
        cnt = collections.Counter()
        for l in open(st):
            m = re.match(r'(\d+)\s+(\w+)\(', l)
            if m:
                cnt[(int(m.group(1)), m.group(2))] += 1
        rows.append(f'== {label}')
        for t in sorted({t for t, _ in cnt}):
            row = {k: n for (tt, k), n in cnt.items() if tt == t}
            if sum(row.values()) > 20:
                rows.append(f'  tid {t}: ' + ', '.join(f'{k}={n}' for k, n in sorted(row.items(), key=lambda x: -x[1])))
    (RES / 'syscalls_per_thread.txt').write_text('\n'.join(rows) + '\n')
    print('\n'.join(rows))


if __name__ == '__main__':
    main()
