#!/usr/bin/env bash
# Function-level profile of one query with gprof (no root or perf needed).
#   scripts/profile.sh <data-dir> <q1|q3|q6> [threads] [out-file]
# Builds an instrumented binary in build/gprof (-pg, inlining of small
# functions disabled so the profile keeps their names), runs the query 5 times
# and prints the flat profile, summed over the runs.
set -euo pipefail
cd "$(dirname "$0")/.."
DATA="$1"; QUERY="$2"; THREADS="${3:-1}"; OUT="${4:-/dev/stdout}"
BUILD=build/gprof
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
  -DCMAKE_CXX_FLAGS="-pg -fno-omit-frame-pointer -fno-inline-functions" -DCMAKE_EXE_LINKER_FLAGS=-pg > /dev/null
cmake --build "$BUILD" -j"$(nproc)" > /dev/null
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
for i in 1 2 3 4 5; do
  (cd "$WORK" && "$OLDPWD/$BUILD/graupel" query --data "$OLDPWD/$DATA" --query "$QUERY" --threads "$THREADS" > /dev/null)
  mv "$WORK/gmon.out" "$WORK/gmon.$i"
done
(cd "$WORK" && gprof -s "$OLDPWD/$BUILD/graupel" gmon.1 gmon.2 gmon.3 gmon.4 gmon.5)
{
  echo "# gprof flat profile: $QUERY, $THREADS thread(s), 5 runs, data $DATA"
  gprof -b -p "$BUILD/graupel" "$WORK/gmon.sum" | head -22
} > "$OUT"
