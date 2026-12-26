#!/usr/bin/env python3
"""Check graupel's TPC-H-derived Q1, Q3 and Q6 against DuckDB.

For every query, the expected result is DuckDB's answer to the official query
text (tpch_queries()) on the same data, and, when DuckDB ships one for this
scale factor, the published answer (tpch_answers()). graupel is run with every
engine and several thread counts, batch sizes and morsel sizes, with and
without pruning.

Example: scripts/verify_tpch.py --data data/sf0.01
Exit code 0 means every run matched.
"""
import argparse
import itertools
import os
import sys

import duckdb

from compare import duckdb_result, is_float_type, parse_text_table, run_graupel, tables_equal

QUERIES = {"q1": 1, "q3": 3, "q6": 6}
ENGINES = {"q1": ["vector", "row", "handcoded"], "q3": ["vector"], "q6": ["vector", "row", "handcoded"]}


def configurations(quick: bool):
    threads = [1, 3, 8] if quick else [1, 2, 3, 4, 8]
    batches = [2048, 7] if quick else [2048, 1, 100, 4096]
    morsels = [16384, 1000]
    for t, b, m, prune in itertools.product(threads, batches, morsels, [True, False]):
        yield t, b, m, prune


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--data", required=True, help="directory made by gen_data.py")
    p.add_argument("--graupel", default="build/release/graupel")
    p.add_argument("--queries", default="q1,q3,q6")
    p.add_argument("--quick", action="store_true", help="fewer configurations")
    args = p.parse_args()

    con = duckdb.connect(os.path.join(args.data, "tpch.duckdb"), read_only=True)
    con.execute("LOAD tpch")
    sf = con.execute("SELECT count(*) FROM lineitem").fetchone()[0]
    failures = 0
    runs = 0
    for name in args.queries.split(","):
        nr = QUERIES[name]
        sql = con.execute("SELECT query FROM tpch_queries() WHERE query_nr = ?", [nr]).fetchone()[0]
        names, types, expected = duckdb_result(con, sql)
        floats = [is_float_type(t) for t in types]

        references = [("duckdb", expected)]
        answer = con.execute(
            "SELECT answer FROM tpch_answers() WHERE query_nr = ? AND abs(scale_factor - "
            "(SELECT CASE WHEN ? < 100000 THEN 0.01 WHEN ? < 1000000 THEN 0.1 ELSE 1 END)) < 1e-9 "
            "AND ? IN (60175, 600572, 6001215)",
            [nr, sf, sf, sf],
        ).fetchone()
        if answer is not None:
            _, answer_rows = parse_text_table(answer[0])
            references.append(("tpch_answers", answer_rows))
            diff = tables_equal(answer_rows, expected, floats)
            if diff is not None:
                print(f"{name}: DuckDB disagrees with tpch_answers(): {diff}")
                failures += 1

        for engine in ENGINES[name]:
            for threads, batch, morsel, prune in configurations(args.quick):
                if engine != "vector" and (threads, batch, morsel) != (1, 2048, 16384):
                    continue  # the row engine and hand-written loops are single-threaded
                cmd = [args.graupel, "query", "--data", args.data, "--query", name, "--engine", engine,
                       "--threads", str(threads), "--batch", str(batch), "--morsel", str(morsel)]
                if not prune:
                    cmd.append("--no-prune")
                header, rows = run_graupel(cmd)
                runs += 1
                if header != names:
                    print(f"{name} {' '.join(cmd[4:])}: column names {header} != {names}")
                    failures += 1
                    continue
                for ref_name, ref_rows in references:
                    diff = tables_equal(ref_rows, rows, floats)
                    if diff is not None:
                        print(f"{name} {' '.join(cmd[4:])}: differs from {ref_name}: {diff}")
                        failures += 1
        print(f"{name}: checked against {', '.join(r for r, _ in references)}")
    print(f"{runs} runs, {failures} failures")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
