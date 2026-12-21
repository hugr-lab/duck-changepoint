# Development

## Toolchain

- CMake ≥ 3.5, a C11 compiler (clang or gcc; MSVC through the CI toolchain), Python 3, git.
- No external libraries: libc, libm and the DuckDB C API headers in `duckdb_capi/`.
- `extension-ci-tools` is a git submodule (`git submodule update --init`).

## Build

```sh
make configure      # configure/venv (DuckDB + sqllogictest runner), configure/platform.txt, version
make release        # cmake_build/release -> build/release/cpt.duckdb_extension (with metadata footer)
make debug          # same, debug
```

The version in the footer comes from `git describe` (`configure/extension_version.txt`). In a checkout
without commits, pass `EXTENSION_VERSION=v0.1.0-dev` to `make configure`. Otherwise the footer gets
git's error text and DuckDB refuses the file with "Unknown ABI type".

`compile_commands.json` is written to `cmake_build/release/`. `.clangd` points there.

## Targeting DuckDB versions

`TARGET_DUCKDB_VERSION=v1.5.6` in the Makefile is the oldest supported release, and
`duckdb_capi/*.h` must be the headers from exactly that tag:

```sh
make update_duckdb_headers   # downloads duckdb.h / duckdb_extension.h for TARGET_DUCKDB_VERSION
```

Raising the minimum version means changing both, then checking with `make test_compat
COMPAT_DUCKDB_VERSION=<new>`. Never set `USE_UNSTABLE_C_API=1`: CMake refuses, because the binary
would then load only in that exact DuckDB build.

## Tests

See [docs/TESTING.md](docs/TESTING.md). Before a commit:

```sh
make release test_release test_core
```

Before a release, also run `make test_compat compare_ruptures check_optimality bench leak_check
joern_leaks crap`, and
`make test` in the companion `duck-changepoint-reference` repository (R changepoint comparison).

## Code conventions

- C11, tabs, 120 columns (`.clang-format`). Functions and types are `snake_case` with a `cpt_`
  prefix. SQL callbacks are `CamelCaseFunction` as in the DuckDB template.
- `src/core` must not include DuckDB headers.
- Errors go through `char err[CPT_ERR_LEN]` and a non-zero return, and the SQL layer turns them into
  `duckdb_scalar_function_set_error`. Allocation failures are reported, not ignored.
- No per-iteration allocation in algorithm loops; workspaces are allocated once per call.
- Every new cost or algorithm needs a brute-force counterpart in `test/c/test_core.c`.
- Allocate in `src/core` with `cpt_malloc` / `cpt_calloc` / `cpt_realloc` (`cpt_alloc.h`), so that
  `test_core`'s fault injection covers the out-of-memory path. For arrays use `cpt_malloc_array(count,
  size)` and its calloc/realloc twins, and `cpt_size_mul` for any other size product: they saturate
  instead of wrapping, which matters where size_t is 32 bits (wasm), and the allocation then fails as
  out of memory.
- No intentional unsigned wrap-around: `make test_core` built with clang checks
  `-fsanitize=unsigned-integer-overflow`.
- Keep every function at CRAP < 10 (`make crap`, checked in CI). In practice that means cyclomatic
  complexity below 10 and tests for every branch. Prefer small functions that compute a value from their
  arguments (`binseg_pick`, `binseg_done`, `segment_moments`), explicit workspace structs with alloc/free
  pairs, and descriptor tables (`COST_SPECS`, `REGISTRATIONS`) over `switch` chains.
- SQL functions that return segment ends supply a `cpt_bkps_algorithm` to `cpt_execute_bkps`
  (`cpt_call.h`), which owns the row loop, NULL handling, cost creation, the work limit and error
  reporting.

## Layout

The layout follows hugr-lab/mssql-extension, adapted to the C API template:

```
src/            extension sources (core/, functions/, include/)
test/sql/       SQLLogicTests (gating)
test/c/         standalone C tests with sanitizers
test/python/    manual cross-checks (ruptures, optimality)
bench/          bench.sql + runner
docs/           architecture, algorithms, costs and penalties, testing
```
