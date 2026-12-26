#include "reference.h"

#include <algorithm>
#include <limits>

namespace ref {

using namespace graupel;

namespace {

struct Relation {
  std::vector<std::string> names;
  std::vector<Type> types;
  std::vector<std::vector<Value>> rows;

  size_t index(const std::string& name) const {
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i] == name) return i;
    }
    throw Error("reference: unknown column " + name);
  }
};

int128_t in_int64_range(int128_t v) {
  if (v > std::numeric_limits<int64_t>::max() || v < std::numeric_limits<int64_t>::min()) {
    throw Error("integer overflow (reference)");
  }
  return v;
}

int128_t pow10(int e) {
  int128_t p = 1;
  for (int i = 0; i < e; ++i) p *= 10;
  return p;
}

Type type_of(const Expr& e, const Relation& rel) {
  switch (e.kind) {
    case ExprKind::Column: return rel.types[rel.index(e.column)];
    case ExprKind::Constant: return e.value.type;
    case ExprKind::Arith: {
      const Type a = type_of(*e.args[0], rel);
      const Type b = type_of(*e.args[1], rel);
      const int s = e.arith == ArithOp::Mul ? a.scale + b.scale : std::max(a.scale, b.scale);
      return a.id == TypeId::Int64 && b.id == TypeId::Int64 ? Type::int64() : Type::decimal(s);
    }
    default: return Type::int64();
  }
}

Value eval(const Expr& e, const Relation& rel, const std::vector<Value>& row) {
  switch (e.kind) {
    case ExprKind::Column: return row[rel.index(e.column)];
    case ExprKind::Constant: return e.value;
    case ExprKind::Arith: {
      const Value a = eval(*e.args[0], rel, row);
      const Value b = eval(*e.args[1], rel, row);
      const bool both_int = a.type.id == TypeId::Int64 && b.type.id == TypeId::Int64;
      int128_t r = 0;
      int scale = 0;
      if (e.arith == ArithOp::Mul) {
        scale = a.type.scale + b.type.scale;
        r = in_int64_range(a.i * b.i);
      } else {
        scale = std::max(a.type.scale, b.type.scale);
        const int128_t x = in_int64_range(a.i * pow10(scale - a.type.scale));
        const int128_t y = in_int64_range(b.i * pow10(scale - b.type.scale));
        r = in_int64_range(e.arith == ArithOp::Add ? x + y : x - y);
      }
      return both_int ? Value::int64(static_cast<int64_t>(r)) : Value::decimal(r, scale);
    }
    default: break;
  }
  throw Error("reference: predicate used as a value");
}

int compare_values(const Value& a, const Value& b) {
  if (a.type.id == TypeId::Text) {
    const int c = a.s.compare(b.s);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
  }
  const int s = std::max(a.type.scale, b.type.scale);
  const int128_t x = a.i * pow10(s - a.type.scale);
  const int128_t y = b.i * pow10(s - b.type.scale);
  return x < y ? -1 : (y < x ? 1 : 0);
}

bool eval_pred(const Expr& e, const Relation& rel, const std::vector<Value>& row) {
  switch (e.kind) {
    case ExprKind::And:
      for (const auto& a : e.args) {
        if (!eval_pred(*a, rel, row)) return false;
      }
      return true;
    case ExprKind::Or:
      for (const auto& a : e.args) {
        if (eval_pred(*a, rel, row)) return true;
      }
      return false;
    case ExprKind::Not: return !eval_pred(*e.args[0], rel, row);
    case ExprKind::Compare: {
      const int c = compare_values(eval(*e.args[0], rel, row), eval(*e.args[1], rel, row));
      switch (e.cmp) {
        case CmpOp::Eq: return c == 0;
        case CmpOp::Ne: return c != 0;
        case CmpOp::Lt: return c < 0;
        case CmpOp::Le: return c <= 0;
        case CmpOp::Gt: return c > 0;
        case CmpOp::Ge: return c >= 0;
      }
      return false;
    }
    default: break;
  }
  throw Error("reference: value used as a predicate");
}

