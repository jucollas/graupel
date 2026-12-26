#include "tools/query_generator.h"

#include <algorithm>

namespace graupel {

namespace {

bool contains(const std::vector<std::string>& v, const std::string& s) {
  return std::find(v.begin(), v.end(), s) != v.end();
}

std::string join(const std::vector<std::string>& v, const char* sep) {
  std::string out;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i > 0) out += sep;
    out += v[i];
  }
  return out;
}

}  // namespace

QueryGenerator::QueryGenerator(std::shared_ptr<Table> table, std::string table_name, uint64_t seed,
                               GeneratorOptions opts)
    : table_(std::move(table)), table_name_(std::move(table_name)), rng_(seed), opts_(std::move(opts)) {
  const TableMeta& m = table_->meta();
  for (size_t c = 0; c < m.columns.size(); ++c) {
    const ColumnMeta& cm = m.columns[c];
    if (contains(opts_.exclude, cm.name)) continue;
    const int ci = static_cast<int>(c);
    columns_.push_back(ci);
    if (cm.type.is_numeric()) numeric_.push_back(ci);
    if (contains(opts_.group_keys, cm.name)) keys_.push_back(ci);
    if (contains(opts_.safe_factors, cm.name)) factors_.push_back(ci);
  }
  if (columns_.empty()) throw Error("query generator: no usable columns");
  if (m.rows == 0) throw Error("query generator: the table is empty");
}

int QueryGenerator::random_int(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng_); }
bool QueryGenerator::coin(double p) { return std::uniform_real_distribution<double>(0, 1)(rng_) < p; }
int QueryGenerator::pick(const std::vector<int>& from) { return from[static_cast<size_t>(random_int(0, static_cast<int>(from.size()) - 1))]; }

Value QueryGenerator::sample(int column) {
  const TableMeta& m = table_->meta();
  const size_t c = static_cast<size_t>(column);
  const size_t b = static_cast<size_t>(random_int(0, static_cast<int>(m.blocks.size()) - 1));
  const uint32_t r = static_cast<uint32_t>(random_int(0, static_cast<int>(m.blocks[b].rows) - 1));
  const ColumnMeta& cm = m.columns[c];
  switch (cm.type.id) {
    case TypeId::Int64: return Value::int64(table_->fixed<int64_t>(b, c)[r]);
    case TypeId::Decimal: return Value::decimal(table_->fixed<int64_t>(b, c)[r], cm.type.scale);
    case TypeId::Date: return Value::date(table_->fixed<int32_t>(b, c)[r]);
    case TypeId::Text: {
      if (cm.encoding == Encoding::Dict) return Value::text(cm.dict->values[table_->fixed<uint32_t>(b, c)[r]]);
      const uint32_t* off = table_->text_offsets(b, c);
      return Value::text(std::string(table_->text_bytes(b, c) + off[r], off[r + 1] - off[r]));
    }
    case TypeId::Double: break;
  }
  throw Error("query generator: unsupported column type");
}

ExprPtr QueryGenerator::constant_for(int column, bool perturb) {
  Value v = sample(column);
  if (perturb && coin(0.4)) {
    switch (v.type.id) {
      case TypeId::Int64:
      case TypeId::Decimal: v.i += random_int(-3, 3); break;
      case TypeId::Date: v.i += random_int(-40, 40); break;
      case TypeId::Text:
        // Values that are usually not in the column: exercises dictionary
        // lookups of missing strings and range comparisons between codes.
        if (coin(0.5) && !v.s.empty()) {
          v.s.resize(static_cast<size_t>(random_int(0, static_cast<int>(v.s.size()) - 1)));
        } else {
          v.s += coin(0.5) ? "~" : " ";
        }
        break;
      case TypeId::Double: break;
    }
  }
  return lit_value(std::move(v));
}

ExprPtr QueryGenerator::leaf() {
  const TableMeta& m = table_->meta();
  static constexpr CmpOp kOps[] = {CmpOp::Eq, CmpOp::Ne, CmpOp::Lt, CmpOp::Le, CmpOp::Gt, CmpOp::Ge};
  const CmpOp op = kOps[random_int(0, 5)];
  const int kind = random_int(0, 9);
  const int c = pick(columns_);
  const std::string& name = m.columns[static_cast<size_t>(c)].name;
  if (kind < 5) return compare(op, col(name), constant_for(c, true));
  if (kind < 6) return compare(op, constant_for(c, true), col(name));
  if (kind < 7) {
    ExprPtr a = constant_for(c, true);
    ExprPtr b = constant_for(c, true);
    if (b->value.compare(a->value) < 0) std::swap(a, b);
    return between(col(name), a, b);
  }
  if (kind < 8) {
    // Column against another column of the same logical kind.
    std::vector<int> same;
    const TypeId t = m.columns[static_cast<size_t>(c)].type.id;
    for (int o : columns_) {
      const TypeId u = m.columns[static_cast<size_t>(o)].type.id;
      const bool numeric = (t == TypeId::Int64 || t == TypeId::Decimal) && (u == TypeId::Int64 || u == TypeId::Decimal);
      if (o != c && (u == t || numeric)) same.push_back(o);
    }
    if (!same.empty()) return compare(op, col(name), col(m.columns[static_cast<size_t>(pick(same))].name));
    return compare(op, col(name), constant_for(c, true));
  }
  if (numeric_.empty()) return compare(op, col(name), constant_for(c, true));
  // Arithmetic on the left-hand side.
  const int n = pick(numeric_);
  const std::string& nname = m.columns[static_cast<size_t>(n)].name;
  ExprPtr lhs;
  switch (random_int(0, 2)) {
    case 0: lhs = add(col(nname), constant_for(n, false)); break;
    case 1: lhs = sub(col(nname), col(m.columns[static_cast<size_t>(pick(numeric_))].name)); break;
    default: lhs = mul(col(nname), lit_decimal(coin(0.5) ? "0.5" : "2")); break;
  }
  return compare(op, lhs, constant_for(n, true));
}

