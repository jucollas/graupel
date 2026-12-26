// Random single-table queries for differential testing.
//
// Every generated query has the shape
//   SELECT keys..., aggregates... FROM t [WHERE predicate] GROUP BY keys ORDER BY keys
// and can be printed as SQL, so the same query can be run by graupel's
// engines, the test reference implementation and DuckDB. Constants are
// sampled from the table's own data (sometimes perturbed), so predicates hit
// interesting selectivities instead of being almost always true or false.
#pragma once

#include <memory>
#include <random>
#include <string>
#include <vector>

#include "exec/plan.h"
#include "storage/table.h"

namespace graupel {

struct GeneratorOptions {
  std::vector<std::string> group_keys;    // columns allowed in GROUP BY
  std::vector<std::string> safe_factors;  // numeric columns small enough to multiply with any other
  std::vector<std::string> exclude;       // columns never used
  int max_group_keys = 2;
  int max_aggregates = 4;
  int max_depth = 3;
  double filter_probability = 0.85;
};

class QueryGenerator {
 public:
  QueryGenerator(std::shared_ptr<Table> table, std::string table_name, uint64_t seed, GeneratorOptions opts);
  Query next();

 private:
  ExprPtr predicate(int depth);
  ExprPtr leaf();
  ExprPtr numeric_value();
  ExprPtr constant_for(int column, bool perturb);
  Value sample(int column);
  int pick(const std::vector<int>& from);
  int random_int(int lo, int hi);  // inclusive
  bool coin(double p);

  std::shared_ptr<Table> table_;
  std::string table_name_;
  std::mt19937_64 rng_;
  GeneratorOptions opts_;
  std::vector<int> columns_;
  std::vector<int> numeric_;
  std::vector<int> keys_;
  std::vector<int> factors_;
};

// SQL text for plans of the form Scan [-> Filter] [-> Aggregate].
std::string query_to_sql(const Query& q);

}  // namespace graupel