struct RowLess {
  bool operator()(const std::vector<Value>& a, const std::vector<Value>& b) const {
    for (size_t i = 0; i < a.size(); ++i) {
      const int c = a[i].compare(b[i]);
      if (c != 0) return c < 0;
    }
    return false;
  }
};

struct Acc {
  int64_t count = 0;
  int128_t sum = 0;
  Value best;
  bool has = false;
};

ResultTable aggregate(const PlanNode& n, const Relation& in) {
  std::vector<size_t> keys;
  for (const std::string& k : n.group_by) keys.push_back(in.index(k));
  const size_t num_aggs = n.aggregates.size();
  std::map<std::vector<Value>, std::vector<Acc>, RowLess> groups;
  for (const auto& row : in.rows) {
    std::vector<Value> key;
    for (size_t k : keys) key.push_back(row[k]);
    auto& accs = groups[key];
    accs.resize(num_aggs);
    for (size_t a = 0; a < num_aggs; ++a) {
      const AggregateSpec& spec = n.aggregates[a];
      Acc& acc = accs[a];
      ++acc.count;
      if (spec.func == AggFunc::Sum || spec.func == AggFunc::Avg) {
        acc.sum += eval(*spec.arg, in, row).i;
      } else if (spec.func == AggFunc::Min || spec.func == AggFunc::Max) {
        Value v = eval(*spec.arg, in, row);
        const int c = acc.has ? compare_values(v, acc.best) : 0;
        if (!acc.has || (spec.func == AggFunc::Min ? c < 0 : c > 0)) {
          acc.best = std::move(v);
          acc.has = true;
        }
      }
    }
  }
  if (keys.empty() && groups.empty()) groups[{}].resize(num_aggs);

  ResultTable t;
  for (size_t k : keys) {
    t.names.push_back(in.names[k]);
    t.types.push_back(in.types[k]);
  }
  std::vector<Type> arg_types(num_aggs);
  for (size_t a = 0; a < num_aggs; ++a) {
    const AggregateSpec& spec = n.aggregates[a];
    if (spec.arg) arg_types[a] = type_of(*spec.arg, in);
    Type rt = Type::int64();
    if (spec.func == AggFunc::Sum) rt = arg_types[a].id == TypeId::Int64 ? Type::int64() : Type::decimal(arg_types[a].scale);
    if (spec.func == AggFunc::Avg) rt = Type::f64();
    if (spec.func == AggFunc::Min || spec.func == AggFunc::Max) rt = arg_types[a];
    t.names.push_back(spec.name);
    t.types.push_back(rt);
  }
  for (const auto& [key, accs] : groups) {
    std::vector<Value> row = key;
    for (size_t a = 0; a < num_aggs; ++a) {
      const Acc& acc = accs[a];
      const Type rt = t.types[keys.size() + a];
      switch (n.aggregates[a].func) {
        case AggFunc::CountStar:
        case AggFunc::Count: row.push_back(Value::int64(acc.count)); break;
        case AggFunc::Sum: {
          if (acc.count == 0) {
            row.push_back(Value::null(rt));
          } else {
            Value v;
            v.type = rt;
            v.i = acc.sum;
            row.push_back(v);
          }
          break;
        }
        case AggFunc::Avg:
          row.push_back(acc.count == 0 ? Value::null(rt)
                                       : Value::f64(static_cast<double>(acc.sum) / static_cast<double>(acc.count) /
                                                    static_cast<double>(pow10(arg_types[a].scale))));
          break;
        case AggFunc::Min:
        case AggFunc::Max: row.push_back(acc.count == 0 ? Value::null(rt) : acc.best); break;
      }
    }
    t.rows.push_back(std::move(row));
  }
  return t;
}

