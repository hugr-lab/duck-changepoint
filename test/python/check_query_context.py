#!/usr/bin/env python3
"""A cpt_* call must check the query it runs in for interrupts, not the query that bound it.

  running    A long call is interrupted: it must stop with "interrupted" within a few seconds, not run
             to its end. This is the path every query takes (the wrapper hands the call its query).

DuckDB can keep a bound expression longer than the query that bound it, for example in an index over
an expression. The other two cases use one database with two connections and such an index, created by A:

  interrupt  A is interrupted while idle, then B inserts: B's insert must not stop, since its query
             was not interrupted.
  closed     A is closed, then B inserts: B must not touch A's freed ClientContext. A use of it reads
             freed memory, which Guard Malloc (macOS) turns into a crash, so this case runs in a child
             process with libgmalloc where it exists.

    make check_query_context
    python test/python/check_query_context.py build/release/extension/cpt/cpt.duckdb_extension
"""

import os
import subprocess
import sys
import tempfile
import threading
import time

import duckdb

GMALLOC = "/usr/lib/libgmalloc.dylib"
ROWS = "SELECT [0, 0, 0, 0, 9, 9, 9, 9]::DOUBLE[] FROM range(64)"


def setup(ext: str, path: str) -> tuple:
    a = duckdb.connect(path, config={"allow_unsigned_extensions": "true"})
    a.execute(f"LOAD '{ext}'")
    a.execute("CREATE TABLE t (xs DOUBLE[])")
    a.execute("CREATE INDEX i ON t (len(cpt_pelt(xs, 'l2', 1.0)))")
    b = duckdb.connect(path, config={"allow_unsigned_extensions": "true"})
    b.execute(f"LOAD '{ext}'")
    return a, b


def case_interrupt(ext: str, path: str) -> str | None:
    a, b = setup(ext, path)
    a.interrupt()
    try:
        b.execute(f"INSERT INTO t {ROWS}")
    except duckdb.Error as e:
        return f"B's insert failed after A was interrupted: {e}"
    n = b.execute("SELECT count(*) FROM t").fetchone()[0]
    return None if n == 64 else f"B inserted {n} rows, expected 64"


# One change in 300,000 points with the limit off: PELT keeps nearly every candidate, tens of seconds.
LONG = ("SELECT len(cpt_pelt(list((i >= 150000)::INT * 3 + (hash(i) % 1000) / 1000.0 ORDER BY i), 'l2')) "
        "FROM range(300000) r(i)")


def case_running(ext: str, path: str) -> str | None:
    con = duckdb.connect(path, config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD '{ext}'")
    con.execute("SET cpt_max_evaluations = 0")
    threading.Timer(0.5, con.interrupt).start()
    start = time.perf_counter()
    try:
        con.execute(LONG).fetchone()
    except duckdb.Error as e:
        took = time.perf_counter() - start
        if "cpt_pelt: interrupted" not in str(e):
            return f"failed with another error: {e}"
        return None if took < 5 else f"stopped only after {took:.1f} s"
    return f"ran to its end ({time.perf_counter() - start:.1f} s) although interrupted after 0.5 s"


def case_closed(ext: str, path: str) -> str | None:
    a, b = setup(ext, path)
    a.close()
    b.execute(f"INSERT INTO t {ROWS}")
    n = b.execute("SELECT count(*) FROM t").fetchone()[0]
    return None if n == 64 else f"B inserted {n} rows, expected 64"


def child(case: str, ext: str) -> int:
    with tempfile.TemporaryDirectory() as tmp:
        failure = {"running": case_running, "interrupt": case_interrupt, "closed": case_closed}[case](ext, os.path.join(tmp, "db.duckdb"))
    print(failure or "ok")
    return 1 if failure else 0


def main(ext: str) -> int:
    failures = 0
    for case in ("running", "interrupt", "closed"):
        env = dict(os.environ)
        guarded = case == "closed" and os.path.exists(GMALLOC)
        if guarded:
            env["DYLD_INSERT_LIBRARIES"] = GMALLOC
        run = subprocess.run([sys.executable, "-I", __file__, "--child", case, ext], env=env, capture_output=True,
                             text=True)
        out = (run.stdout.strip().splitlines() or [""])[-1]
        ok = run.returncode == 0 and out == "ok"
        detail = out if run.returncode >= 0 else f"killed by signal {-run.returncode}"
        print(f"{case:9s} {'ok' if ok else 'FAIL'}{' (Guard Malloc)' if guarded else ''}"
              f"{'' if ok else ': ' + (detail or run.stderr.strip()[-300:])}")
        failures += not ok
    return 1 if failures else 0


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--child":
        sys.exit(child(sys.argv[2], sys.argv[3]))
    sys.exit(main(sys.argv[1]))
