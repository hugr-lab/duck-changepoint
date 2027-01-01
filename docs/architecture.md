# Architecture

```
src/
├── cpt_extension.c          cpt_register_all, the settings, the bind, the overload helper
├── cpp/                     C++: the entry point and the query
│   ├── cpt_extension.cpp    DUCKDB_CPP_EXTENSION_ENTRY: registers the C functions on a connection
│   └── cpt_query.cpp        wraps each callback to hand the call the query it runs in, for interrupts
├── core/                    numerical core: plain C11, no DuckDB headers
│   ├── cost.c               cost interface, factory, l2 / normal / poisson
│   ├── cost_l1.c            l1 via a wavelet matrix
│   ├── algo.c               PELT, FPOP, Binseg, Dynp, CROPS, penalties
│   └── online.c             online detector (FOCuS0): hull of candidates, state encoding
├── functions/               SQL surface: one file per SQL function
│   ├── list_io.c            reading LIST/VARCHAR/optional args, writing LIST(INTEGER)
│   ├── cpt_call.c           the shared row loop: prepare args and cost, run, write, report errors
│   ├── cpt_pelt.c  cpt_fpop.c  cpt_binseg.c  cpt_dynp.c  cpt_crops.c  cpt_segment_stats.c
│   ├── cpt_online.c         cpt_online_new / cpt_online_update / cpt_online
└── include/                 cost.h, algo.h, list_io.h, cpt_functions.h, cpt_call.h, cpt_query.h,
                             cpt_alloc.h (allocation wrappers), cpt_text.h, cpt_extension.hpp
duckdb/                      submodule: DuckDB v2.0.1, built with the extension
extension-ci-tools/          submodule: Makefiles, CI workflows
```

The layers depend in one direction only: `functions/` → `core/`. `core/` can be compiled and
tested without DuckDB (`make test_core`).

## The cost interface

```c
typedef struct cpt_cost {
    const char *name;
    void *ctx;
    int (*init)(void *ctx, const double *x, int64_t n, char *err);
    double (*eval)(void *ctx, int64_t a, int64_t b);   // segment [a, b)
    void (*eval_to)(void *ctx, const int64_t *a, int64_t count, int64_t b, double *out); // optional batch
    void (*eval_from)(void *ctx, int64_t a, const int64_t *b, int64_t count, double *out); // and its twin
    void (*level_set)(void *ctx, int64_t a, int64_t b, double slack, double *lo, double *hi); // optional, FPOP
    int n_params;                                      // for BIC / MBIC / AIC
    double K;                                          // Theorem 3.1 pruning constant
    int64_t min_len;                                   // 2 for 'normal'
    int64_t eval_weight;                               // work-limit units per eval: 1 l2/poisson, 2 normal, log2 n l1
    void (*free)(void *ctx);
} cpt_cost;
```

To add a cost:

1. Write `alloc`/`init`/`eval`/`free` (in `cost.c`, or in a new file for anything sizeable), allocating
   with `cpt_malloc` and friends and freeing with `cpt_free`.
2. Add a `cpt_cost_kind` and a row to `COST_SPECS` in `cost.c`: name, functions, `n_params`, `min_len`
   and `eval_weight`, the cost of one `eval` relative to an O(1) evaluation, which scales
   `cpt_max_evaluations`. State in a comment why K = 0 (or another K) is valid.
3. Optionally the batch forms `eval_to`, `out[j] = eval(a[j], b)`, and `eval_from`, `out[j] = eval(a,
   b[j])`, bit for bit, if evaluating several segments with a common end or start together is faster.
   PELT uses `eval_to` for the candidates of a step, Dynp for the starts of the last segment, and
   Binseg both for the split points; l1 has them.
4. Optionally `level_set`, for `cpt_fpop`: an interval of segment parameters μ containing every μ with
   C_μ(a, b) − C(a, b) ≤ slack, never narrower (l2 and poisson have it; see docs/algorithms.md).
5. Add a naive evaluation to `test/c/test_core.c` and to `test/python/check_optimality.py`.

## DuckDB API usage

- **A C++ extension on the C API.** The extension is built with DuckDB v2.0.1 and loads only into that
  release. Its entry point (`src/cpp/cpt_extension.cpp`) registers the SQL functions, which are
  written against DuckDB's C API (`duckdb.h`), on a connection to the loader's database. The C API
  calls go straight to DuckDB inside the host. The `v1.5.x` branch keeps the build on the stable C
  extension API, whose one binary loads in every DuckDB from 1.5.6 on.
- **Overloads instead of defaults.** Each SQL function is a `duckdb_scalar_function_set` with one
  overload per trailing-argument count. All overloads share a callback, which checks
  `duckdb_data_chunk_get_column_count`. `cpt_pelt`'s third argument is either `DOUBLE` or `VARCHAR`;
  the callback checks the vector's logical type. A literal `NULL` in that position resolves without
  ambiguity.
- **NULL handling.** Every overload sets `duckdb_scalar_function_set_special_handling`, so NULL
  arguments reach the callback, where a NULL optional argument means "default".
- **Flat input.** The C API wrapper calls `DataChunk::Flatten()` before invoking a scalar function, so
  constant and dictionary vectors arrive flat. The tests cover a constant list argument over 5000 rows.
- **Zero-copy input.** A series is used in place: `child_data + entry.offset`. Only the cost's prefix
  arrays are allocated.
- **List output.** Each row writes into the child at a running offset:
  `duckdb_list_vector_reserve(out, offset + k)` (re-fetching the child data pointer, which can move),
  write, set the `duckdb_list_entry`, then `duckdb_list_vector_set_size`. `cpt_crops` nests this once
  more for the `bkps` list inside the struct.
- **Errors.** `duckdb_scalar_function_set_error` stops the query, with messages prefixed by the
  function or argument name.
- **Threads.** There is no global state; each call allocates and frees its own workspace.
- **Work limit and interrupts.** Every overload has a bind callback that reads the
  `cpt_max_evaluations` setting (registered with `duckdb_register_config_option`). The query to check
  for interrupts is taken for each call, never kept from the bind: DuckDB can keep a bound expression
  longer than the query and the connection that bound it (an index over a `cpt_*` expression), so a kept
  query would be another connection's, or freed. The C API gives a callback no access to its query, and
  a C API init callback makes DuckDB refuse the expression where there is none (`CREATE INDEX`), so
  `src/cpp/cpt_query.cpp` wraps each callback in C++. The wrapper takes the `ClientContext` from the
  `ExpressionState` (none while DuckDB updates an index over a `cpt_*` expression, at commit: then only the
  work limit applies, the one in effect when the index's expression was bound) and hands it to the C
  code through a `thread_local` for exactly that call. The algorithms count weighted
  cost evaluations in a `cpt_budget` and charge it once per outer step. Binseg also charges one unit for
  each split, for the heap work that picks it. The charge returns
  `CPT_BUDGET_EXCEEDED` when the limit is passed and `CPT_INTERRUPTED` when the query has been
  interrupted, so a running call stops within one step of Ctrl-C or `con.interrupt()`, and every later
  series of the same vector stops at its first step (#2).
