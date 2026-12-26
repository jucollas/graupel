#include "exec/pruning.h"

namespace graupel {

namespace {

// Can some value v in [mn, mx] satisfy `v op c`?
template <class T>
bool range_may_match(CmpOp op, const T& mn, const T& mx, const T& c) {
  switch (op) {
    case CmpOp::Eq: return !(c < mn) && !(mx < c);
    case CmpOp::Ne: return !(mn == mx && mn == c);
    case CmpOp::Lt: return mn < c;
    case CmpOp::Le: return !(c < mn);
    case CmpOp::Gt: return c < mx;
    case CmpOp::Ge: return !(mx < c);
  }
  return true;
}

}  // namespace

bool block_may_match(const BoundExpr& pred, const BlockMeta& block, const std::vector<int>& scan_columns) {
  switch (pred.kind) {
    case BoundKind::ConstBool: return pred.bval;
    case BoundKind::And:
      for (const auto& a : pred.args) {
        if (!block_may_match(*a, block, scan_columns)) return false;
      }
      return true;
    case BoundKind::Or:
      for (const auto& a : pred.args) {
        if (block_may_match(*a, block, scan_columns)) return true;
      }
      return false;
    case BoundKind::Compare: {
      const BoundExpr& l = *pred.args[0];
      const BoundExpr& r = *pred.args[1];
      if (l.kind != BoundKind::Column || r.kind != BoundKind::Constant) return true;
      const ChunkMeta& chunk = block.chunks[static_cast<size_t>(scan_columns[static_cast<size_t>(l.column)])];
      if (l.phys == PhysType::Str) {
        if (r.phys != PhysType::Str) return true;
        return range_may_match<std::string>(pred.cmp, chunk.min_str, chunk.max_str, r.sval);
      }
      if (pred.compare_as_text) return true;
      return range_may_match<int64_t>(pred.cmp, chunk.min, chunk.max, r.ival);
    }
    default: return true;
  }
}

}  // namespace graupel
