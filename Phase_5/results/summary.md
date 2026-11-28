Machine: macOS-26.6.2-arm64-arm-64bit / arm / 14 logical CPUs (native flag: -march=native)

Decode micro-benchmark:
```
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 portable
sax+copy  p50_ns=1963.5 p99_ns=2569.0 frames_per_s=489658
fast      p50_ns=393.9 p99_ns=558.6 frames_per_s=2463124
fast-path fallbacks during the runs: 0
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 native LTO
sax+copy  p50_ns=2071.6 p99_ns=2496.8 frames_per_s=477849
fast      p50_ns=404.9 p99_ns=573.6 frames_per_s=2374445
fast-path fallbacks during the runs: 0
decode_bench: 40000 frames, avg 394 bytes, batch=64, median of 7 runs, build=-O3 native LTO (no prefetch)
sax+copy  p50_ns=2065.8 p99_ns=2475.3 frames_per_s=479244
fast      p50_ns=408.2 p99_ns=567.7 frames_per_s=2363112
fast-path fallbacks during the runs: 0
```

SIMD price->tick pass:
```
simd_bench: 40000 snapshots, 18.2 levels each, kernel=neon, batch=64, median of 7 runs
price->tick scalar     p50_ns=87.2 per snapshot
price->tick simd       p50_ns=52.1 per snapshot
LocalBook::update      p50_ns=67.7 per snapshot
speedup 1.67x
simd_test (neon): 300000 random sides (98599 with a bad level) identical to scalar; LocalBook ok
```

| Step | Lock-step p50 µs | Lock-step p99.9 µs | In-process tick-to-trade p50 ns | p99.9 ns (pooled) | p99.9 ns, single runs (min – median – max) | Decode stage p50 ns |
|---|---:|---:|---:|---:|---:|---:|
| 0 Phase 4 (tag phase4) | 28.17 | 77.88 | 3,750 | 42,250 | 27,875 – 31,750 – 1,261,917 | 2,709 |
| 1 + fast SIMD decoder | 25.04 | 38.42 | 1,584 | 49,583 | 29,166 – 48,250 – 616,625 | 583 |
| 2 + buffered logging | 25.04 | 44.29 | 1,583 | 821,459 | 22,416 – 37,833 – 3,130,458 | 583 |
| 3 + -O3 native LTO | 25.58 | 39.42 | 1,625 | 39,750 | 25,000 – 28,625 – 671,500 | 584 |
| 4 + pinning / QoS | 24.96 | 49.42 | 1,584 | 41,875 | 21,459 – 31,000 – 7,911,500 | 584 |

| Step | 20k/s p50 µs | 20k/s p99.9 µs | 40k/s achieved | 40k/s p50 µs | 40k/s p99.9 µs | 40k/s final lag µs | Flat-out /s |
|---|---:|---:|---:|---:|---:|---:|---:|
| 0 Phase 4 (tag phase4) | 33.08 | 79.67 | 39,861 | 4,233.33 | 13,712.08 | 3,342.67 | 45,718 |
| 1 + fast SIMD decoder | 30.33 | 66.04 | 40,000 | 815.67 | 12,494.04 | 29.38 | 50,221 |
| 2 + buffered logging | 30.25 | 68.17 | 39,988 | 4,480.79 | 20,771.75 | 298.38 | 50,031 |
| 3 + -O3 native LTO | 31.25 | 62.83 | 39,999 | 38.46 | 9,918.67 | 37.46 | 48,931 |
| 4 + pinning / QoS | 30.38 | 71.54 | 39,997 | 993.71 | 4,825.75 | 95.83 | 51,310 |

| Stage (ns, paced 5k/s) | 0 | 1 | 2 | 3 | 4 |
|---|---:|---:|---:|---:|---:|
| gateway decode p50 / p99.9 | 2,709 / 9,167 | 583 / 3,625 | 583 / 3,625 | 584 / 3,666 | 584 / 3,708 |
| in-ring hop p50 / p99.9 | 42 / 13,875 | 83 / 18,500 | 83 / 23,917 | 83 / 18,834 | 83 / 16,959 |
| strategy p50 / p99.9 | 208 / 3,292 | 167 / 3,375 | 167 / 3,167 | 208 / 3,334 | 167 / 3,167 |
| out-ring hop p50 / p99.9 | 84 / 22,833 | 84 / 24,958 | 84 / 28,833 | 84 / 21,541 | 84 / 22,083 |
| encode + send p50 / p99.9 | 542 / 11,208 | 542 / 11,083 | 542 / 9,542 | 542 / 11,792 | 542 / 10,459 |
| total p50 / p99.9 | 3,750 / 42,250 | 1,584 / 49,583 | 1,583 / 821,459 | 1,625 / 39,750 | 1,584 / 41,875 |
