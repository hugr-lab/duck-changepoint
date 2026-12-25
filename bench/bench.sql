-- Runtimes of single long series, for the README Performance section and docs/HISTORY.md.
--
--   make bench                  (bench/run_bench.py: loads the extension, runs every query marked
--                                "-- bench:" three times and prints the median as a Markdown table;
--                                on the venv's DuckDB, or on DuckDB 1.5.6 after `make test_compat` with
--                                make bench BENCH_PYTHON=configure/venv-compat/bin/python3)
--   duckdb -unsigned -c ".read bench/bench.sql"   after LOAD, with .timer on
--
-- PELT is linear in expectation when the number of change points grows with n (Killick et al. 2012,
-- Theorem 3.2). Most series therefore use segments of 600 points (n/600 change points). With only
-- 3 changes PELT can prune little inside the long segments and approaches O(n^2): those series are
-- 1e5 points for PELT, and 1e6 for Binseg, which stays O(n log n), and for FPOP, which prunes inside
-- long segments. Binseg at penalty 0 splits down to single points, 1e5 splits, which time how it picks
-- the next segment to split. Dynp is O(n_bkps n^2): 1e4 points.
--
-- Means and noise come from sin()-based uniforms (noise via Box-Muller) rather than random()/hash(),
-- so every DuckDB version generates the same series.

.timer on

-- l1 PELT on 1e6 points needs about 1.2e10 evaluation units, beyond the default limit of 1e9.
SET cpt_max_evaluations = 0;

CREATE OR REPLACE MACRO cpt_bench_u(i, k) AS
    (abs(sin((i + 1) * 12.9898 + k * 78.233) * 43758.5453) % 1.0) * 0.999998 + 0.000001;

CREATE OR REPLACE MACRO cpt_bench_series(n, seg) AS TABLE
    WITH pts AS (
        SELECT i,
               round(10 * cpt_bench_u(i // seg, 3)) - 5 AS mean,
               sqrt(-2 * ln(cpt_bench_u(i, 1))) * cos(2 * pi() * cpt_bench_u(i, 2)) AS noise
        FROM range(n) t(i)
    )
    SELECT list(mean + noise ORDER BY i) AS xs FROM pts;

CREATE OR REPLACE TABLE bench_1e4 AS FROM cpt_bench_series(10000, 600);
CREATE OR REPLACE TABLE bench_1e5 AS FROM cpt_bench_series(100000, 600);
CREATE OR REPLACE TABLE bench_1e6 AS FROM cpt_bench_series(1000000, 600);
-- 3 changes: four segments of n / 4
CREATE OR REPLACE TABLE bench_1e5_3 AS FROM cpt_bench_series(100000, 25000);
CREATE OR REPLACE TABLE bench_1e6_3 AS FROM cpt_bench_series(1000000, 250000);

-- bench: l2 PELT, 1e4, segments of 600
SELECT len(cpt_pelt(xs, 'l2')) AS n_segments FROM bench_1e4;
-- bench: l2 PELT, 1e5, segments of 600
SELECT len(cpt_pelt(xs, 'l2')) AS n_segments FROM bench_1e5;
-- bench: l2 PELT, 1e6, segments of 600
SELECT len(cpt_pelt(xs, 'l2')) AS n_segments FROM bench_1e6;
-- bench: l2 PELT, 1e5, 3 changes
SELECT len(cpt_pelt(xs, 'l2')) AS n_segments FROM bench_1e5_3;
-- bench: l1 PELT, 1e5, segments of 600
SELECT len(cpt_pelt(xs, 'l1')) AS n_segments FROM bench_1e5;
-- bench: l1 PELT, 1e6, segments of 600
SELECT len(cpt_pelt(xs, 'l1')) AS n_segments FROM bench_1e6;
-- bench: l1 PELT, 1e5, 3 changes
SELECT len(cpt_pelt(xs, 'l1')) AS n_segments FROM bench_1e5_3;
-- bench: l2 FPOP, 1e5, segments of 600
SELECT len(cpt_fpop(xs, 'l2')) AS n_segments FROM bench_1e5;
-- bench: l2 FPOP, 1e6, segments of 600
SELECT len(cpt_fpop(xs, 'l2')) AS n_segments FROM bench_1e6;
-- bench: l2 FPOP, 1e5, 3 changes
SELECT len(cpt_fpop(xs, 'l2')) AS n_segments FROM bench_1e5_3;
-- bench: l2 FPOP, 1e6, 3 changes
SELECT len(cpt_fpop(xs, 'l2')) AS n_segments FROM bench_1e6_3;
-- bench: l2 Binseg, 1e6, 3 changes
SELECT len(cpt_binseg(xs, 'l2')) AS n_segments FROM bench_1e6_3;
-- bench: l1 Binseg, 1e6, 3 changes
SELECT len(cpt_binseg(xs, 'l1')) AS n_segments FROM bench_1e6_3;
-- bench: l2 Binseg, 1e5, penalty 0 (one segment per point)
SELECT len(cpt_binseg(xs, 'l2', NULL, 0)) AS n_segments FROM bench_1e5;
-- bench: l1 Binseg, 1e5, penalty 0 (one segment per point)
SELECT len(cpt_binseg(xs, 'l1', NULL, 0)) AS n_segments FROM bench_1e5;
-- bench: l2 Dynp, 1e4, 3 change points
SELECT len(cpt_dynp(xs, 3, 'l2')) AS n_segments FROM bench_1e4;
-- bench: l1 Dynp, 1e4, 3 change points
SELECT len(cpt_dynp(xs, 3, 'l1')) AS n_segments FROM bench_1e4;
-- bench: l2 CROPS, 1e5, segments of 600, penalties 2 ln n to 20 ln n
SELECT len(cpt_crops(xs, 'l2', 2 * ln(100000), 20 * ln(100000))) AS n_segmentations FROM bench_1e5;
-- bench: l1 CROPS, 1e4, segments of 600, penalties 2 ln n to 20 ln n
SELECT len(cpt_crops(xs, 'l1', 2 * ln(10000), 20 * ln(10000))) AS n_segmentations FROM bench_1e4;
