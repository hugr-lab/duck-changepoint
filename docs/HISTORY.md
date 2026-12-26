# Performance history

One entry for every change that affects speed, newest first. Each entry gives the `make bench` medians
of 3 (one series per query) before and after, on the same machine, and the setup:

- Machine: Apple M5 Pro (18 cores, 48 GB), macOS, other work running (load average 3–7).
- DuckDB 2.0.0 (Python package), defaults `threads = 18`, `memory_limit = 38.3 GiB`;
  `cpt_max_evaluations = 0` (set by bench.sql).

Timings on a shared laptop vary by a few percent between runs; differences below about 5% are noise.

## 2026-12-26: DuckDB 2.0.1

Not a change to the extension: `main` moves from DuckDB 2.0.0 to 2.0.1, the version the community
pipeline builds. `make bench`, median of 3, two rounds alternating between the versions (load average
3–7). Every row is within noise; the one outlier (l1 PELT 1e6, 10.7 s in round 2) reran at 7.23 s
(2.0.0) and 7.30 s (2.0.1), medians of three alternating runs. Peak memory of one call, 1e6 points: the
same on both (l2 PELT about 22 MB above the series, l1 PELT about 260 MB).

| case | 2.0.0 (rounds 1 / 2) | 2.0.1 (rounds 1 / 2) |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.008 s / 0.008 s | 0.008 s / 0.008 s |
| l2 PELT, 1e5, segments of 600 | 0.079 s / 0.078 s | 0.079 s / 0.079 s |
| l2 PELT, 1e6, segments of 600 | 0.809 s / 0.809 s | 0.807 s / 0.809 s |
| l2 PELT, 1e5, 3 changes | 2.225 s / 2.225 s | 2.262 s / 2.231 s |
| l1 PELT, 1e5, segments of 600 | 0.567 s / 0.527 s | 0.534 s / 0.584 s |
| l1 PELT, 1e6, segments of 600 | 7.300 s / 7.287 s | 7.278 s / 10.701 s |
| l1 PELT, 1e5, 3 changes | 5.236 s / 5.163 s | 5.237 s / 5.466 s |
| l2 FPOP, 1e5, segments of 600 | 0.007 s / 0.007 s | 0.007 s / 0.007 s |
| l2 FPOP, 1e6, segments of 600 | 0.066 s / 0.066 s | 0.065 s / 0.067 s |
| l2 FPOP, 1e5, 3 changes | 0.008 s / 0.008 s | 0.008 s / 0.009 s |
| l2 FPOP, 1e6, 3 changes | 0.090 s / 0.091 s | 0.090 s / 0.099 s |
| l2 Binseg, 1e6, 3 changes | 0.016 s / 0.016 s | 0.016 s / 0.017 s |
| l1 Binseg, 1e6, 3 changes | 0.383 s / 0.382 s | 0.378 s / 0.446 s |
| l2 Binseg, 1e5, penalty 0 (one segment per point) | 0.033 s / 0.031 s | 0.031 s / 0.033 s |
| l1 Binseg, 1e5, penalty 0 (one segment per point) | 0.349 s / 0.285 s | 0.272 s / 0.287 s |
| l2 Dynp, 1e4, 3 change points | 0.219 s / 0.212 s | 0.212 s / 0.213 s |
| l1 Dynp, 1e4, 3 change points | 2.632 s / 2.658 s | 2.615 s / 2.685 s |
| l2 CROPS, 1e5, segments of 600, penalties 2 ln n to 20 ln n | 1.169 s / 1.170 s | 1.179 s / 1.231 s |
| l1 CROPS, 1e4, segments of 600, penalties 2 ln n to 20 ln n | 0.252 s / 0.249 s | 0.266 s / 0.251 s |

## 2026-12-24: cpt_fpop, functional pruning for l2 and poisson

A new function, not a change to an existing one: `cpt_pelt` and every other row are unchanged. FPOP
returns PELT's segmentation (min_size 1) with PELT's cost evaluations, and prunes inside long segments
(docs/algorithms.md). Four bench rows, against the l2 PELT rows of the same run (load average 4–7):

