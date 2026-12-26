#include "row/row_engine.h"

#include <memory>

#include "exec/aggregate.h"
#include "exec/pruning.h"

namespace graupel {

namespace {

// One value of a row. Integers, decimals, dates and dictionary codes use `i`;
// plain text uses `s`.
struct Datum {
  int64_t i = 0;
  std::string_view s;
};

int64_t eval_int(const BoundExpr& e, const Datum* row) {
  switch (e.kind) {
    case BoundKind::Column: return row[e.column].i;
    case BoundKind::Constant: return e.ival;
    case BoundKind::Arith: {
      const int64_t a = eval_int(*e.args[0], row);
      const int64_t b = eval_int(*e.args[1], row);
      int64_t r = 0;
      bool overflow = false;
      switch (e.arith) {
        case ArithOp::Add: overflow = __builtin_add_overflow(a, b, &r); break;
        case ArithOp::Sub: overflow = __builtin_sub_overflow(a, b, &r); break;
        case ArithOp::Mul: overflow = __builtin_mul_overflow(a, b, &r); break;
      }
      if (overflow) throw Error("integer overflow while evaluating " + e.to_string());
      return r;
    }
    default: break;
  }
  throw Error("internal: predicate evaluated as a value");
}

std::string_view eval_text(const BoundExpr& e, const Datum* row) {
  switch (e.kind) {
    case BoundKind::Column:
      if (e.phys == PhysType::U32) return e.dict->values[static_cast<size_t>(row[e.column].i)];
      return row[e.column].s;
    case BoundKind::Constant: return e.sval;
    default: break;
  }
  throw Error("internal: bad text expression");
}

bool eval_pred(const BoundExpr& e, const Datum* row) {
  switch (e.kind) {
    case BoundKind::ConstBool: return e.bval;
    case BoundKind::And:
      for (const auto& a : e.args) {
        if (!eval_pred(*a, row)) return false;
      }
      return true;
    case BoundKind::Or:
      for (const auto& a : e.args) {
        if (eval_pred(*a, row)) return true;
      }
      return false;
    case BoundKind::Not: return !eval_pred(*e.args[0], row);
    case BoundKind::Compare: {
      int c = 0;
      if (e.compare_as_text) {
        const int r = eval_text(*e.args[0], row).compare(eval_text(*e.args[1], row));
        c = r < 0 ? -1 : (r > 0 ? 1 : 0);
      } else {
        const int64_t a = eval_int(*e.args[0], row);
        const int64_t b = eval_int(*e.args[1], row);
        c = a < b ? -1 : (b < a ? 1 : 0);
      }
      return apply_cmp(e.cmp, c);
    }
    default: break;
  }
  throw Error("internal: value evaluated as a predicate");
}

class RowOp {
 public:
  virtual ~RowOp() = default;
  // Writes the next row into `row` (one Datum per schema column).
  virtual bool next(Datum* row) = 0;
  InputSchema schema;
};

class RowScan final : public RowOp {
 public:
  RowScan(std::shared_ptr<Table> table, std::vector<int> columns, InputSchema s)
      : table_(std::move(table)), columns_(std::move(columns)) {
    schema = std::move(s);
    ptr_.resize(columns_.size());
    bytes_.resize(columns_.size());
  }

  void set_prune(const BoundExpr* pred) { prune_ = pred; }
  bool has_prune() const { return prune_ != nullptr; }

