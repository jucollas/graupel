"""Helpers shared by verify_tpch.py and fuzz_duckdb.py: parse graupel's text
output and compare result tables against DuckDB.

Numbers are compared exactly (as decimals) unless DuckDB reports the column as
floating point (DOUBLE/FLOAT, e.g. avg()), where a relative tolerance is used.
"""
import datetime
import subprocess
from decimal import Decimal, InvalidOperation

FLOAT_REL_TOL = 1e-9


def parse_text_table(text: str) -> tuple[list[str], list[list[str]]]:
    lines = text.splitlines()
    if not lines:
        raise ValueError("empty output")
    header = lines[0].split("|")
    rows = [line.split("|") for line in lines[1:] if line != ""]
    return header, rows


def run_graupel(cmd: list[str]) -> tuple[list[str], list[list[str]]]:
    out = subprocess.run(cmd, check=True, capture_output=True, text=True).stdout
    return parse_text_table(out)


def duckdb_cell(value) -> str:
    if value is None:
        return "NULL"
    if isinstance(value, datetime.date):
        return value.isoformat()
    return str(value)


def duckdb_result(con, sql: str) -> tuple[list[str], list[str], list[list[str]]]:
    """Returns (names, type names, rows as strings)."""
    rel = con.execute(sql)
    names = [d[0] for d in rel.description]
    types = [str(d[1]).upper() for d in rel.description]
    rows = rel.fetchall()
    return names, types, [[duckdb_cell(v) for v in row] for row in rows]


def is_float_type(type_name: str) -> bool:
    return any(t in type_name for t in ("DOUBLE", "FLOAT", "REAL"))


def cells_equal(expected: str, actual: str, float_column: bool) -> bool:
    if expected == actual:
        return True
    if expected == "NULL" or actual == "NULL":
        return False
    try:
        a = Decimal(expected)
        b = Decimal(actual)
    except InvalidOperation:
        return False
    if float_column:
        scale = max(abs(a), abs(b), Decimal(1))
        return abs(a - b) <= Decimal(FLOAT_REL_TOL) * scale
    return a == b


def tables_equal(expected_rows, actual_rows, float_columns, ignore_order=False) -> str | None:
    """Returns None when equal, otherwise a description of the first difference."""
    if len(expected_rows) != len(actual_rows):
        return f"row count differs: expected {len(expected_rows)}, got {len(actual_rows)}"
    if ignore_order:
        expected_rows = sorted(expected_rows)
        actual_rows = sorted(actual_rows)
    for r, (e, a) in enumerate(zip(expected_rows, actual_rows)):
        if len(e) != len(a):
            return f"row {r}: column count differs ({len(e)} vs {len(a)})"
        for c, (x, y) in enumerate(zip(e, a)):
            if not cells_equal(x, y, float_columns[c]):
                return f"row {r} column {c}: expected {x!r}, got {y!r}"
    return None
