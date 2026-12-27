#!/usr/bin/env bash
# One command from a fresh clone to RESULTS.md:
#   build -> unit tests -> SF 0.01 data -> checks against DuckDB ->
#   SF 1 data -> every experiment -> tables and plots.
#
#   scripts/reproduce.sh [results-dir]      (default: results/latest)
#
# Needs: a C++20 compiler, CMake >= 3.21, Python 3.10+ and about 5 GB of free
# disk for the SF 1 data and its layout variants (kept in data/, outside git).
# For stable numbers, close other programs and keep the laptop on AC power.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT="${1:-results/latest}"
PY=.venv/bin/python

[ -x "$PY" ] || scripts/setup_venv.sh

cmake --preset release
cmake --build --preset release -j"$(nproc)"
ctest --preset release

[ -f data/sf0.01/lineitem.grpl ] || "$PY" scripts/gen_data.py --sf 0.01 --out data/sf0.01
"$PY" scripts/verify_tpch.py --data data/sf0.01
"$PY" scripts/fuzz_duckdb.py --data data/sf0.01 --count 300

[ -f data/sf1/lineitem.grpl ] || "$PY" scripts/gen_data.py --sf 1 --out data/sf1
"$PY" scripts/verify_tpch.py --data data/sf1 --quick

"$PY" scripts/run_experiments.py --data data/sf1 --out "$OUT"
"$PY" scripts/report.py --raw "$OUT/raw.jsonl"
echo "done: $OUT/RESULTS.md"