  bool next(Datum* row) override {
    const TableMeta& meta = table_->meta();
    while (row_ >= rows_) {
      if (next_block_ >= meta.blocks.size()) return false;
      const size_t b = next_block_++;
      if (prune_ != nullptr && !block_may_match(*prune_, meta.blocks[b], columns_)) continue;
      rows_ = meta.blocks[b].rows;
      row_ = 0;
      for (size_t c = 0; c < columns_.size(); ++c) {
        const size_t col = static_cast<size_t>(columns_[c]);
        ptr_[c] = table_->chunk(b, col);
        if (schema[c].phys == PhysType::Str) bytes_[c] = table_->text_bytes(b, col);
      }
    }
    for (size_t c = 0; c < columns_.size(); ++c) {
      switch (schema[c].phys) {
        case PhysType::I64: row[c].i = reinterpret_cast<const int64_t*>(ptr_[c])[row_]; break;
        case PhysType::I32: row[c].i = reinterpret_cast<const int32_t*>(ptr_[c])[row_]; break;
        case PhysType::U32: row[c].i = reinterpret_cast<const uint32_t*>(ptr_[c])[row_]; break;
        case PhysType::Str: {
          const uint32_t* off = reinterpret_cast<const uint32_t*>(ptr_[c]);
          row[c].s = std::string_view(bytes_[c] + off[row_], off[row_ + 1] - off[row_]);
          break;
        }
      }
    }
    ++row_;
    return true;
  }

 private:
  std::shared_ptr<Table> table_;
  std::vector<int> columns_;
  const BoundExpr* prune_ = nullptr;
  size_t next_block_ = 0;
  uint32_t rows_ = 0;
  uint32_t row_ = 0;
  std::vector<const std::byte*> ptr_;
  std::vector<const char*> bytes_;
};

class RowFilter final : public RowOp {
 public:
  RowFilter(std::unique_ptr<RowOp> child, const BoundExpr* pred) : child_(std::move(child)), pred_(pred) {
    schema = child_->schema;
  }
  bool next(Datum* row) override {
    while (child_->next(row)) {
      if (eval_pred(*pred_, row)) return true;
    }
    return false;
  }

 private:
  std::unique_ptr<RowOp> child_;
  const BoundExpr* pred_;
};

class RowProject final : public RowOp {
 public:
  RowProject(std::unique_ptr<RowOp> child, std::vector<const BoundExpr*> exprs, InputSchema s)
      : child_(std::move(child)), exprs_(std::move(exprs)), in_(child_->schema.size()) {
    schema = std::move(s);
  }
  bool next(Datum* row) override {
    if (!child_->next(in_.data())) return false;
    for (size_t i = 0; i < exprs_.size(); ++i) {
      const BoundExpr& e = *exprs_[i];
      if (e.phys == PhysType::Str) {
        row[i].s = eval_text(e, in_.data());
      } else {
        row[i].i = eval_int(e, in_.data());
      }
    }
    return true;
  }

 private:
  std::unique_ptr<RowOp> child_;
  std::vector<const BoundExpr*> exprs_;
  std::vector<Datum> in_;
};

class Builder {
 public:
  Builder(Catalog& catalog, bool pruning) : catalog_(catalog), pruning_(pruning) {}

  std::unique_ptr<RowOp> build(const PlanNode& n) {
    switch (n.kind) {
      case PlanKind::Scan: {
        auto table = catalog_.table(n.table);
        const TableMeta& meta = table->meta();
        std::vector<int> cols;
        InputSchema schema;
        for (const std::string& name : n.columns) {
          const int idx = meta.find_column(name);
          if (idx < 0) throw Error("table '" + n.table + "' has no column '" + name + "'");
          const ColumnMeta& cm = meta.columns[static_cast<size_t>(idx)];
          cols.push_back(idx);
          schema.push_back({cm.name, cm.type, physical_type(cm.type, cm.encoding), cm.dict.get()});
        }
        return std::make_unique<RowScan>(std::move(table), std::move(cols), std::move(schema));
      }
      case PlanKind::Filter: {
        auto child = build(*n.children[0]);
        const BoundExpr* pred = own(bind_predicate(*n.predicate, child->schema));
        if (auto* scan = dynamic_cast<RowScan*>(child.get()); scan != nullptr && pruning_ && !scan->has_prune()) {
          scan->set_prune(pred);
        }
        return std::make_unique<RowFilter>(std::move(child), pred);
      }
      case PlanKind::Project: {
        auto child = build(*n.children[0]);
        std::vector<const BoundExpr*> exprs;
        InputSchema schema;
        for (const NamedExpr& ne : n.projections) {
          const BoundExpr* e = own(bind_value(*ne.expr, child->schema));
          exprs.push_back(e);
          schema.push_back({ne.name, e->type, e->phys, e->dict});
        }
        return std::make_unique<RowProject>(std::move(child), std::move(exprs), std::move(schema));
      }
      case PlanKind::Join: throw Error("the row engine does not support joins");
      case PlanKind::Aggregate: throw Error("an aggregation must be the root of the plan");
    }
    throw Error("internal: unknown plan node");
  }