| case | l2 PELT | l2 FPOP |
|---|---|---|
| 1e5, segments of 600 | 0.078 s | 0.007 s |
| 1e6, segments of 600 | 0.788 s | 0.066 s |
| 1e5, 3 changes | 3.315 s | 0.008 s |
| 1e6, 3 changes | (O(n²), minutes) | 0.094 s |

Core only, quiet machine: poisson 1e5 with 3 changes 5.09 s (PELT) against 0.10 s, with a change every
600 points 0.32 s against 0.10 s. A first version kept one interval per candidate (the intersection of
its level sets) instead of pieces; it kept about 30 times more candidates (l2 1e5, 3 changes: 0.13 s)
and was slower than PELT for poisson with frequent changes.
## 2026-12-24: Binseg picks the next split from a heap

Before: 51ad585 (#28). After: the commit that adds this entry.

Binseg chose each split by scanning every segment for the largest gain, so K splits cost O(K²) on
top of the cost evaluations: with a low penalty, 1e5 points split into 1e5 segments took 17 s, nearly
all of it in that scan. The splittable segments now sit in a max-heap ordered by gain, then by start,
which gives the same choice as the leftmost-first scan, ties included (test_core compares every result
with the old scan, with tie-heavy series). Segments are appended rather than inserted in position
order, and the ends are sorted once at the end. The heap holds one index per segment, 8 bytes per
point at most. Binseg now charges `cpt_budget` one unit per split instead of one per segment, so a
low-penalty run on a long series reaches the work limit later than with #28.

Core-only runs, median of 3: l2 1e5 at penalty 0, 8.29 → 0.127 s; l2 3e5, 63.5 → 0.75 s; l1 1e5,
8.40 → 1.48 s. Few splits (penalty 30, or 3 change points on 1e6) are unchanged. The bench gains two
rows, Binseg at penalty 0.

Both runs below were taken one after the other on a busy machine (load average 30–60, against 3–7 for
the other entries), so every row is about twice as slow as in those entries; compare the columns with
each other only. The other rows run code this change does not touch; their differences, up to 18%
(l1 Dynp), come from the load.

| case | before | after |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.017 s | 0.017 s |
| l2 PELT, 1e5, segments of 600 | 0.207 s | 0.136 s |
| l2 PELT, 1e6, segments of 600 | 1.851 s | 1.520 s |
| l2 PELT, 1e5, 3 changes | 4.636 s | 4.311 s |
| l1 PELT, 1e5, segments of 600 | 1.087 s | 1.135 s |
| l1 PELT, 1e6, segments of 600 | 16.769 s | 16.214 s |
| l1 PELT, 1e5, 3 changes | 13.141 s | 13.077 s |
| l2 Binseg, 1e6, 3 changes | 0.036 s | 0.029 s |
| l1 Binseg, 1e6, 3 changes | 1.093 s | 1.001 s |
| l2 Binseg, 1e5, penalty 0 (one segment per point) | 17.360 s | 0.065 s |
| l1 Binseg, 1e5, penalty 0 (one segment per point) | 15.773 s | 1.258 s |
| l2 Dynp, 1e4, 3 change points | 0.413 s | 0.416 s |
| l1 Dynp, 1e4, 3 change points | 6.798 s | 8.025 s |
| l2 CROPS, 1e5, segments of 600, β from 2 ln n to 20 ln n | 2.182 s | 2.355 s |
| l1 CROPS, 1e4, segments of 600, β from 2 ln n to 20 ln n | 0.529 s | 0.509 s |

## 2026-12-20: CROPS shares cost evaluations between its two pending PELT runs (l1)

Before: 7f464ff (#14's branch). After: the commit that adds this entry.

CROPS runs PELT once per penalty it visits, 31 times for l1 on 1e5 points, and runs at nearby
penalties keep nearly the same candidates. Sampled every 100 steps, evaluating the union of the
candidate sets instead of each set separately would need 1.8× fewer evaluations for pairs of runs,
and 21× fewer for all 31 runs at once. The search is depth first, and a run needs its parent's
result, so the runs that can share are the two halves just pushed. For costs with a batch form (l1),
those two go through one sweep (`pelt_many`), and the search uses the results in its own order. The
runs and results are unchanged (test_core compares them bit for bit with the sequential search). l2,
normal and poisson keep one run at a time: for them the union costs more than it saves (l2 CROPS was
30% slower shared). Sweeps of up to 4 or 8 runs gave the same times as 2, since the depth-first search
never has more than two runs pending. Sharing the workspace allocator made l2 PELT 10% slower until it
was forced inline.

Core-only runs, old and new alternating, median of 3: l1 CROPS 1e5, β from 2 ln n to 20 ln n,
31 runs: 28.70 → 20.60 s (−28%), peak memory 28 → 32 MB (one more PELT workspace and the shared
arrays, 72 bytes per point). l2 CROPS 1e5: 1.158 → 1.157 s; PELT unchanged. The new l1 CROPS bench
row (1e4, 5 segmentations, few pairs to share) gains 5%.

| case | before | after |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.008 s | 0.008 s |
| l2 PELT, 1e5, segments of 600 | 0.077 s | 0.078 s |
| l2 PELT, 1e6, segments of 600 | 0.786 s | 0.790 s |
| l2 PELT, 1e5, 3 changes | 2.204 s | 2.204 s |
| l1 PELT, 1e5, segments of 600 | 0.509 s | 0.506 s |
| l1 PELT, 1e6, segments of 600 | 7.100 s | 7.072 s |
| l1 PELT, 1e5, 3 changes | 5.108 s | 5.129 s |
| l2 Binseg, 1e6, 3 changes | 0.016 s | 0.016 s |
| l1 Binseg, 1e6, 3 changes | 0.347 s | 0.343 s |
| l2 Dynp, 1e4, 3 change points | 0.195 s | 0.196 s |
| l1 Dynp, 1e4, 3 change points | 2.561 s | 2.555 s |
| l2 CROPS, 1e5, segments of 600, β from 2 ln n to 20 ln n | 1.150 s | 1.161 s |
| l1 CROPS, 1e4, segments of 600, β from 2 ln n to 20 ln n | 0.259 s | 0.247 s |

## 2026-12-20: l1 Dynp evaluates four segment starts at a time

Before: d941052 (#17). After: the commit that adds this entry.

Dynp's inner loop scores every start s of the last segment [s, t) as prev_row[s] + C(s, t), a common
end, so it now goes through `eval_to` in chunks of 64 (stack arrays) when the cost has it, with the same
sums and the first smallest winning (test_core runs Dynp with and without the batch forms). The first
row, n evaluations against O(n_bkps n²) for the rest, stays scalar. The bench gains two Dynp rows.
Core-only runs, old and new alternating, median of 5: l1 Dynp 1e4 3.15 → 2.54 s, 3e4 33.7 → 27.1 s
(both −19%); l2 Dynp 0.209 → 0.194 s (−7%, consistent over runs although its loop is unchanged;
presumably code layout, not investigated). Memory is unchanged.

| case | before | after |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.008 s | 0.007 s |
| l2 PELT, 1e5, segments of 600 | 0.078 s | 0.078 s |
| l2 PELT, 1e6, segments of 600 | 0.786 s | 0.797 s |
| l2 PELT, 1e5, 3 changes | 2.212 s | 2.225 s |
| l1 PELT, 1e5, segments of 600 | 0.499 s | 0.501 s |
| l1 PELT, 1e6, segments of 600 | 6.871 s | 6.963 s |
| l1 PELT, 1e5, 3 changes | 4.975 s | 4.963 s |
| l2 Binseg, 1e6, 3 changes | 0.015 s | 0.015 s |
| l1 Binseg, 1e6, 3 changes | 0.302 s | 0.299 s |
| l2 Dynp, 1e4, 3 change points | 0.210 s | 0.195 s |
| l1 Dynp, 1e4, 3 change points | 3.127 s | 2.536 s |
| l2 CROPS, 1e5, segments of 600, β from 2 ln n to 20 ln n | 1.146 s | 1.162 s |

Measured on a quiet machine (load average 1.3). An earlier round during another process's parallel
build (load 19) gave contradictory numbers, including changes in rows whose code did not change, and
was discarded.

## 2026-12-20: l1 Binseg evaluates four split points at a time

Before: 1e29787 (#16). After: the commit that adds this entry.

Binseg scores every split s of a segment [a, b) as C(a, s) + C(s, b). The cost gains `eval_from(a,
b[], count)`, the common-start twin of `eval_to`, and Binseg evaluates the split points in chunks of
64 (arrays on the stack) through both, adding the halves in the same order and keeping the first
smallest, so the split is the one the scalar loop finds (test_core runs Binseg with and without the
batch forms). l1 implements `eval_from` with the same four interleaved descents as `eval_to`; costs
without batch forms keep the scalar loop. Binseg's l1 evaluations at 1e6 miss the cache (79 ns each),
so overlapping four of them gains more than in PELT: the split search alone 0.489 → 0.279 s.

A first version shared one four-lane function with a per-lane end for both directions; it spilled
registers and made l1 PELT 4–6% slower in two of three rounds, so `eval_to` and `eval_from` each have
their own (no spills).

| case | before | after |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.008 s | 0.008 s |
| l2 PELT, 1e5, segments of 600 | 0.079 s | 0.080 s |
| l2 PELT, 1e6, segments of 600 | 0.805 s | 0.797 s |
| l2 PELT, 1e5, 3 changes | 2.235 s | 2.235 s |
| l1 PELT, 1e5, segments of 600 | 0.510 s | 0.537 s |
| l1 PELT, 1e6, segments of 600 | 7.120 s | 7.104 s |
| l1 PELT, 1e5, 3 changes | 5.256 s | 5.206 s |
| l2 Binseg, 1e6, 3 changes | 0.015 s | 0.015 s |
| l1 Binseg, 1e6, 3 changes | 0.547 s | 0.379 s |
| l2 CROPS, 1e5, segments of 600, β from 2 ln n to 20 ln n | 1.148 s | 1.159 s |

A second round gave l1 Binseg 0.598 → 0.313 s and l1 PELT 1e5 0.508 → 0.510 s; the 5% in the l1 PELT
1e5 row above is noise (the core-only runs, alternating, give 0.509 → 0.506 s). Memory is unchanged.

## 2026-12-20: l1 PELT evaluates four candidates at a time

Before: a308f78 (#15, on #14). After: the commit that adds this entry.

An l1 evaluation is one descent of the wavelet matrix, ⌈log₂ n⌉ levels in which each level's
position comes from a load at the level before. The descent is a chain of dependent loads, about
2 ns per level here, and consecutive descents barely overlapped. PELT evaluates every candidate
against the same end t, so the cost now has a batch form, `eval_to(a[], count, b)`, and l1 runs four
descents level by level with their state in registers. Each descent does exactly the scalar steps,
so the values are bit for bit those of `eval()` (checked in test_core). Per evaluation: 28 → 20 ns at
1e5, 36 → 29 ns at 1e6. Tried and dropped: 2 lanes (no gain), 6 (no better than 4), 8 (spills
registers, slower), lanes in an array (state goes through memory, slower than scalar), a
branch-free step (no better), and packing each level's zero counts with zero-value prefix sums in
12-byte records (40% slower). Memory is unchanged.

| case | before | after |
|---|---|---|
| l2 PELT, 1e4, segments of 600 | 0.008 s | 0.007 s |
| l2 PELT, 1e5, segments of 600 | 0.079 s | 0.078 s |
| l2 PELT, 1e6, segments of 600 | 0.801 s | 0.813 s |
| l2 PELT, 1e5, 3 changes | 2.220 s | 2.266 s |
| l1 PELT, 1e5, segments of 600 | 0.687 s | 0.508 s |
| l1 PELT, 1e6, segments of 600 | 8.968 s | 7.063 s |
| l1 PELT, 1e5, 3 changes | 8.560 s | 5.063 s |
| l2 Binseg, 1e6, 3 changes | 0.016 s | 0.016 s |
| l1 Binseg, 1e6, 3 changes | 0.580 s | 0.574 s |
| l2 CROPS, 1e5, segments of 600, β from 2 ln n to 20 ln n | 1.163 s | 1.161 s |

Only l1 PELT changes (−21% to −41%); CROPS with l1 runs PELT and gains with it. l1 Binseg and Dynp
still evaluate one segment at a time.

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
