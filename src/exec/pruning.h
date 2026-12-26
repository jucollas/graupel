// Zone-map pruning: decide from a block's per-column minimum and maximum
// whether any row of the block can satisfy a predicate.
#pragma once

#include <vector>

#include "exec/expr.h"
#include "storage/format.h"

namespace graupel {

// Returns false only when it is certain that no row of `block` satisfies
// `pred`; true means "must scan". `pred` is bound against the scan's output,
// and scan_columns[i] is the table column behind input column i.
//
// Only comparisons between a column and a constant are used (combined through
// AND and OR). Anything else, including NOT and comparisons on computed
// values, is treated as "may match", which keeps the answer conservative.
bool block_may_match(const BoundExpr& pred, const BlockMeta& block, const std::vector<int>& scan_columns);

}  // namespace graupel
