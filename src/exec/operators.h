// Push-based physical operators.
//
// A pipeline is: scan -> zero or more streaming operators -> sink. Every
// worker thread builds its own chain of operator instances, so operators keep
// per-thread state (buffers, hash tables) without locks. The scan pushes
// batches into the first operator, and each operator pushes its output into
// the next. Sinks are pipeline breakers (aggregation, hash-join build,
// result collection): every thread fills a local sink, and after all threads
// are done the SinkGlobal combines the local states.
#pragma once

#include <memory>
#include <vector>

#include "common/thread_pool.h"
#include "common/util.h"
#include "exec/evaluator.h"
#include "exec/result.h"
#include "exec/vector.h"
#include "storage/table.h"

namespace graupel {

class Operator {
 public:
  virtual ~Operator() = default;
  virtual void push(Batch& batch) = 0;
  // Called once per thread after its last batch.
  virtual void finish() {}
};

class SinkGlobal {
 public:
  virtual ~SinkGlobal() = default;
  virtual std::unique_ptr<Operator> make_local(int thread_id) = 0;
  // Called once, on the coordinating thread, after every worker finished.
  // `locals[t]` is the sink filled by thread t.
  virtual void combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool& pool, int threads) = 0;
};

// A unit of scheduling: rows [begin, end) of one block.
struct Morsel {
  uint32_t block = 0;
  uint32_t begin = 0;
  uint32_t end = 0;
};

// Turns morsels into batches. Fixed-width columns are zero-copy views into
// the mapped file; plain text columns get a string_view array per batch.
class ScanState {
 public:
  ScanState(const Table& table, const std::vector<int>& columns, const InputSchema& schema, uint32_t batch_size);
  void run(const Morsel& morsel, Operator& next);

 private:
  const Table& table_;
  std::vector<int> columns_;
  uint32_t batch_size_;
  Batch batch_;
  std::vector<AlignedBuffer> text_views_;  // per column, used for plain text
};

class FilterOp final : public Operator {
 public:
  FilterOp(const BoundExpr& predicate, uint32_t capacity, Operator* next);
  void push(Batch& batch) override;
  void finish() override { next_->finish(); }

 private:
  ExprEvaluator eval_;
  AlignedBuffer sel_;
  Operator* next_;
};

// Computes a new list of columns. Column references are passed through
// without copying.
class ProjectOp final : public Operator {
 public:
  ProjectOp(const std::vector<const BoundExpr*>& exprs, uint32_t capacity, Operator* next);
  void push(Batch& batch) override;
  void finish() override { next_->finish(); }

 private:
  std::vector<const BoundExpr*> exprs_;
  std::vector<ExprEvaluator> evals_;
  Batch out_;
  Operator* next_;
};

// Materializes every row of its input (used for queries without
// aggregation, mainly in tests). Row order is not defined.
class CollectGlobal final : public SinkGlobal {
 public:
  explicit CollectGlobal(InputSchema schema) : schema_(std::move(schema)) {}
  std::unique_ptr<Operator> make_local(int thread_id) override;
  void combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool& pool, int threads) override;
  ResultTable result() const;

 private:
  InputSchema schema_;
  std::vector<std::vector<Value>> rows_;
};

// Converts the value at physical row `r` of a vector to a Value.
Value vector_value(const Vector& v, uint32_t r);

}  // namespace graupel
