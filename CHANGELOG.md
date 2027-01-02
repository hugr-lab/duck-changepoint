# Changelog

## Unreleased

- On DuckDB 2.0, the memory a `cpt_*` call works in counts against `memory_limit`: it is reserved in
  DuckDB's buffer pool while the call runs (`duckdb_memory()`, tag `EXTENSION`), and a call that does
  not fit stops with an out-of-memory error instead of growing the process past the limit. Before, four
  concurrent `l1` calls on 1e6 points under `memory_limit = '200MB'` took 1.2 GB beside the pool; now they
  are refused, and under 2 GB they show as 1.15 GB of `EXTENSION`. Blocks under 64 KiB are not reserved,
  nor is anything on the Wasm builds other than `wasm_eh` (no exception support there).
  The `v1.5.x` build (stable C API) keeps its memory outside the pool.

## 0.2.0 (December 2026)

For DuckDB 2.0.1 (this branch) and DuckDB 1.5.x (the `v1.5.x` branch, on the stable C API). Both have the
speedups and fixes below. The community build for DuckDB 2.0 targets the latest release, 2.0.1;
DuckDB 2.0.0 keeps the previous build. No function returns different change points than before. A `cpt_binseg`
call close to `cpt_max_evaluations` can now reach it, since each split counts one unit (see Fixed).

Faster with the `l1` cost. Measured on DuckDB 2.0 against the previous community build (a508a30; Apple
M5 Pro, median of 3; the table is in #14):

- `cpt_pelt`: 21–40% (1e6 points, a change every 600: 9.1 → 7.2 s). The candidates of a step are
  evaluated four at a time, interleaving their wavelet-matrix descents.
- `cpt_binseg`: 45% (1e6 points, 3 changes: 0.67 → 0.37 s), from the same batching and from ranking the
  values with a radix sort instead of `qsort`.
- `cpt_dynp`: 21% (1e4 points, 3 change points: 3.4 → 2.7 s).
- `cpt_crops`: 34% on 1e4 points; sharing evaluations between its two pending PELT runs alone gives
  28% on 1e5 points.

The other costs run at the same speed as before, except `cpt_binseg` with many segments (see Fixed).

New since 0.1.1:

- `cpt_fpop(series [, cost [, penalty]])`: optimal partitioning (min_size 1) with functional pruning
  (FPOP, Maidstone et al. 2017), for the `l2` and `poisson` costs and `bic`, `aic` or a numeric penalty.
  It stays fast where PELT approaches O(n²): l2 on 1e5 points with 3 changes takes 0.008 s, against about
  2.2 s for `cpt_pelt` with `cpt_max_evaluations = 0` (at the default limit `cpt_pelt` stops there with
  the work-limit error), and 1e6 points with 3 changes 0.09 s. On a noise-free ramp it can be slower than
  PELT (l2, 1e5 points, 193 segments: 0.76 s against 0.34 s); on the noisy trends tried it was faster. It
  usually returns `cpt_pelt`'s segmentation, with two exceptions. At penalty 0 a constant run can be split
  anywhere at no cost, and it may return another of the equally optimal segmentations. On series whose
  values span many orders of magnitude (outliers near 1e9 among values near 1), rounding in the prefix
  sums both functions use can make it drop the candidate PELT picks, and the two results differ; neither
  is then reliably optimal. `cpt_pelt` is unchanged.

Fixed:

- Array sizes that do not fit in `size_t` fail as out of memory instead of wrapping. On 32-bit targets
  (wasm) `cpt_dynp` on 65,536 points with 65,535 change points could otherwise allocate a table too
  short for what it writes. `l1` checks that its whole index fits before allocating.
- `cpt_binseg` with a low penalty on a long series. Choosing each split scanned every segment, work
  that grew with the square of the number of segments and that `cpt_max_evaluations` did not count, so
  such a call ran far past the limit (10⁵ points at penalty 0 finished after 5.8 s without the limit
  firing). Binseg now keeps its segments in a heap and picks each split from it, with the same results,
  and counts one unit of the limit per split. `make bench`'s penalty-0 row on 10⁵ points goes from
  17.4 to 0.07 s (l1: 15.8 to 1.3 s). On DuckDB 2.0 a running Binseg also checks for an interrupt at
  every split.
- On DuckDB 2.0, a call checked the query that bound it for interrupts, not the query running it, and
  DuckDB can keep a bound expression longer than that query (an index over a `cpt_*` expression). So
  interrupting one connection could stop another connection's insert into such a table, and after the
  first connection was closed the insert read its freed memory. Each call now checks its own query.
  DuckDB updates such an index at commit without a query, so those calls no longer see an interrupt.
  Only the work limit bounds them, and it is the `cpt_max_evaluations` in effect when the index's
  expression was bound (at `CREATE INDEX`, or at first use after the database is opened), not the
  committing session's; with 0, nothing does.

Known issue, also in 0.1.0 and 0.1.1 and on DuckDB 1.5.x:

- On a table with an index over a `cpt_*` expression, a `DELETE` or `UPDATE` that reaches
  `cpt_max_evaluations` invalidates the whole database until it is reopened (#37). The change is not
  applied. Avoid such indexes on long series, and store the result in a column instead; the README
  ("Limits and cancellation") says how to recover.

Internal:

- `make test_core` with clang adds `-fsanitize=unsigned-integer-overflow`.
- Costs can provide a `level_set` hook (used by `cpt_fpop`); l2 and poisson do.
- `make bench` covers PELT, FPOP, Binseg, Dynp and CROPS and reports medians of 3; performance changes are
  recorded in docs/HISTORY.md.

## 0.1.1 (2026-12-28)

The code that the DuckDB community repository has served for DuckDB 2.0 since November 2026 (a508a30),
released for hugr-lab's own extension repository.

New since 0.1.0:

- Online change detection: `cpt_online_new`, `cpt_online_update` and `cpt_online` (FOCuS0, exact
  Page-CUSUM over every change size, O(log n) expected per point on noise; a long drift keeps more
  candidates). The detector state is a BLOB value that can
  live in a table; feeding in any batches gives the same alarms as one backtest. See docs/online.md.
- On DuckDB 2.0, a C++ extension: a running call stops when its query is interrupted (#2). The stable C
  API on 1.5.x cannot do that; there only the work limit (`cpt_max_evaluations`) bounds a call, and with
  the limit set to 0 nothing does. The limit caps each series, and DuckDB checks for an interrupt only
  between vectors of up to 2,048 series, so on 1.5.x a query over many series can take up to 2,048
  times the limit to stop.

Fixed:

- Clearer error when `cpt_crops` gets a NULL `pen_min` or `pen_max`.

Internal:

- Every C and C++ function has CRAP < 10 (`make crap`, checked in CI).
- Out-of-memory paths are tested by fault injection in `test_core`, and checked for leaks.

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