ExprPtr QueryGenerator::predicate(int depth) {
  if (depth >= opts_.max_depth || coin(0.45)) return leaf();
  switch (random_int(0, 4)) {
    case 0:
    case 1: {
      std::vector<ExprPtr> args;
      for (int i = random_int(2, 3); i > 0; --i) args.push_back(predicate(depth + 1));
      return and_(std::move(args));
    }
    case 2:
    case 3: {
      std::vector<ExprPtr> args;
      for (int i = random_int(2, 3); i > 0; --i) args.push_back(predicate(depth + 1));
      return or_(std::move(args));
    }
    default: return not_(predicate(depth + 1));
  }
}

ExprPtr QueryGenerator::numeric_value() {
  const TableMeta& m = table_->meta();
  auto name = [&](int c) { return m.columns[static_cast<size_t>(c)].name; };
  const int c = pick(numeric_);
  switch (random_int(0, 6)) {
    case 0:
    case 1:
    case 2: return col(name(c));
    case 3: return add(col(name(c)), col(name(pick(numeric_))));
    case 4: return sub(col(name(c)), constant_for(c, false));
    case 5:
      if (!factors_.empty()) return mul(col(name(c)), col(name(pick(factors_))));
      return col(name(c));
    default:
      if (!factors_.empty()) return mul(col(name(c)), sub(lit(1), col(name(pick(factors_)))));
      return col(name(c));
  }
}

Query QueryGenerator::next() {
  const TableMeta& m = table_->meta();
  std::vector<std::string> scan_cols;
  for (int c : columns_) scan_cols.push_back(m.columns[static_cast<size_t>(c)].name);
  Plan p = Plan::scan(table_name_, scan_cols);
  if (coin(opts_.filter_probability)) p = p.filter(predicate(0));

  std::vector<std::string> keys;
  if (!keys_.empty()) {
    std::vector<int> pool = keys_;
    std::shuffle(pool.begin(), pool.end(), rng_);
    const int k = random_int(0, std::min<int>(opts_.max_group_keys, static_cast<int>(pool.size())));
    for (int i = 0; i < k; ++i) keys.push_back(m.columns[static_cast<size_t>(pool[static_cast<size_t>(i)])].name);
  }

  std::vector<AggregateSpec> aggs;
  const int num_aggs = random_int(1, opts_.max_aggregates);
  for (int i = 0; i < num_aggs; ++i) {
    const std::string name = "a" + std::to_string(i);
    const int any = pick(columns_);
    const std::string any_name = m.columns[static_cast<size_t>(any)].name;
    const int kind = numeric_.empty() ? random_int(3, 5) : random_int(0, 6);
    switch (kind) {
      case 0: aggs.push_back(count_star(name)); break;
      case 1:
      case 2: aggs.push_back(sum(numeric_value(), name)); break;
      case 3: aggs.push_back(min(col(any_name), name)); break;
      case 4: aggs.push_back(max(col(any_name), name)); break;
      case 5: aggs.push_back(count(col(any_name), name)); break;
      default: aggs.push_back(avg(numeric_value(), name)); break;
    }
  }
  std::vector<SortKey> order;
  for (const std::string& k : keys) order.push_back({k, false});
  return Query{p.aggregate(keys, aggs), order, -1, {}};
}

std::string query_to_sql(const Query& q) {
  const PlanNode* n = &q.plan.node();
  const PlanNode* agg = nullptr;
  const PlanNode* filter = nullptr;
  if (n->kind == PlanKind::Aggregate) {
    agg = n;
    n = n->children[0].get();
  }
  if (n->kind == PlanKind::Filter) {
    filter = n;
    n = n->children[0].get();
  }
  if (n->kind != PlanKind::Scan) throw Error("query_to_sql supports Scan [-> Filter] [-> Aggregate] plans only");
  std::vector<std::string> items;
  if (agg != nullptr) {
    items = agg->group_by;
    for (const AggregateSpec& a : agg->aggregates) items.push_back(a.to_sql() + " AS " + a.name);
  } else {
    items = n->columns;
  }
  std::string sql = "SELECT " + join(items, ", ") + " FROM " + n->table;
  if (filter != nullptr) sql += " WHERE " + filter->predicate->to_sql();
  if (agg != nullptr && !agg->group_by.empty()) sql += " GROUP BY " + join(agg->group_by, ", ");
  if (!q.order_by.empty()) {
    std::vector<std::string> keys;
    for (const SortKey& k : q.order_by) keys.push_back(k.column + (k.descending ? " DESC" : ""));
    sql += " ORDER BY " + join(keys, ", ");
  }
  if (q.limit >= 0) sql += " LIMIT " + std::to_string(q.limit);
  return sql;
}

}  // namespace graupel
