# Performance history

One entry for every change that affects speed, newest first. Each entry gives the `make bench` medians
of 3 (one series per query) before and after, on the same machine, and the setup:

- Machine: Apple M5 Pro (18 cores, 48 GB), macOS, other work running (load average 4–7).
- DuckDB 2.0.0 (Python package), defaults `threads = 18`, `memory_limit = 38.3 GiB`;
  `cpt_max_evaluations = 0` (set by bench.sql).

Timings on a shared laptop vary by a few percent between runs; differences below about 5% are noise.

## 2026-12-20: radix sort for the l1 ranks

Before: a508a30 (main). After: the commit that adds this entry.

`l1_init` sorted (value, position) pairs with `qsort` to rank the values. An LSD radix sort over
order-preserving 64-bit keys does the same in 8 counting passes (fewer when a key byte is equal for
every value) and keeps the same tie order, since it is stable from position order. The ranking step
alone, n = 1e6: 0.106 s → 0.016 s (6.6×; 7× at 1e5 and 1e7). The l1 init as a whole, which also
builds the wavelet levels: 0.172 s → 0.081 s. Peak memory rises by 8 bytes per point during the init
(277 MB → 285 MB at 1e6 for Binseg; 285 MB for PELT, whose peak comes later, unchanged).

| case | before | after |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.008 s | 0.008 s |
| l2 PELT, 1e5, segments of 600 | 0.080 s | 0.080 s |
| l2 PELT, 1e6, segments of 600 | 0.797 s | 0.801 s |
| l2 PELT, 1e5, 3 changes | 2.226 s | 2.237 s |
| l1 PELT, 1e5, segments of 600 | 0.729 s | 0.709 s |
| l1 PELT, 1e6, segments of 600 | 9.144 s | 8.982 s |
| l1 PELT, 1e5, 3 changes | 8.480 s | 8.511 s |
| l2 Binseg, 1e6, 3 changes | 0.016 s | 0.016 s |
| l1 Binseg, 1e6, 3 changes | 0.676 s | 0.585 s |
| l2 CROPS, 1e5, segments of 600, β from 2 ln n to 20 ln n | 1.168 s | 1.182 s |

The init is 2% of l1 PELT's time, so PELT barely moves; Binseg, at 23% init, gains 13%.
