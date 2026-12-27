#!/usr/bin/env python3
"""Time DuckDB on the official TPC-H Q1, Q3 and Q6 text, as a reference point.

Data is DuckDB's own database file written by gen_data.py. After the warm-up
runs it sits in DuckDB's buffer pool, which matches graupel's warm runs (table
files in the OS page cache). Writes one JSON line per (query, threads).

Example: scripts/duckdb_bench.py --db data/sf1/tpch.duckdb --threads 1,2,4,8 --json out.jsonl
"""
import argparse
import json
import os
import statistics
import sys
import time

import duckdb

QUERIES = {"q1": 1, "q3": 3, "q6": 6}


def percentile(values, q):
    v = sorted(values)
    pos = q * (len(v) - 1)
    lo = int(pos)
    hi = min(lo + 1, len(v) - 1)
    return v[lo] + (v[hi] - v[lo]) * (pos - lo)


def cpu_wait_ms():
    """Time the threads of this process (DuckDB's workers included) spent runnable but waiting for a CPU."""
    total = 0
    for task in os.listdir("/proc/self/task"):
        try:
            with open(f"/proc/self/task/{task}/schedstat") as f:
                total += int(f.read().split()[1])
        except (OSError, IndexError, ValueError):
            pass
    return total / 1e6


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--db", required=True)
    p.add_argument("--queries", default="q1,q3,q6")
    p.add_argument("--threads", default="1,2,4,8")
    p.add_argument("--reps", type=int, default=15)
    p.add_argument("--warmup", type=int, default=2)
    p.add_argument("--json", help="append results to this JSONL file")
    p.add_argument("--label", default="")
    args = p.parse_args()

    con = duckdb.connect(args.db, read_only=True)
    con.execute("LOAD tpch")
    for name in args.queries.split(","):
        sql = con.execute("SELECT query FROM tpch_queries() WHERE query_nr = ?", [QUERIES[name]]).fetchone()[0]
        for t in [int(x) for x in args.threads.split(",")]:
            con.execute(f"SET threads = {t}")
            for _ in range(args.warmup):
                con.execute(sql).fetchall()
            times, waits = [], []
            for _ in range(args.reps):
                w0 = cpu_wait_ms()
                t0 = time.perf_counter()
                con.execute(sql).fetchall()
                times.append((time.perf_counter() - t0) * 1000)
                waits.append(cpu_wait_ms() - w0)
            median = statistics.median(times)
            print(f"{name:4} duckdb    threads {t:2}: median {median:8.2f} ms  [p25 {percentile(times, 0.25):8.2f}, "
                  f"p75 {percentile(times, 0.75):8.2f}, min {min(times):8.2f}, max {max(times):8.2f}]", flush=True)
            if args.json:
                rec = {"benchmark": "duckdb", "query": name, "engine": "duckdb", "label": args.label, "threads": t,
                       "reps_ms": times, "median_ms": median, "p25_ms": percentile(times, 0.25),
                       "p75_ms": percentile(times, 0.75), "min_ms": min(times), "max_ms": max(times),
                       "cpu_wait_ms": waits, "duckdb_version": duckdb.__version__}
                with open(args.json, "a") as f:
                    f.write(json.dumps(rec) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
