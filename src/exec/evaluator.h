// Vectorized expression evaluation.
//
// An ExprEvaluator belongs to one thread and one bound expression. It keeps
// one output buffer per node, sized for a full batch, so evaluating a batch
// allocates nothing. Two entry points:
//   eval():   computes a value expression for the active rows and returns a
//             Vector (a column reference returns the input vector unchanged).
//   select(): evaluates a predicate and writes the active rows that pass to
//             `out` (ascending). AND refines the selection child by child, so
//             later conjuncts only look at rows that passed earlier ones.
#pragma once

#include <vector>

#include "common/util.h"
#include "exec/expr.h"
#include "exec/vector.h"

namespace graupel {

class ExprEvaluator {
 public:
  ExprEvaluator(const BoundExpr& expr, uint32_t capacity);

  Vector eval(const Batch& batch, const uint32_t* sel, uint32_t n);
  // `out` must have room for `n` entries; it may be the same array as `sel`.
  uint32_t select(const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out);

 private:
  struct Node {
    const BoundExpr* expr = nullptr;
    std::vector<Node> kids;
    AlignedBuffer values;  // computed values / decoded text of the left operand
    AlignedBuffer aux;     // selection scratch / decoded text of the right operand
    AlignedBuffer mask;    // OR: one byte per physical row, kept zeroed
  };

  void build(Node& node, const BoundExpr& expr);
  Vector eval_node(Node& node, const Batch& batch, const uint32_t* sel, uint32_t n);
  uint32_t select_node(Node& node, const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out);
  uint32_t select_compare(Node& node, const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out);
  const std::string_view* text_view(Node& kid, AlignedBuffer& scratch, const Batch& batch, const uint32_t* sel,
                                    uint32_t n);

  Node root_;
  uint32_t capacity_;
};

}  // namespace graupel
