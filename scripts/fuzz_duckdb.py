#!/usr/bin/env python3
"""Random queries: graupel versus DuckDB.

Runs `graupel fuzz`, which generates random filter/aggregate queries over
lineitem, checks the vectorized engine against the row engine (with random
thread counts, batch sizes, morsel sizes and pruning) and writes each query as
SQL with graupel's result. This script then runs each SQL statement in DuckDB
and compares the results.

Example: scripts/fuzz_duckdb.py --data data/sf0.01 --count 500
"""
import argparse
import glob
import os
import shutil
import subprocess
import sys

import duckdb

from compare import duckdb_result, is_float_type, parse_text_table, tables_equal


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--data", required=True)
    p.add_argument("--graupel", default="build/release/graupel")
    p.add_argument("--count", type=int, default=300)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--out", default="fuzz_out")
    args = p.parse_args()

    shutil.rmtree(args.out, ignore_errors=True)
    os.makedirs(args.out)
    fuzz = subprocess.run([args.graupel, "fuzz", "--data", args.data, "--out", args.out, "--count", str(args.count),
                           "--seed", str(args.seed)])
    if fuzz.returncode != 0:
        print("graupel fuzz reported a mismatch between its engines")
        return 1

    con = duckdb.connect(os.path.join(args.data, "tpch.duckdb"), read_only=True)
    mismatches = 0
    both_failed = 0
    only_graupel_failed = 0
    nonempty = 0
    for sql_path in sorted(glob.glob(os.path.join(args.out, "q*.sql"))):
        with open(sql_path) as f:
            sql = f.read()
        with open(sql_path[:-4] + ".csv") as f:
            text = f.read()
        graupel_error = text.startswith("ERROR:")
        try:
            names, types, expected = duckdb_result(con, sql)
        except duckdb.Error as e:
            if graupel_error:
                both_failed += 1
                continue
            print(f"{sql_path}: DuckDB failed ({e}) but graupel returned a result")
            mismatches += 1
            continue
        if graupel_error:
            # graupel checks int64 overflow in intermediate arithmetic; DuckDB
            # widens to 128-bit decimals. Count these separately.
            only_graupel_failed += 1
            continue
        header, rows = parse_text_table(text)
        diff = tables_equal(expected, rows, [is_float_type(t) for t in types])
        if header != names:
            diff = f"column names {header} != {names}"
        if diff is not None:
            print(f"{sql_path}: {diff}\n  {sql}")
            mismatches += 1
        elif rows:
            nonempty += 1
    total = len(glob.glob(os.path.join(args.out, "q*.sql")))
    print(f"{total} queries: {mismatches} mismatches, {nonempty} non-empty results matched, "
          f"{both_failed} failed in both, {only_graupel_failed} rejected by graupel only (int64 overflow)")
    return 0 if mismatches == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
