// TPC-H-derived workload: table schemas, query plans for Q1, Q3 and Q6, and
// hand-written single-threaded loops for Q1 and Q6.
//
// These are queries *derived from* TPC-H (same text and data generator, run
// through DuckDB's tpch extension). Results are not official TPC-H results.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "exec/plan.h"
#include "storage/format.h"
#include "storage/table.h"

namespace graupel {

Schema tpch_schema(std::string_view table);
std::vector<std::string> tpch_tables();

Query tpch_query(std::string_view name);  // "q1", "q3" or "q6"
std::vector<std::string> tpch_query_names();
std::vector<std::string> tpch_query_tables(std::string_view name);

// Hand-written loops over the raw column arrays: the fastest single-threaded
// code we know how to write for the query, used as a lower bound for the
// engine's interpretation overhead. They depend on the data layout (for
// example Q1 needs dictionary-encoded flags) and skip overflow checks.
bool has_handcoded(std::string_view name);
ResultTable run_handcoded(std::string_view name, Catalog& catalog, bool pruning);

}  // namespace graupel
