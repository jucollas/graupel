// A tuple-at-a-time (Volcano / iterator model) engine over the same storage,
// plans and bound expressions as the vectorized engine. It exists for two
// reasons: as the "row by row" side of the row-versus-vectorized experiment,
// and as an independent implementation for differential testing.
//
// Every operator returns one row per next() call through a virtual call, and
// every expression node is interpreted once per row. That per-row
// interpretation overhead is exactly what vectorization amortizes over a
// batch. The engine is single-threaded and supports Scan, Filter, Project and
// Aggregate (no joins).
#pragma once

#include "exec/plan.h"
#include "exec/result.h"
#include "storage/table.h"

namespace graupel {

class RowEngine {
 public:
  explicit RowEngine(Catalog& catalog, bool pruning = true) : catalog_(catalog), pruning_(pruning) {}
  ResultTable execute(const Query& query);

 private:
  Catalog& catalog_;
  bool pruning_;
};

}  // namespace graupel
