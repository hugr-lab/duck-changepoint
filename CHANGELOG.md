# Changelog

## 0.2.0 (December 2026)

For DuckDB 1.5.x, on the stable C API (this branch; DuckDB 2.0 gets the same release from `main`, as a
C++ extension). No function returns different results than before.

Faster with the `l1` cost, compared with the previous community build for DuckDB 1.5.x (8f90cb7; DuckDB
1.5.6, Apple M5 Pro, median of 3, docs/HISTORY.md):

- `cpt_pelt`: 23–42% (1e6 points, a change every 600: 9.2 → 7.1 s). The candidates of a step are
  evaluated four at a time, interleaving their wavelet-matrix descents.
- `cpt_binseg`: 55% (1e6 points, 3 changes: 0.69 → 0.31 s), from the same batching and from ranking the
  values with a radix sort instead of `qsort`.
- `cpt_dynp`: 22% (1e4 points, 3 change points: 3.5 → 2.7 s).
- `cpt_crops`: 34% on 1e4 points; CROPS shares evaluations between its two pending PELT runs.

The other costs run at the same speed as before, except `cpt_binseg` with many segments (see Fixed).

New since 0.1.0:

- `cpt_fpop(series [, cost [, penalty]])`: PELT's segmentation (min_size 1) with functional pruning
  (FPOP, Maidstone et al. 2017), for the `l2` and `poisson` costs and `bic`, `aic` or a numeric penalty.
  It stays fast where PELT approaches O(n²): on DuckDB 1.5.6, l2 on 1e5 points with 3 changes takes
  0.012 s against 2.2 s for `cpt_pelt`, and 1e6 points with 3 changes 0.12 s. At penalty 0, where a
  constant run can be split anywhere at no cost, it may return another of the equally optimal
  segmentations. `cpt_pelt` is unchanged.
- Online change detection: `cpt_online_new`, `cpt_online_update` and `cpt_online` (FOCuS0, exact
  Page-CUSUM over every change size, O(log n) per point). The detector state is a BLOB value that can
  live in a table; feeding in any batches gives the same alarms as one backtest. See docs/online.md.

Fixed:

- Array sizes that do not fit in `size_t` fail as out of memory instead of wrapping. On 32-bit targets
  (wasm) `cpt_dynp` on 65,536 points with 65,535 change points could otherwise allocate a table too
  short for what it writes. `l1` checks that its whole index fits before allocating.
- `cpt_binseg` with a low penalty on a long series. Choosing each split scanned every segment, work
  that grew with the square of the number of segments and that `cpt_max_evaluations` did not count, so
  such a call ran far past the limit (10⁵ points at penalty 0 finished after 5.9 s without the limit
  firing). Binseg now keeps its segments in a heap and picks each split from it, with the same results,
  and counts one unit of the limit per split: the same call takes 0.3 s. `make bench`'s penalty-0 row
  on 10⁵ points goes from 14.9 to 0.035 s (l1: 12.8 to 0.35 s; DuckDB 1.5.6, busy machine). On the
  stable C API a running call cannot be interrupted, so the limit is what bounds it.
- Clearer error when `cpt_crops` gets a NULL `pen_min` or `pen_max`.

Internal:

- Every C function has CRAP < 10 (`make crap`, checked in CI).
- Out-of-memory paths are tested by fault injection in `test_core`, and checked for leaks.
- `make test_core` with clang adds `-fsanitize=unsigned-integer-overflow`.
- Costs can provide a `level_set` hook (used by `cpt_fpop`); l2 and poisson do.
- `make bench` covers PELT, Binseg, Dynp and CROPS and reports medians of 3 (on DuckDB 1.5.6 with
  `BENCH_PYTHON=configure/venv-compat/bin/python3`); performance changes are recorded in
  docs/HISTORY.md.

## 0.1.0 (2026-11-02)

First release.

- `cpt_pelt`, `cpt_binseg`, `cpt_dynp`, `cpt_crops` and `cpt_segment_stats` on `DOUBLE[]` series.
- Costs `l2`, `normal` (mean and variance), `poisson` and `l1` (median, O(log n) evaluation through a
  wavelet matrix).
- Penalties `bic`, `mbic` and `aic` with R changepoint's values, or any value ≥ 0.
- PELT pruning stays exact with `min_size > 1`, where ruptures and changepoint prune heuristically.
- Stable C API, minimum DuckDB v1.5.6; tested on 1.5.6 and 2.0.0.
- `cpt_max_evaluations` setting (default 1e9, 0 = no limit) bounds the work of one call, since a
  running C API scalar function cannot be interrupted.
- MIT license. The comparison data from R changepoint (GPL) is kept in the separate
  `duck-changepoint-reference` repository.
