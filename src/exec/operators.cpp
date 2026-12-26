#include "exec/operators.h"

#include <algorithm>

namespace graupel {

Value vector_value(const Vector& v, uint32_t r) {
  switch (v.phys) {
    case PhysType::I64:
      return v.type.id == TypeId::Int64 ? Value::int64(v.as<int64_t>()[r]) : Value::decimal(v.as<int64_t>()[r], v.type.scale);
    case PhysType::I32: return Value::date(v.as<int32_t>()[r]);
    case PhysType::U32: return Value::text(v.dict->values[v.as<uint32_t>()[r]]);
    case PhysType::Str: return Value::text(std::string(v.as<std::string_view>()[r]));
  }
  throw Error("internal: bad vector type");
}

// ---------------------------------------------------------------------------
// Scan

ScanState::ScanState(const Table& table, const std::vector<int>& columns, const InputSchema& schema,
                     uint32_t batch_size)
    : table_(table), columns_(columns), batch_size_(batch_size) {
  batch_.cols.resize(columns.size());
  text_views_.resize(columns.size());
  for (size_t i = 0; i < columns.size(); ++i) {
    batch_.cols[i].type = schema[i].type;
    batch_.cols[i].phys = schema[i].phys;
    batch_.cols[i].dict = schema[i].dict;
    if (schema[i].phys == PhysType::Str) text_views_[i].reserve(batch_size * sizeof(std::string_view));
  }
}

void ScanState::run(const Morsel& m, Operator& next) {
  for (uint32_t start = m.begin; start < m.end; start += batch_size_) {
    const uint32_t n = std::min(batch_size_, m.end - start);
    for (size_t i = 0; i < columns_.size(); ++i) {
      const size_t c = static_cast<size_t>(columns_[i]);
      Vector& v = batch_.cols[i];
      switch (v.phys) {
        case PhysType::I64: v.data = table_.fixed<int64_t>(m.block, c) + start; break;
        case PhysType::I32: v.data = table_.fixed<int32_t>(m.block, c) + start; break;
        case PhysType::U32: v.data = table_.fixed<uint32_t>(m.block, c) + start; break;
        case PhysType::Str: {
          const uint32_t* offsets = table_.text_offsets(m.block, c) + start;
          const char* bytes = table_.text_bytes(m.block, c);
          std::string_view* views = text_views_[i].as<std::string_view>();
          for (uint32_t r = 0; r < n; ++r) views[r] = std::string_view(bytes + offsets[r], offsets[r + 1] - offsets[r]);
          v.data = views;
          break;
        }
      }
    }
    batch_.size = n;
    batch_.sel = nullptr;
    batch_.count = n;
    next.push(batch_);
  }
}

// ---------------------------------------------------------------------------
// Filter

FilterOp::FilterOp(const BoundExpr& predicate, uint32_t capacity, Operator* next)
    : eval_(predicate, capacity), sel_(capacity * sizeof(uint32_t)), next_(next) {}

void FilterOp::push(Batch& batch) {
  uint32_t* out = sel_.as<uint32_t>();
  const uint32_t k = eval_.select(batch, batch.sel, batch.count, out);
  if (k == 0) return;
  // Keep dense batches dense when every row passes: dense loops are cheaper.
  if (!(batch.sel == nullptr && k == batch.count)) {
    batch.sel = out;
    batch.count = k;
  }
  next_->push(batch);
}

// ---------------------------------------------------------------------------
// Project

ProjectOp::ProjectOp(const std::vector<const BoundExpr*>& exprs, uint32_t capacity, Operator* next)
    : exprs_(exprs), next_(next) {
  evals_.reserve(exprs.size());
  for (const BoundExpr* e : exprs) evals_.emplace_back(*e, capacity);
  out_.cols.resize(exprs.size());
}

void ProjectOp::push(Batch& batch) {
  for (size_t i = 0; i < exprs_.size(); ++i) {
    out_.cols[i] = exprs_[i]->kind == BoundKind::Column ? batch.cols[static_cast<size_t>(exprs_[i]->column)]
                                                        : evals_[i].eval(batch, batch.sel, batch.count);
  }
  out_.size = batch.size;
  out_.sel = batch.sel;
  out_.count = batch.count;
  next_->push(out_);
}

// ---------------------------------------------------------------------------
// Collect

namespace {

class CollectLocal final : public Operator {
 public:
  void push(Batch& batch) override {
    for_each_active(batch.sel, batch.count, [&](uint32_t r) {
      std::vector<Value> row;
      row.reserve(batch.cols.size());
      for (const Vector& v : batch.cols) row.push_back(vector_value(v, r));
      rows.push_back(std::move(row));
    });
  }
  std::vector<std::vector<Value>> rows;
};

}  // namespace

std::unique_ptr<Operator> CollectGlobal::make_local(int) { return std::make_unique<CollectLocal>(); }

void CollectGlobal::combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool&, int) {
  for (auto& l : locals) {
    auto& rows = static_cast<CollectLocal&>(*l).rows;
    for (auto& r : rows) rows_.push_back(std::move(r));
    rows.clear();
  }
}

ResultTable CollectGlobal::result() const {
  ResultTable t;
  for (const ColumnInfo& c : schema_) {
    t.names.push_back(c.name);
    t.types.push_back(c.type);
  }
  t.rows = rows_;
  return t;
}

}  // namespace graupel
