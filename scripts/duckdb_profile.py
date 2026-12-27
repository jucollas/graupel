#!/usr/bin/env python3
"""What DuckDB does differently, from DuckDB itself:

1. EXPLAIN ANALYZE of the official Q1, Q3 and Q6 text with 1 thread: the
   physical plan with per-operator time and row counts.
2. How DuckDB stores the lineitem columns these queries read: compression
   method and bytes per value, from pragma_storage_info, next to graupel's
   uncompressed widths.

Example: scripts/duckdb_profile.py --db data/sf1/tpch.duckdb --out results/latest/duckdb_profile.txt
"""
import argparse
import sys

import duckdb

COLUMNS = ["l_quantity", "l_extendedprice", "l_discount", "l_tax", "l_returnflag", "l_linestatus", "l_shipdate",
           "l_orderkey"]
GRAUPEL_BYTES = {"l_quantity": 8, "l_extendedprice": 8, "l_discount": 8, "l_tax": 8, "l_returnflag": 4,
                 "l_linestatus": 4, "l_shipdate": 4, "l_orderkey": 8}


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--db", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--threads", type=int, default=1)
    args = p.parse_args()

    con = duckdb.connect(args.db, read_only=True)
    con.execute("LOAD tpch")
    con.execute(f"SET threads = {args.threads}")
    out = [f"# DuckDB {duckdb.__version__}, {args.threads} thread(s), database {args.db}", ""]

    rows = con.execute("SELECT count(*) FROM lineitem").fetchone()[0]
    out += ["## Storage of lineitem columns (pragma_storage_info)", "",
            "DuckDB 2.0 reports the compression method of every segment, not its size.", "",
            f"{'column':18} {'compression (share of segments)':46} {'graupel bytes/value':>20}"]
    for col in COLUMNS:
        info = con.execute(
            "SELECT compression, count(*) AS segments FROM pragma_storage_info('lineitem') "
            "WHERE column_name = ? AND segment_type <> 'VALIDITY' GROUP BY compression ORDER BY segments DESC",
            [col]).fetchall()
        total = sum(n for _, n in info)
        methods = ", ".join(f"{c} {n / total:.0%}" for c, n in info)
        out.append(f"{col:18} {methods:46} {GRAUPEL_BYTES[col]:20d}")
    out.append("")

    for name, nr in (("Q1", 1), ("Q3", 3), ("Q6", 6)):
        sql = con.execute("SELECT query FROM tpch_queries() WHERE query_nr = ?", [nr]).fetchone()[0]
        con.execute(sql).fetchall()  # warm up
        plan = con.execute("EXPLAIN ANALYZE " + sql).fetchall()
        out += [f"## EXPLAIN ANALYZE {name}", "", plan[0][1], ""]
        if name == "Q3":
            n = con.execute("SELECT count(*) FROM lineitem WHERE l_shipdate > DATE '1995-03-15'").fetchone()[0]
            out += [f"lineitem rows with l_shipdate > 1995-03-15 (the rows graupel's hash join probes): {n:,}", ""]

    with open(args.out, "w") as f:
        f.write("\n".join(out) + "\n")
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
