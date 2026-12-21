#!/usr/bin/env python3
"""Run bench/bench.sql with the given extension and print a Markdown table of the median runtime of every
query marked with a "-- bench: <label>" comment.

    make bench
    python bench/run_bench.py build/release/extension/cpt/cpt.duckdb_extension [repeats]
"""

import pathlib
import platform
import statistics
import sys
import time

import duckdb


def statements(sql: str):
    """(label or None, statement) for every statement; the label comes from a "-- bench:" line."""
    for stmt in sql.split(";"):
        lines = stmt.strip().splitlines()
        label = next((line.split(":", 1)[1].strip() for line in lines if line.startswith("-- bench:")), None)
        body = "\n".join(line for line in lines if not line.startswith(("--", ".")))
        if body.strip():
            yield label, body


def timed(con, body: str, repeats: int):
    runs = []
    for _ in range(repeats):
        start = time.perf_counter()
        result = con.execute(body).fetchone()[0]
        runs.append(time.perf_counter() - start)
    return statistics.median(runs), result


def main() -> int:
    repeats = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD '{sys.argv[1]}'")
    sql = pathlib.Path(__file__).with_name("bench.sql").read_text()
    print(f"| case | median of {repeats} | result |")
    print("|---|---|---|")
    for label, body in statements(sql):
        if label is None:
            con.execute(body)
            continue
        median, result = timed(con, body, repeats)
        print(f"| {label} | {median:.3f} s | {result} |", flush=True)
    threads, memory = con.execute("SELECT current_setting('threads'), current_setting('memory_limit')").fetchone()
    print(f"\nduckdb {duckdb.__version__}, threads = {threads}, memory_limit = {memory}, {platform.machine()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