 private:
  const BoundExpr* own(BoundExprPtr e) {
    owned_.push_back(std::move(e));
    return owned_.back().get();
  }
  Catalog& catalog_;
  bool pruning_;
  std::vector<BoundExprPtr> owned_;
};

ResultTable run_aggregate(const PlanNode& root, RowOp& child) {
  std::vector<int> key_cols;
  std::vector<GroupKeyInfo> keys;
  for (const std::string& k : root.group_by) {
    const int idx = find_column(child.schema, k);
    if (idx < 0) throw Error("GROUP BY: unknown column '" + k + "'");
    const ColumnInfo& c = child.schema[static_cast<size_t>(idx)];
    key_cols.push_back(idx);
    keys.push_back({c.name, c.type, c.phys, c.dict});
  }
  std::vector<BoundAggregate> aggs;
  for (const AggregateSpec& a : root.aggregates) aggs.push_back(bind_aggregate(a, child.schema));

  std::unique_ptr<GroupTable> table;
  AggStates states(&aggs);
  if (keys.empty()) {
    states.resize(1);
  } else {
    table = std::make_unique<GroupTable>(keys);
  }
  std::vector<Datum> row(child.schema.size());
  std::vector<int64_t> fixed(keys.size());
  std::vector<std::string_view> text(keys.size());
  while (child.next(row.data())) {
    uint32_t g = 0;
    if (table) {
      for (size_t k = 0; k < keys.size(); ++k) {
        const Datum& d = row[static_cast<size_t>(key_cols[k])];
        if (keys[k].phys == PhysType::Str) {
          text[k] = d.s;
        } else {
          fixed[k] = d.i;
        }
      }
      g = table->find_or_insert_row(fixed.data(), text.data());
      states.resize(table->size());
    }
    states.add_count_row(g);
    for (size_t a = 0; a < aggs.size(); ++a) {
      if (!AggStates::needs_values(aggs[a].func)) continue;
      const BoundExpr& arg = *aggs[a].arg;
      if (arg.phys == PhysType::Str) {
        states.update_row(a, g, 0, eval_text(arg, row.data()));
      } else {
        states.update_row(a, g, eval_int(arg, row.data()), {});
      }
    }
  }
  return make_aggregate_result(keys, table.get(), aggs, states);
}

Value datum_value(const ColumnInfo& c, const Datum& d) {
  switch (c.phys) {
    case PhysType::I64: return c.type.id == TypeId::Int64 ? Value::int64(d.i) : Value::decimal(d.i, c.type.scale);
    case PhysType::I32: return Value::date(static_cast<int32_t>(d.i));
    case PhysType::U32: return Value::text(c.dict->values[static_cast<size_t>(d.i)]);
    case PhysType::Str: return Value::text(std::string(d.s));
  }
  throw Error("internal: bad datum");
}

}  // namespace

ResultTable RowEngine::execute(const Query& query) {
  Builder builder(catalog_, pruning_);
  const PlanNode& root = query.plan.node();
  ResultTable result;
  if (root.kind == PlanKind::Aggregate) {
    auto child = builder.build(*root.children[0]);
    result = run_aggregate(root, *child);
  } else {
    auto child = builder.build(root);
    for (const ColumnInfo& c : child->schema) {
      result.names.push_back(c.name);
      result.types.push_back(c.type);
    }
    std::vector<Datum> row(child->schema.size());
    while (child->next(row.data())) {
      std::vector<Value> out;
      for (size_t c = 0; c < row.size(); ++c) out.push_back(datum_value(child->schema[c], row[c]));
      result.rows.push_back(std::move(out));
    }
  }
  if (!query.order_by.empty()) result.sort_by(query.order_by);
  result.limit(query.limit);
  if (!query.output.empty()) result.select(query.output);
  return result;
}

}  // namespace graupel
