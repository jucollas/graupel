#!/usr/bin/env python3
"""Run every experiment of the README and write raw measurements as JSON lines.

  E1 engines    row-at-a-time vs vectorized vs hand-written loops, 1 thread
  E2 threads    vectorized Q1/Q3/Q6 with 1..8 threads, hardware counters
                (then two more rounds with 1 and 8 threads: run-to-run variation)
  E3 morsels    morsel size with 8 threads
  E4 batch      batch size, 1 thread
  E5 pruning    original order vs sorted by l_shipdate, pruning on/off
  E6 blocks     block size, original order and sorted
  E7 cold       warm (page cache) vs cold (evicted) table files, with and
                without prefetching the needed column chunks
  E8 membw      memory read bandwidth, 1..8 threads
  E9 duckdb     DuckDB vs graupel on the same data and thread counts,
                alternating per query so both see the same background load

Layout variants for E5/E6 (lineitem with only the Q1/Q6 columns, sorted or
not, several block sizes) are written to <data>/variants/ (outside git).
Afterwards, scripts/report.py turns the raw file into tables and plots.

Example: scripts/run_experiments.py --data data/sf1 --out results/latest
"""
import argparse
import datetime
import json
import os
import platform
import subprocess
import sys
import time

import duckdb

Q16_COLUMNS = "l_returnflag,l_linestatus,l_quantity,l_extendedprice,l_discount,l_tax,l_shipdate"
BLOCK_SIZES = [4096, 16384, 65536, 262144, 1048576]


