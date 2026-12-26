// fuzz subcommand: random queries, vectorized engine vs row engine, and SQL +
// results written out for scripts/fuzz_duckdb.py to compare with DuckDB.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

#include "exec/engine.h"
#include "row/row_engine.h"
#include "tools/commands.h"
#include "tools/query_generator.h"

namespace graupel {

int cmd_fuzz(const Args& a) {
  Catalog catalog(a.require("data"));
  const std::string table = a.get("table", "lineitem");
  const std::string out = a.require("out");
  const int count = static_cast<int>(a.get_int("count", 100));
  const uint64_t seed = static_cast<uint64_t>(a.get_int("seed", 1));
  const int max_threads = static_cast<int>(a.get_int("max-threads", 8));
  std::filesystem::create_directories(out);

  GeneratorOptions g;
  if (table == "lineitem") {
    g.group_keys = {"l_returnflag", "l_linestatus", "l_shipmode", "l_shipinstruct", "l_linenumber"};
    g.safe_factors = {"l_discount", "l_tax", "l_quantity", "l_linenumber"};
  }
  QueryGenerator gen(catalog.table(table), table, seed, g);
  std::mt19937_64 rng(seed * 0x9e3779b97f4a7c15ULL + 1);
  auto pick = [&](std::initializer_list<uint32_t> v) { return *(v.begin() + std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng)); };

  int mismatches = 0;
  int errors = 0;
  for (int i = 0; i < count; ++i) {
    const Query q = gen.next();
    const std::string sql = query_to_sql(q);
    ExecOptions o;
    o.threads = std::uniform_int_distribution<int>(1, max_threads)(rng);
    o.batch_size = pick({1, 7, 64, 1000, 2048, 4096});
    o.morsel_rows = pick({100, 4096, 16384, 65536});
    o.pruning = std::uniform_int_distribution<int>(0, 1)(rng) == 1;

    ResultTable vec, row;
    std::string vec_err, row_err;
    try {
      vec = Engine(catalog, o).execute(q);
    } catch (const Error& e) {
      vec_err = e.what();
    }
    try {
      row = RowEngine(catalog, !o.pruning).execute(q);
    } catch (const Error& e) {
      row_err = e.what();
    }
    char name[32];
    std::snprintf(name, sizeof name, "q%04d", i);
    std::ofstream(out + "/" + name + ".sql") << sql << "\n";
    std::ofstream res(out + "/" + name + ".csv");
    if (!vec_err.empty() || !row_err.empty()) {
      ++errors;
      res << "ERROR: " << (vec_err.empty() ? row_err : vec_err) << "\n";
      if (vec_err.empty() != row_err.empty()) {
        ++mismatches;
        std::fprintf(stderr, "%s: only one engine failed (vector: '%s', row: '%s')\n  %s\n", name, vec_err.c_str(),
                     row_err.c_str(), sql.c_str());
      }
      continue;
    }
    res << vec.to_text();
    std::string why;
    if (!results_equal(vec, row, 1e-9, &why)) {
      ++mismatches;
      std::fprintf(stderr, "%s: vectorized and row engines disagree: %s\n  %s\n  (threads %d, batch %u, morsel %u)\n",
                   name, why.c_str(), sql.c_str(), o.threads, o.batch_size, o.morsel_rows);
    }
  }
  std::printf("fuzz: %d queries, %d engine mismatches, %d queries rejected with an error (written to %s)\n", count,
              mismatches, errors, out.c_str());
  return mismatches == 0 ? 0 : 2;
}

}  // namespace graupel
