#include "exec/expr.h"

#include <algorithm>
#include <limits>

namespace graupel {

// ---------------------------------------------------------------------------
// vector.h helpers

PhysType physical_type(Type t, Encoding e) {
  switch (t.id) {
    case TypeId::Int64:
    case TypeId::Decimal: return PhysType::I64;
    case TypeId::Date: return PhysType::I32;
    case TypeId::Text: return e == Encoding::Dict ? PhysType::U32 : PhysType::Str;
    case TypeId::Double: break;
  }
  throw Error("type " + t.to_string() + " has no vector representation");
}

const char* to_string(PhysType p) {
  switch (p) {
    case PhysType::I64: return "i64";
    case PhysType::I32: return "i32";
    case PhysType::U32: return "dict";
    case PhysType::Str: return "str";
  }
  return "?";
}

int find_column(const InputSchema& schema, std::string_view name) {
  for (size_t i = 0; i < schema.size(); ++i) {
    if (schema[i].name == name) return static_cast<int>(i);
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Operators

const char* to_sql(ArithOp op) {
  switch (op) {
    case ArithOp::Add: return "+";
    case ArithOp::Sub: return "-";
    case ArithOp::Mul: return "*";
  }
  return "?";
}

const char* to_sql(CmpOp op) {
  switch (op) {
    case CmpOp::Eq: return "=";
    case CmpOp::Ne: return "<>";
    case CmpOp::Lt: return "<";
    case CmpOp::Le: return "<=";
    case CmpOp::Gt: return ">";
    case CmpOp::Ge: return ">=";
  }
  return "?";
}

CmpOp flip(CmpOp op) {
  switch (op) {
    case CmpOp::Lt: return CmpOp::Gt;
    case CmpOp::Le: return CmpOp::Ge;
    case CmpOp::Gt: return CmpOp::Lt;
    case CmpOp::Ge: return CmpOp::Le;
    default: return op;
  }
}

bool apply_cmp(CmpOp op, int c) {
  switch (op) {
    case CmpOp::Eq: return c == 0;
    case CmpOp::Ne: return c != 0;
    case CmpOp::Lt: return c < 0;
    case CmpOp::Le: return c <= 0;
    case CmpOp::Gt: return c > 0;
    case CmpOp::Ge: return c >= 0;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Unbound expressions

namespace {

ExprPtr make(ExprKind kind, std::vector<ExprPtr> args) {
  auto e = std::make_shared<Expr>();
  e->kind = kind;
  for (const auto& a : args) {
    if (!a) throw Error("null expression argument");
  }
  e->args = std::move(args);
  return e;
}

std::string quote_text(std::string_view s) {
  std::string out = "'";
  for (const char c : s) {
    if (c == '\'') out += "''";
    else out += c;
  }
  return out + "'";
}

std::string join_sql(const std::vector<ExprPtr>& args, const char* sep) {
  std::string out = "(";
  for (size_t i = 0; i < args.size(); ++i) {
    if (i > 0) out += sep;
    out += args[i]->to_sql();
  }
  return out + ")";
}

}  // namespace

std::string Expr::to_sql() const {
  switch (kind) {
    case ExprKind::Column: return column;
    case ExprKind::Constant: {
      switch (value.type.id) {
        case TypeId::Int64:
        case TypeId::Decimal: {
          const std::string s = value.to_string();
          return value.i < 0 ? "(" + s + ")" : s;
        }
        case TypeId::Date: return "DATE '" + value.to_string() + "'";
        case TypeId::Text: return quote_text(value.s);
        case TypeId::Double: return value.to_string();
      }
      return "?";
    }
    case ExprKind::Arith: return "(" + args[0]->to_sql() + " " + graupel::to_sql(arith) + " " + args[1]->to_sql() + ")";
    case ExprKind::Compare: return "(" + args[0]->to_sql() + " " + graupel::to_sql(cmp) + " " + args[1]->to_sql() + ")";
    case ExprKind::And: return join_sql(args, " AND ");
    case ExprKind::Or: return join_sql(args, " OR ");
    case ExprKind::Not: return "(NOT " + args[0]->to_sql() + ")";
  }
  return "?";
}

ExprPtr col(std::string name) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Column;
  e->column = std::move(name);
  return e;
}

ExprPtr lit_value(Value v) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Constant;
  e->value = std::move(v);
  return e;
}

ExprPtr lit(int64_t v) { return lit_value(Value::int64(v)); }
ExprPtr lit_decimal(std::string_view literal) { return lit_value(Value::decimal(literal)); }
ExprPtr lit_date(std::string_view iso) { return lit_value(Value::date(iso)); }
ExprPtr lit_text(std::string s) { return lit_value(Value::text(std::move(s))); }

ExprPtr arith(ArithOp op, ExprPtr a, ExprPtr b) {
  auto e = make(ExprKind::Arith, {std::move(a), std::move(b)});
  std::const_pointer_cast<Expr>(e)->arith = op;
  return e;
}
ExprPtr add(ExprPtr a, ExprPtr b) { return arith(ArithOp::Add, std::move(a), std::move(b)); }
ExprPtr sub(ExprPtr a, ExprPtr b) { return arith(ArithOp::Sub, std::move(a), std::move(b)); }
ExprPtr mul(ExprPtr a, ExprPtr b) { return arith(ArithOp::Mul, std::move(a), std::move(b)); }

ExprPtr compare(CmpOp op, ExprPtr a, ExprPtr b) {
  auto e = make(ExprKind::Compare, {std::move(a), std::move(b)});
  std::const_pointer_cast<Expr>(e)->cmp = op;
  return e;
}
ExprPtr eq(ExprPtr a, ExprPtr b) { return compare(CmpOp::Eq, std::move(a), std::move(b)); }
ExprPtr ne(ExprPtr a, ExprPtr b) { return compare(CmpOp::Ne, std::move(a), std::move(b)); }
ExprPtr lt(ExprPtr a, ExprPtr b) { return compare(CmpOp::Lt, std::move(a), std::move(b)); }
ExprPtr le(ExprPtr a, ExprPtr b) { return compare(CmpOp::Le, std::move(a), std::move(b)); }
ExprPtr gt(ExprPtr a, ExprPtr b) { return compare(CmpOp::Gt, std::move(a), std::move(b)); }
ExprPtr ge(ExprPtr a, ExprPtr b) { return compare(CmpOp::Ge, std::move(a), std::move(b)); }

ExprPtr and_(std::vector<ExprPtr> args) {
  if (args.empty()) throw Error("AND needs at least one argument");
  return make(ExprKind::And, std::move(args));
}
ExprPtr or_(std::vector<ExprPtr> args) {
  if (args.empty()) throw Error("OR needs at least one argument");
  return make(ExprKind::Or, std::move(args));
}
ExprPtr not_(ExprPtr a) { return make(ExprKind::Not, {std::move(a)}); }
ExprPtr between(ExprPtr e, ExprPtr lo, ExprPtr hi) { return and_({ge(e, std::move(lo)), le(e, std::move(hi))}); }

// ---------------------------------------------------------------------------
// Binder

namespace {

BoundExprPtr make_bound(BoundKind kind) {
  auto b = std::make_unique<BoundExpr>();
  b->kind = kind;
  return b;
}

BoundExprPtr make_int_const(int64_t v, Type t) {
  auto b = make_bound(BoundKind::Constant);
  b->type = t;
  b->phys = PhysType::I64;
  b->ival = v;
  return b;
}

BoundExprPtr make_bool(bool v) {
  auto b = make_bound(BoundKind::ConstBool);
  b->bval = v;
  return b;
}

int64_t checked(ArithOp op, int64_t a, int64_t b) {
  int64_t r = 0;
  bool overflow = false;
  switch (op) {
    case ArithOp::Add: overflow = __builtin_add_overflow(a, b, &r); break;
    case ArithOp::Sub: overflow = __builtin_sub_overflow(a, b, &r); break;
    case ArithOp::Mul: overflow = __builtin_mul_overflow(a, b, &r); break;
  }
  if (overflow) throw Error("integer overflow in constant expression");
  return r;
}

// Brings a numeric expression to `scale` (>= its current scale).
BoundExprPtr rescale(BoundExprPtr e, int scale) {
  const int diff = scale - e->type.scale;
  if (diff == 0) return e;
  if (diff < 0) throw Error("internal: cannot reduce decimal scale");
  const int64_t factor = pow10_i64(diff);
  if (e->kind == BoundKind::Constant) {
    e->ival = checked(ArithOp::Mul, e->ival, factor);
    e->type = Type::decimal(scale);
    return e;
  }
  auto m = make_bound(BoundKind::Arith);
  m->arith = ArithOp::Mul;
  m->type = Type::decimal(scale);
  m->phys = PhysType::I64;
  m->args.push_back(std::move(e));
  m->args.push_back(make_int_const(factor, Type::int64()));
  return m;
}

int three_way(int64_t a, int64_t b) { return a < b ? -1 : (b < a ? 1 : 0); }

}  // namespace

BoundExprPtr bind_value(const Expr& e, const InputSchema& schema) {
  switch (e.kind) {
    case ExprKind::Column: {
      const int idx = find_column(schema, e.column);
      if (idx < 0) throw Error("unknown column '" + e.column + "'");
      const ColumnInfo& c = schema[static_cast<size_t>(idx)];
      auto b = make_bound(BoundKind::Column);
      b->column = idx;
      b->type = c.type;
      b->phys = c.phys;
      b->dict = c.dict;
      return b;
    }
    case ExprKind::Constant: {
      const Value& v = e.value;
      auto b = make_bound(BoundKind::Constant);
      b->type = v.type;
      switch (v.type.id) {
        case TypeId::Int64:
        case TypeId::Decimal:
          if (v.i > std::numeric_limits<int64_t>::max() || v.i < std::numeric_limits<int64_t>::min()) {
            throw Error("constant out of range: " + v.to_string());
          }
          b->phys = PhysType::I64;
          b->ival = static_cast<int64_t>(v.i);
          return b;
        case TypeId::Date:
          b->phys = PhysType::I32;
          b->ival = static_cast<int64_t>(v.i);
          return b;
        case TypeId::Text:
          b->phys = PhysType::Str;
          b->sval = v.s;
          return b;
        case TypeId::Double: break;
      }
      throw Error("DOUBLE constants are not supported");
    }
    case ExprKind::Arith: {
      BoundExprPtr a = bind_value(*e.args[0], schema);
      BoundExprPtr b = bind_value(*e.args[1], schema);
      if (!a->type.is_numeric() || !b->type.is_numeric()) {
        throw Error("arithmetic needs numeric operands: " + e.to_sql());
      }
      const bool both_int = a->type.id == TypeId::Int64 && b->type.id == TypeId::Int64;
      int scale = 0;
      if (e.arith == ArithOp::Mul) {
        scale = a->type.scale + b->type.scale;
        if (scale > 18) throw Error("decimal scale above 18 in " + e.to_sql());
      } else {
        scale = std::max(a->type.scale, b->type.scale);
        a = rescale(std::move(a), scale);
        b = rescale(std::move(b), scale);
      }
      const Type result = both_int ? Type::int64() : Type::decimal(scale);
      if (a->kind == BoundKind::Constant && b->kind == BoundKind::Constant) {
        return make_int_const(checked(e.arith, a->ival, b->ival), result);
      }
      auto node = make_bound(BoundKind::Arith);
      node->arith = e.arith;
      node->type = result;
      node->phys = PhysType::I64;
      node->args.push_back(std::move(a));
      node->args.push_back(std::move(b));
      return node;
    }
    case ExprKind::Compare:
    case ExprKind::And:
    case ExprKind::Or:
    case ExprKind::Not: break;
  }
  throw Error("expected a value expression, got a predicate: " + e.to_sql());
}

BoundExprPtr bind_predicate(const Expr& e, const InputSchema& schema) {
  switch (e.kind) {
    case ExprKind::Compare: {
      CmpOp op = e.cmp;
      BoundExprPtr a = bind_value(*e.args[0], schema);
      BoundExprPtr b = bind_value(*e.args[1], schema);
      if (a->kind == BoundKind::Constant && b->kind != BoundKind::Constant) {
        std::swap(a, b);
        op = flip(op);
      }
      const TypeId ta = a->type.id;
      const TypeId tb = b->type.id;
      if (a->type.is_numeric() && b->type.is_numeric()) {
        const int scale = std::max(a->type.scale, b->type.scale);
        a = rescale(std::move(a), scale);
        b = rescale(std::move(b), scale);
      } else if (!((ta == TypeId::Date && tb == TypeId::Date) || (ta == TypeId::Text && tb == TypeId::Text))) {
        throw Error("cannot compare " + a->type.to_string() + " with " + b->type.to_string() + " in " + e.to_sql());
      }

      if (a->kind == BoundKind::Constant && b->kind == BoundKind::Constant) {
        const int c = ta == TypeId::Text ? a->sval.compare(b->sval) : three_way(a->ival, b->ival);
        return make_bool(apply_cmp(op, c < 0 ? -1 : (c > 0 ? 1 : 0)));
      }

      auto node = make_bound(BoundKind::Compare);
      if (ta == TypeId::Text) {
        if (a->phys == PhysType::U32 && b->kind == BoundKind::Constant) {
          // Rewrite to a comparison on dictionary codes.
          const Dictionary& d = *a->dict;
          uint32_t code = 0;
          switch (op) {
            case CmpOp::Eq:
              if (!d.find(b->sval, &code)) return make_bool(false);
              break;
            case CmpOp::Ne:
              if (!d.find(b->sval, &code)) return make_bool(true);
              break;
            case CmpOp::Lt: code = d.lower_bound(b->sval); break;
            case CmpOp::Le:
              code = d.upper_bound(b->sval);
              op = CmpOp::Lt;
              break;
            case CmpOp::Gt:
              code = d.upper_bound(b->sval);
              op = CmpOp::Ge;
              break;
            case CmpOp::Ge: code = d.lower_bound(b->sval); break;
          }
          b->phys = PhysType::U32;
          b->dict = a->dict;
          b->ival = code;
          b->sval.clear();
        } else if (!(a->phys == PhysType::U32 && b->phys == PhysType::U32 && a->dict == b->dict)) {
          node->compare_as_text = true;
        }
      }
      node->cmp = op;
      node->args.push_back(std::move(a));
      node->args.push_back(std::move(b));
      return node;
    }
    case ExprKind::And:
    case ExprKind::Or: {
      const bool is_and = e.kind == ExprKind::And;
      const BoundKind kind = is_and ? BoundKind::And : BoundKind::Or;
      std::vector<BoundExprPtr> kids;
      for (const ExprPtr& arg : e.args) {
        BoundExprPtr k = bind_predicate(*arg, schema);
        if (k->kind == BoundKind::ConstBool) {
          if (k->bval != is_and) return make_bool(k->bval);  // AND false / OR true
          continue;                                          // AND true / OR false
        }
        if (k->kind == kind) {
          for (auto& g : k->args) kids.push_back(std::move(g));
        } else {
          kids.push_back(std::move(k));
        }
      }
      if (kids.empty()) return make_bool(is_and);
      if (kids.size() == 1) return std::move(kids[0]);
      auto node = make_bound(kind);
      node->args = std::move(kids);
      return node;
    }
    case ExprKind::Not: {
      BoundExprPtr k = bind_predicate(*e.args[0], schema);
      if (k->kind == BoundKind::ConstBool) return make_bool(!k->bval);
      auto node = make_bound(BoundKind::Not);
      node->args.push_back(std::move(k));
      return node;
    }
    case ExprKind::Column:
    case ExprKind::Constant:
    case ExprKind::Arith: break;
  }
  throw Error("expected a predicate, got a value expression: " + e.to_sql());
}

std::string BoundExpr::to_string(const InputSchema* schema) const {
  auto kids = [&](const char* sep) {
    std::string out = "(";
    for (size_t i = 0; i < args.size(); ++i) {
      if (i > 0) out += sep;
      out += args[i]->to_string(schema);
    }
    return out + ")";
  };
  switch (kind) {
    case BoundKind::Column:
      if (schema != nullptr && column >= 0 && static_cast<size_t>(column) < schema->size()) {
        return (*schema)[static_cast<size_t>(column)].name;
      }
      return "#" + std::to_string(column);
    case BoundKind::Constant:
      switch (phys) {
        case PhysType::I64: return Value::decimal(ival, type.scale).to_string();
        case PhysType::I32: return "DATE '" + format_date(static_cast<int32_t>(ival)) + "'";
        case PhysType::U32: return "code(" + std::to_string(ival) + ")";
        case PhysType::Str: return "'" + sval + "'";
      }
      return "?";
    case BoundKind::Arith: return "(" + args[0]->to_string(schema) + " " + to_sql(arith) + " " + args[1]->to_string(schema) + ")";
    case BoundKind::Compare: return "(" + args[0]->to_string(schema) + " " + to_sql(cmp) + " " + args[1]->to_string(schema) + ")";
    case BoundKind::And: return kids(" AND ");
    case BoundKind::Or: return kids(" OR ");
    case BoundKind::Not: return "NOT " + args[0]->to_string(schema);
    case BoundKind::ConstBool: return bval ? "TRUE" : "FALSE";
  }
  return "?";
}

}  // namespace graupel
