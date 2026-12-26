// An independent, deliberately simple implementation of query semantics used
// as the oracle in differential tests. It interprets the *unbound* plan and
// expressions directly on materialized rows of Values with exact 128-bit
// decimal arithmetic. It shares no code with the engines' binder, storage,
// evaluators or hash tables, so a bug there shows up as a mismatch.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "exec/plan.h"
#include "exec/result.h"
#include "storage/format.h"

namespace ref {

struct Table {
  graupel::Schema schema;
  std::vector<std::vector<graupel::Value>> rows;
};
using Catalog = std::map<std::string, Table>;

Table from_columns(const graupel::Schema& schema, const std::vector<graupel::ColumnData>& columns);

// Throws graupel::Error where the engines must also fail (integer overflow,
// duplicate build keys in an inner join).
graupel::ResultTable execute(const Catalog& catalog, const graupel::Query& query);

// Evaluates a predicate on one row of a table with the given schema.
bool eval_predicate(const graupel::Expr& e, const graupel::Schema& schema, const std::vector<graupel::Value>& row);

}  // namespace ref
