// The vectorized, morsel-driven engine: planner + executor.
//
// Planning turns a logical Plan into pipelines (scan -> operators -> sink).
// Execution runs pipelines in dependency order; each pipeline runs on all
// threads at once:
//   1. Pruning: blocks whose zone maps cannot satisfy the filter that sits
//      directly on top of the scan are dropped before any work starts.
//   2. The remaining blocks are cut into morsels (row ranges).
//   3. Every thread repeatedly takes the next morsel from a shared atomic
//      counter, scans it in batches and pushes them through its own operator
//      chain. Fast threads simply take more morsels (dynamic load balancing).
//   4. The sink's combine step merges the thread-local states.
#pragma once

#include <string>
#include <vector>

#include "common/thread_pool.h"
#include "exec/plan.h"
#include "exec/result.h"
#include "storage/table.h"

namespace graupel {

struct ExecOptions {
  int threads = 1;
  uint32_t batch_size = kDefaultBatchSize;
  uint32_t morsel_rows = 16384;
  bool pruning = true;
  bool prefetch = true;  // read ahead the column chunks of upcoming blocks (cold data)
};

struct PipelineStats {
  std::string description;
  uint64_t blocks_total = 0;
  uint64_t blocks_pruned = 0;
  uint64_t rows_scanned = 0;  // rows in the blocks that were not pruned
  uint64_t morsels = 0;
  double run_ms = 0;      // parallel phase (all threads scanning)
  double combine_ms = 0;  // merging thread-local sink states
  std::vector<uint64_t> morsels_per_thread;
  std::vector<double> busy_ms_per_thread;
};

struct QueryStats {
  std::vector<PipelineStats> pipelines;
  double plan_ms = 0;
  double finalize_ms = 0;  // result materialization, ORDER BY, LIMIT
  double total_ms = 0;
};

class Engine {
 public:
  Engine(Catalog& catalog, ExecOptions options);

  ResultTable execute(const Query& query, QueryStats* stats = nullptr);
  // Physical pipelines of a query, for humans.
  std::string explain(const Query& query);

  ThreadPool& pool() { return pool_; }
  const ExecOptions& options() const { return options_; }

 private:
  Catalog& catalog_;
  ExecOptions options_;
  ThreadPool pool_;
};

}  // namespace graupel
