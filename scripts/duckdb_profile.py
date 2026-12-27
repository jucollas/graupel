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
            f"{'column':18} {'compression (share of segments)':42} {'bytes/value':>11} {'graupel bytes/value':>20}"]
    for col in COLUMNS:
        info = con.execute(
            "SELECT compression, count(*) AS segments FROM pragma_storage_info('lineitem') "
            "WHERE column_name = ? AND segment_type <> 'VALIDITY' GROUP BY compression ORDER BY segments DESC",
            [col]).fetchall()
        total = sum(n for _, n in info)
        methods = ", ".join(f"{c} {n / total:.0%}" for c, n in info)
        # Each segment reports the block it lives in; sum the distinct blocks' sizes is not exposed,
        # so use the estimated in-memory size of the column's segments.
        size = con.execute(
            "SELECT sum(segment_size) FROM (SELECT DISTINCT block_id, block_offset, segment_size "
            "FROM pragma_storage_info('lineitem') WHERE column_name = ? AND segment_type <> 'VALIDITY')",
            [col]).fetchone()[0]
        bpv = size / rows if size else float("nan")
        out.append(f"{col:18} {methods:42} {bpv:11.2f} {GRAUPEL_BYTES[col]:20d}")
    out.append("")

    for name, nr in (("Q1", 1), ("Q3", 3), ("Q6", 6)):
        sql = con.execute("SELECT query FROM tpch_queries() WHERE query_nr = ?", [nr]).fetchone()[0]
        con.execute(sql).fetchall()  # warm up
        plan = con.execute("EXPLAIN ANALYZE " + sql).fetchall()
        out += [f"## EXPLAIN ANALYZE {name}", "", plan[0][1], ""]

    with open(args.out, "w") as f:
        f.write("\n".join(out) + "\n")
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
