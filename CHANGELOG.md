# Changelog

## 0.2.0 (December 2026)

For DuckDB 2.0.0 (this branch) and DuckDB 1.5.x (the `v1.5.x` branch, on the stable C API). Both have the
speedups and fixes below. No function returns different results than before.

Faster with the `l1` cost. Measured on DuckDB 2.0 against the previous community build (a508a30; Apple
M5 Pro, median of 3, docs/HISTORY.md):

- `cpt_pelt`: 21–40% (1e6 points, a change every 600: 9.1 → 7.2 s). The candidates of a step are
  evaluated four at a time, interleaving their wavelet-matrix descents.
- `cpt_binseg`: 45% (1e6 points, 3 changes: 0.67 → 0.37 s), from the same batching and from ranking the
  values with a radix sort instead of `qsort`.
- `cpt_dynp`: 21% (1e4 points, 3 change points: 3.4 → 2.7 s).
- `cpt_crops`: 34% on 1e4 points; sharing evaluations between its two pending PELT runs alone gives
  28% on 1e5 points.

The other costs run at the same speed as before.

New since 0.1.0:

- Online change detection: `cpt_online_new`, `cpt_online_update` and `cpt_online` (FOCuS0, exact
  Page-CUSUM over every change size, O(log n) per point). The detector state is a BLOB value that can
  live in a table; feeding in any batches gives the same alarms as one backtest. See docs/online.md.
- On DuckDB 2.0, a C++ extension: a running call stops when its query is interrupted (#2). The stable C
  API on 1.5.x cannot do that; there only the work limit (`cpt_max_evaluations`) bounds a call, and with
  the limit set to 0 nothing does.

Fixed:

- Array sizes that do not fit in `size_t` fail as out of memory instead of wrapping. On 32-bit targets
  (wasm) `cpt_dynp` on 65,536 points with 65,535 change points could otherwise allocate a table too
  short for what it writes. `l1` checks that its whole index fits before allocating.
- `cpt_max_evaluations` now bounds `cpt_binseg` however many segments it makes. Choosing each split
  scans every segment, work that was not counted, so a low penalty on a long series ran far past the
  limit (10⁵ points at penalty 0 finished after 5.8 s without the limit firing); it now stops at the
  limit (after 1.2 s). On DuckDB 2.0 a running Binseg also checks for an interrupt at every split. So
  calls that make tens of thousands of segments reach the default limit sooner: on 10⁵ points, up to
  about 40,000 change points finish (before, any number did). Raise `cpt_max_evaluations` (0 = no
  limit) to let a larger one finish.
- On DuckDB 2.0, a call checked the query that bound it for interrupts, not the query running it, and
  DuckDB can keep a bound expression longer than that query (an index over a `cpt_*` expression). So
  interrupting one connection could stop another connection's insert into such a table, and after the
  first connection was closed the insert read its freed memory. Each call now checks its own query.
- Clearer error when `cpt_crops` gets a NULL `pen_min` or `pen_max`.

Internal:

- Every C and C++ function has CRAP < 10 (`make crap`, checked in CI).
- Out-of-memory paths are tested by fault injection in `test_core`, and checked for leaks.
- `make test_core` with clang adds `-fsanitize=unsigned-integer-overflow`.
- `make bench` covers PELT, Binseg, Dynp and CROPS and reports medians of 3; performance changes are
  recorded in docs/HISTORY.md.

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
