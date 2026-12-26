// Logical query plans, written directly in C++ (there is no SQL parser).
//
//   Query q{Plan::scan("lineitem", {"l_quantity", "l_shipdate"})
//               .filter(lt(col("l_shipdate"), lit_date("1995-01-01")))
//               .aggregate({}, {sum(col("l_quantity"), "qty")})};
//
// The planner (engine.cpp) splits a plan into pipelines at the pipeline
// breakers: the build side of a join and the aggregation.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "exec/aggregate.h"
#include "exec/expr.h"
#include "exec/hash_join.h"
#include "exec/result.h"

namespace graupel {

enum class PlanKind : uint8_t { Scan, Filter, Project, Join, Aggregate };

struct NamedExpr {
  std::string name;
  ExprPtr expr;
};

struct PlanNode {
  PlanKind kind = PlanKind::Scan;
  std::vector<std::shared_ptr<const PlanNode>> children;  // Join: {probe, build}

  std::string table;                 // Scan
  std::vector<std::string> columns;  // Scan
  ExprPtr predicate;                 // Filter
  std::vector<NamedExpr> projections;  // Project

  JoinType join_type = JoinType::Inner;  // Join
  std::string probe_key;
  std::string build_key;
  std::vector<std::string> payload;  // build columns appended to the probe rows

  std::vector<std::string> group_by;       // Aggregate
  std::vector<AggregateSpec> aggregates;   // Aggregate
};

class Plan {
 public:
  static Plan scan(std::string table, std::vector<std::string> columns);
  Plan filter(ExprPtr predicate) const;
  Plan project(std::vector<NamedExpr> exprs) const;
  // Inner join: rows of this plan (probe side) with a matching row of
  // `build`; the build key must be unique. Output: probe columns + payload.
  Plan join(const Plan& build, std::string probe_key, std::string build_key, std::vector<std::string> payload) const;
  // Semi join: rows of this plan that have at least one match in `build`.
  Plan semi_join(const Plan& build, std::string probe_key, std::string build_key) const;
  Plan aggregate(std::vector<std::string> group_by, std::vector<AggregateSpec> aggregates) const;

  const PlanNode& node() const { return *node_; }
  std::string to_string() const;  // indented tree

 private:
  explicit Plan(std::shared_ptr<const PlanNode> n) : node_(std::move(n)) {}
  std::shared_ptr<const PlanNode> node_;
};

struct Query {
  Plan plan;
  std::vector<SortKey> order_by;   // applied to the final result
  int64_t limit = -1;              // -1: no limit
  std::vector<std::string> output; // result columns and their order; empty keeps all
};

}  // namespace graupel