Relation run(const PlanNode& n, const Catalog& catalog) {
  switch (n.kind) {
    case PlanKind::Scan: {
      const Table& table = catalog.at(n.table);
      Relation rel;
      std::vector<size_t> idx;
      for (const std::string& c : n.columns) {
        bool found = false;
        for (size_t i = 0; i < table.schema.size(); ++i) {
          if (table.schema[i].name == c) {
            idx.push_back(i);
            rel.names.push_back(c);
            rel.types.push_back(table.schema[i].type);
            found = true;
          }
        }
        if (!found) throw Error("reference: unknown column " + c);
      }
      for (const auto& row : table.rows) {
        std::vector<Value> r;
        for (size_t i : idx) r.push_back(row[i]);
        rel.rows.push_back(std::move(r));
      }
      return rel;
    }
    case PlanKind::Filter: {
      Relation rel = run(*n.children[0], catalog);
      std::vector<std::vector<Value>> kept;
      for (auto& row : rel.rows) {
        if (eval_pred(*n.predicate, rel, row)) kept.push_back(std::move(row));
      }
      rel.rows = std::move(kept);
      return rel;
    }
    case PlanKind::Project: {
      const Relation in = run(*n.children[0], catalog);
      Relation out;
      for (const NamedExpr& ne : n.projections) {
        out.names.push_back(ne.name);
        out.types.push_back(type_of(*ne.expr, in));
      }
      for (const auto& row : in.rows) {
        std::vector<Value> r;
        for (const NamedExpr& ne : n.projections) r.push_back(eval(*ne.expr, in, row));
        out.rows.push_back(std::move(r));
      }
      return out;
    }
    case PlanKind::Join: {
      Relation probe = run(*n.children[0], catalog);
      const Relation build = run(*n.children[1], catalog);
      const size_t pk = probe.index(n.probe_key);
      const size_t bk = build.index(n.build_key);
      std::map<int128_t, size_t> index;
      for (size_t r = 0; r < build.rows.size(); ++r) {
        const int128_t key = build.rows[r][bk].i;
        if (n.join_type == JoinType::Inner && index.contains(key)) throw Error("reference: duplicate build key");
        index.emplace(key, r);
      }
      Relation out;
      out.names = probe.names;
      out.types = probe.types;
      std::vector<size_t> payload;
      if (n.join_type == JoinType::Inner) {
        for (const std::string& p : n.payload) {
          payload.push_back(build.index(p));
          out.names.push_back(p);
          out.types.push_back(build.types[payload.back()]);
        }
      }
      for (auto& row : probe.rows) {
        const auto it = index.find(row[pk].i);
        if (it == index.end()) continue;
        for (size_t p : payload) row.push_back(build.rows[it->second][p]);
        out.rows.push_back(std::move(row));
      }
      return out;
    }
    case PlanKind::Aggregate: break;
  }
  throw Error("reference: aggregation must be the root");
}

}  // namespace

Table from_columns(const Schema& schema, const std::vector<ColumnData>& columns) {
  Table t;
  t.schema = schema;
  const size_t n = columns.empty() ? 0 : columns[0].size();
  t.rows.resize(n);
  for (size_t r = 0; r < n; ++r) {
    for (const ColumnData& c : columns) t.rows[r].push_back(c.value(r));
  }
  return t;
}

ResultTable execute(const Catalog& catalog, const Query& query) {
  const PlanNode& root = query.plan.node();
  ResultTable result;
  if (root.kind == PlanKind::Aggregate) {
    result = aggregate(root, run(*root.children[0], catalog));
  } else {
    Relation rel = run(root, catalog);
    result.names = rel.names;
    result.types = rel.types;
    result.rows = std::move(rel.rows);
  }
  if (!query.order_by.empty()) result.sort_by(query.order_by);
  result.limit(query.limit);
  if (!query.output.empty()) result.select(query.output);
  return result;
}

bool eval_predicate(const Expr& e, const Schema& schema, const std::vector<Value>& row) {
  Relation rel;
  for (const ColumnSpec& c : schema) {
    rel.names.push_back(c.name);
    rel.types.push_back(c.type);
  }
  return eval_pred(e, rel, row);
}

}  // namespace ref
