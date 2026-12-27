#include <exception>
#include <iostream>
#include <string>

#include "tools/commands.h"

namespace {

constexpr const char* kUsage = R"(graupel: a small columnar, vectorized, morsel-parallel query engine

usage: graupel <command> [options]

commands:
  load    Convert a delimited text file into a graupel table file.
            --schema tpch:<table> | "name:type,..."   --csv FILE   --out FILE
            [--delimiter '|'] [--header] [--block-rows 65536] [--sort-by COLUMN]
            [--no-dict] [--dict-max 65536] [--columns a,b,c]
  info    Describe a table file.
            --table FILE [--column NAME]   (per-block zone maps of one column)
  query   Run a TPC-H-derived query and print the result.
            --data DIR --query q1|q3|q6 [--engine vector|row|handcoded]
            [--threads N] [--batch N] [--morsel N] [--no-prune] [--no-prefetch] [--stats] [--explain]
  bench   Time a query (repetitions, median and spread, JSON output).
            --data DIR --query q1|q3|q6 [--engine vector|row|handcoded]
            [--threads 1,2,4,8] [--batch 2048] [--morsel 16384] [--reps 10]
            [--warmup 2] [--no-prune] [--no-prefetch] [--cold] [--counters] [--json FILE] [--label TEXT]
  fuzz    Generate random queries, check vectorized == row engine, and write
          SQL + results for comparison against DuckDB.
            --data DIR --out DIR [--table lineitem] [--count 100] [--seed 1] [--max-threads 8]
  membw   Measure memory read bandwidth with 1..N threads.
            [--mb 1024] [--threads 1,2,4,8] [--reps 5] [--json FILE]
)";

}  // namespace

int main(int argc, char** argv) {
  using namespace graupel;
  if (argc < 2 || std::string(argv[1]) == "--help" || std::string(argv[1]) == "help") {
    std::cout << kUsage;
    return argc < 2 ? 1 : 0;
  }
  const std::string cmd = argv[1];
  try {
    if (cmd == "load") {
      return cmd_load(Args(argc, argv, 2,
                           {"schema", "csv", "out", "delimiter", "header", "block-rows", "sort-by", "no-dict",
                            "dict-max", "columns"}));
    }
    if (cmd == "info") return cmd_info(Args(argc, argv, 2, {"table", "column"}));
    if (cmd == "query") {
      return cmd_query(Args(argc, argv, 2,
                            {"data", "query", "engine", "threads", "batch", "morsel", "no-prune", "no-prefetch", "stats", "explain"}));
    }
    if (cmd == "bench") {
      return cmd_bench(Args(argc, argv, 2,
                            {"data", "query", "engine", "threads", "batch", "morsel", "reps", "warmup", "no-prune", "no-prefetch",
                             "cold", "counters", "json", "label"}));
    }
    if (cmd == "fuzz") return cmd_fuzz(Args(argc, argv, 2, {"data", "out", "table", "count", "seed", "max-threads"}));
    if (cmd == "membw") return cmd_membw(Args(argc, argv, 2, {"mb", "threads", "reps", "json"}));
    std::cerr << "unknown command '" << cmd << "'\n\n" << kUsage;
    return 1;
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
}
