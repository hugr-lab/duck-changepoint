# Changelog

## Unreleased

- Online change detection: `cpt_online_new`, `cpt_online_update` and `cpt_online` (FOCuS0, exact
  Page-CUSUM over every change size, O(log n) per point). The detector state is a BLOB value that can
  live in a table; feeding in any batches gives the same alarms as one backtest. See docs/online.md.
- Code restructured into small, single-purpose functions: every C function now has CRAP < 10
  (`make crap`, checked in CI; previously 11 functions were at or above 10, the worst at 35).
- Out-of-memory paths are tested by fault injection in `test_core`, and checked for leaks.
- Clearer error when `cpt_crops` gets a NULL `pen_min` or `pen_max`.
- `l1`: the ranks behind the wavelet matrix come from a radix sort instead of `qsort`, about 7× faster
  for that step; `cpt_binseg(..., 'l1')` on 1e6 points is 13% faster. Results are unchanged.
- Array sizes in the core are computed with a saturating multiply (`cpt_malloc_array` and friends), so
  a size that does not fit in size_t fails as out of memory instead of wrapping. On 32-bit targets
  (wasm) `cpt_dynp` on 65,536 points with 65,535 change points could otherwise allocate a table too
  short for what it writes; `l1` checks that its whole index fits before allocating.
- `l1` PELT evaluates the candidates of a step four at a time, interleaving their wavelet-matrix
  descents: 21–41% faster (CROPS with `l1` with it). The cost interface gains an optional batch
  `eval_to`; results are unchanged.
- `l1` Binseg evaluates split points four at a time the same way (`eval_from`, the common-start batch
  form): 31–48% faster on 1e6 points. `l1` Dynp likewise for the starts of the last segment: 19% faster.
- `l1` CROPS evaluates the candidates of its two pending PELT runs once per step for both: 28% faster
  on 1e5 points. Results unchanged.
- `make test_core` with clang adds `-fsanitize=unsigned-integer-overflow`.
- `make bench` covers PELT (l2, l1), Binseg and CROPS and reports medians of 3; performance changes are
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
