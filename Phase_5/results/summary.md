Machine: macOS-26.6.2-arm64-arm-64bit / arm / 14 logical CPUs (native flag: -march=native)

Decode micro-benchmark:
```
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 portable
sax+copy  p50_ns=2058.0 p99_ns=2493.5 frames_per_s=482566
fast      p50_ns=397.1 p99_ns=553.4 frames_per_s=2432221
fast-path fallbacks during the runs: 0
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 native LTO
sax+copy  p50_ns=2056.0 p99_ns=2511.1 frames_per_s=479695
fast      p50_ns=405.0 p99_ns=552.7 frames_per_s=2381513
fast-path fallbacks during the runs: 0
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 native LTO (no prefetch)
sax+copy  p50_ns=2076.8 p99_ns=2550.1 frames_per_s=475442
fast      p50_ns=405.6 p99_ns=571.0 frames_per_s=2372456
fast-path fallbacks during the runs: 0
```

SIMD price->tick pass:
```
simd_bench: 40000 snapshots, 18.2 levels each, kernel=neon, batch=64, median of 7 runs
price->tick scalar     p50_ns=57.3 per snapshot
price->tick simd       p50_ns=34.5 per snapshot
LocalBook::update      p50_ns=56.0 per snapshot
speedup 1.66x
simd_test (neon): 300000 random sides (98599 with a bad level) identical to scalar; LocalBook ok
```

| Step | Lock-step p50 µs | Lock-step p99.9 µs | In-process tick-to-trade p50 ns | p99.9 ns | Decode stage p50 ns |
|---|---:|---:|---:|---:|---:|
| 0 Phase 4 (tag phase4) | 27.58 | 42.50 | 3,583 | 40,083 | 2,667 |
| 1 + fast SIMD decoder | 25.42 | 43.33 | 1,542 | 1,478,792 | 583 |
| 2 + buffered logging | 25.83 | 41.54 | 1,542 | 33,000 | 583 |
| 3 + -O3 native LTO | 25.75 | 42.79 | 1,584 | 27,833 | 584 |
| 4 + pinning / QoS | 25.71 | 41.79 | 1,709 | 103,000 | 625 |

| Step | 20k/s p50 µs | 20k/s p99.9 µs | 40k/s achieved | 40k/s p50 µs | 40k/s p99.9 µs | 40k/s final lag µs | Flat-out /s |
|---|---:|---:|---:|---:|---:|---:|---:|
| 0 Phase 4 (tag phase4) | 32.50 | 58.79 | 39,917 | 22,077.29 | 45,383.79 | 1,996.29 | 41,502 |
| 1 + fast SIMD decoder | 29.54 | 59.71 | 40,000 | 33.79 | 163.79 | 33.88 | 51,361 |
| 2 + buffered logging | 31.17 | 104.29 | 39,999 | 692.71 | 3,692.71 | 37.96 | 49,500 |
| 3 + -O3 native LTO | 30.92 | 70.88 | 40,000 | 35.46 | 4,259.00 | 33.92 | 47,142 |
| 4 + pinning / QoS | 35.08 | 2,220.42 | 39,999 | 54.42 | 24,254.17 | 52.17 | 50,734 |

| Stage (ns, paced 5k/s) | 0 | 1 | 2 | 3 | 4 |
|---|---:|---:|---:|---:|---:|
| gateway decode p50 / p99.9 | 2,667 / 7,083 | 583 / 3,500 | 583 / 3,583 | 584 / 3,625 | 625 / 4,625 |
| in-ring hop p50 / p99.9 | 42 / 10,417 | 42 / 11,917 | 42 / 5,125 | 83 / 13,500 | 83 / 24,583 |
| strategy p50 / p99.9 | 167 / 750 | 167 / 1,709 | 167 / 875 | 167 / 917 | 208 / 4,292 |
| out-ring hop p50 / p99.9 | 83 / 14,166 | 84 / 1,476,542 | 84 / 31,000 | 84 / 15,375 | 84 / 101,625 |
| encode + send p50 / p99.9 | 541 / 5,417 | 542 / 6,333 | 542 / 9,791 | 542 / 11,083 | 584 / 13,125 |
| total p50 / p99.9 | 3,583 / 40,083 | 1,542 / 1,478,792 | 1,542 / 33,000 | 1,584 / 27,833 | 1,709 / 103,000 |