def sh(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(cmd, check=True, **kw)


def cpu_times():
    with open("/proc/stat") as f:
        parts = f.readline().split()[1:]
    vals = [int(x) for x in parts]
    idle = vals[3] + vals[4]
    return sum(vals), idle


def background_cpu(seconds: float = 3.0) -> float:
    """Logical CPUs kept busy by other processes while this script sleeps."""
    t0, i0 = cpu_times()
    time.sleep(seconds)
    t1, i1 = cpu_times()
    busy = 1.0 - (i1 - i0) / max(t1 - t0, 1)
    return busy * os.cpu_count()


def read_first(path: str, default: str = "") -> str:
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return default


def environment(args) -> dict:
    model = ""
    with open("/proc/cpuinfo") as f:
        for line in f:
            if line.startswith("model name"):
                model = line.split(":", 1)[1].strip()
                break
    mem_kb = 0
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemTotal"):
                mem_kb = int(line.split()[1])
    git = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"], capture_output=True,
                           text=True).stdout.strip() != ""
    return {
        "benchmark": "environment",
        "date": datetime.date.today().isoformat(),
        "cpu": model,
        "logical_cpus": os.cpu_count(),
        "mem_gb": round(mem_kb / 1024 / 1024, 1),
        "kernel": platform.release(),
        "governor": read_first("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "unknown"),
        "boost": read_first("/sys/devices/system/cpu/cpufreq/boost", "unknown"),
        "max_mhz": int(read_first("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "0")) // 1000,
        "on_ac_power": read_first("/sys/class/power_supply/AC/online", read_first("/sys/class/power_supply/ACAD/online", "unknown")),
        "duckdb_version": duckdb.__version__,
        "git_commit": git + ("-dirty" if dirty else ""),
        "data": args.data,
        "background_cpu_at_start": round(background_cpu(), 2),
    }


class Runner:
    def __init__(self, args):
        self.args = args
        self.raw = os.path.join(args.out, "raw.jsonl")
        self.reps = 5 if args.quick else args.reps

    def note(self, experiment: str):
        load = background_cpu(2.0 if self.args.quick else 3.0)
        rec = {"benchmark": "background", "experiment": experiment, "background_cpus": round(load, 2),
               "loadavg": read_first("/proc/loadavg")}
        self.append(rec)
        print(f"== {experiment}: other processes keep {load:.2f} logical CPUs busy", flush=True)

    def append(self, rec: dict):
        with open(self.raw, "a") as f:
            f.write(json.dumps(rec) + "\n")

    def bench(self, label: str, data: str, query: str, engine: str = "vector", threads="1", reps=None,
              extra=None):
        cmd = [self.args.graupel, "bench", "--data", data, "--query", query, "--engine", engine,
               "--threads", str(threads), "--reps", str(reps or self.reps), "--counters",
               "--json", self.raw, "--label", label] + (extra or [])
        sh(cmd)


def prepare_variants(args) -> dict:
    """lineitem with the Q1/Q6 columns: {(sorted, block_rows): directory}."""
    root = os.path.join(args.data, "variants")
    variants = {}
    needed = []
    for sort in (False, True):
        for block in BLOCK_SIZES:
            d = os.path.join(root, f"{'sorted' if sort else 'unsorted'}_b{block}")
            variants[(sort, block)] = d
            if not os.path.exists(os.path.join(d, "lineitem.grpl")):
                needed.append((sort, block, d))
    if not needed:
        return variants
    csv = os.path.join(root, "lineitem.csv")
    os.makedirs(root, exist_ok=True)
    con = duckdb.connect(os.path.join(args.data, "tpch.duckdb"), read_only=True)
    print(f"exporting {csv} ...", flush=True)
    con.execute(f"COPY lineitem TO '{csv}' (DELIMITER '|', HEADER false)")
    con.close()
    try:
        for sort, block, d in needed:
            os.makedirs(d, exist_ok=True)
            cmd = [args.graupel, "load", "--schema", "tpch:lineitem", "--csv", csv, "--out",
                   os.path.join(d, "lineitem.grpl"), "--block-rows", str(block), "--columns", Q16_COLUMNS]
            if sort:
                cmd += ["--sort-by", "l_shipdate"]
            sh(cmd)
    finally:
        os.remove(csv)
    return variants


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--data", required=True, help="SF1 (or larger) directory made by gen_data.py")
    p.add_argument("--out", default="results/latest")
    p.add_argument("--graupel", default="build/release/graupel")
    p.add_argument("--reps", type=int, default=15)
    p.add_argument("--quick", action="store_true", help="fewer repetitions (for a smoke test)")
    p.add_argument("--only", default="", help="comma-separated subset, e.g. E2,E9")
    args = p.parse_args()

    os.makedirs(args.out, exist_ok=True)
    raw = os.path.join(args.out, "raw.jsonl")
    if os.path.exists(raw) and not args.only:
        os.rename(raw, raw + ".old")
    r = Runner(args)
    only = set(args.only.split(",")) if args.only else None

    def want(e):
        return only is None or e in only

    r.append(environment(args))
    threads_all = "1,2,3,4,5,6,7,8"

    if want("E1"):
        r.note("E1")
        for q in ("q1", "q6"):
            r.bench("E1", args.data, q, "row", reps=max(3, r.reps // 3))
            r.bench("E1", args.data, q, "vector")
            r.bench("E1", args.data, q, "handcoded")
    if want("E2"):
        r.note("E2")
        for q in ("q1", "q3", "q6"):
            r.bench("E2", args.data, q, "vector", threads=threads_all)
        for q in ("q1", "q6"):
            r.bench("E2", args.data, q, "handcoded")
        for rnd in (2, 3):
            r.note(f"E2-r{rnd}")
            for q in ("q1", "q3", "q6"):
                r.bench(f"E2-r{rnd}", args.data, q, "vector", threads="1,8")
    if want("E3"):
        r.note("E3")
        for m in (1024, 4096, 16384, 65536):
            r.bench("E3", args.data, "q1", "vector", threads=8, extra=["--morsel", str(m)])
    if want("E4"):
        r.note("E4")
        for b in (16, 64, 256, 1024, 2048, 4096, 16384, 65536):
            for q in ("q1", "q6"):
                r.bench("E4", args.data, q, "vector", extra=["--batch", str(b), "--morsel", "65536"])
    variants = prepare_variants(args) if (want("E5") or want("E6")) else {}
    if want("E5"):
        r.note("E5")
        for sort in (False, True):
            d = variants[(sort, 65536)]
            for q in ("q6", "q1"):
                r.bench("E5", d, q, "vector")
                r.bench("E5", d, q, "vector", extra=["--no-prune"])
                r.bench("E5", d, q, "vector", threads=8)
                r.bench("E5", d, q, "vector", threads=8, extra=["--no-prune"])
    if want("E6"):
        r.note("E6")
        for sort in (False, True):
            for block in BLOCK_SIZES:
                for q in ("q6", "q1"):
                    r.bench("E6", variants[(sort, block)], q, "vector")
    if want("E7"):
        r.note("E7")
        for q in ("q6", "q1"):
            for t in (1, 8):
                r.bench("E7", args.data, q, "vector", threads=t)
                r.bench("E7", args.data, q, "vector", threads=t, reps=min(r.reps, 7), extra=["--cold"])
                r.bench("E7", args.data, q, "vector", threads=t, reps=min(r.reps, 7), extra=["--cold", "--no-prefetch"])
    if want("E8"):
        r.note("E8")
        sh([args.graupel, "membw", "--mb", "1024", "--threads", threads_all, "--reps", "7", "--json", raw])
    if want("E9"):
        r.note("E9")
        for q in ("q1", "q3", "q6"):
            r.bench("E9", args.data, q, "vector", threads="1,2,4,8")
            sh([sys.executable, os.path.join(os.path.dirname(__file__), "duckdb_bench.py"), "--db",
                os.path.join(args.data, "tpch.duckdb"), "--queries", q, "--threads", "1,2,4,8", "--reps", str(r.reps),
                "--json", raw, "--label", "E9"])
    print(f"raw measurements in {raw}; now run: scripts/report.py --raw {raw}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
