// Expressions.
//
// Plans are written in C++ with unbound expressions that refer to columns by
// name (col("l_discount")). Before execution the binder resolves names against
// the input schema, checks types and produces a BoundExpr tree. The binder
// also does the rewrites the executors rely on:
//   * decimal operands are brought to a common scale (constants are rescaled
//     at bind time, columns get a multiplication by 10^k);
//   * comparisons are normalized to `expr op constant` when possible;
//   * a comparison between a dictionary-encoded column and a string constant
//     becomes a comparison on codes (the dictionary is sorted, so order is
//     preserved, and the predicate never touches the strings);
//   * constant sub-expressions are folded and AND/OR trees are flattened.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "exec/vector.h"

namespace graupel {

enum class ExprKind : uint8_t { Column, Constant, Arith, Compare, And, Or, Not };
enum class ArithOp : uint8_t { Add, Sub, Mul };
enum class CmpOp : uint8_t { Eq, Ne, Lt, Le, Gt, Ge };

const char* to_sql(ArithOp op);
const char* to_sql(CmpOp op);
CmpOp flip(CmpOp op);  // a op b  <=>  b flip(op) a
bool apply_cmp(CmpOp op, int three_way);

struct Expr;
using ExprPtr = std::shared_ptr<const Expr>;

struct Expr {
  ExprKind kind = ExprKind::Constant;
  std::string column;  // Column
  Value value;         // Constant
  ArithOp arith = ArithOp::Add;
  CmpOp cmp = CmpOp::Eq;
  std::vector<ExprPtr> args;

  // SQL text accepted by DuckDB; used by the fuzzer and EXPLAIN.
  std::string to_sql() const;
};

ExprPtr col(std::string name);
ExprPtr lit(int64_t v);
ExprPtr lit_decimal(std::string_view literal);  // "0.05" is DECIMAL with scale 2
ExprPtr lit_date(std::string_view iso);
ExprPtr lit_text(std::string s);
ExprPtr lit_value(Value v);
ExprPtr arith(ArithOp op, ExprPtr a, ExprPtr b);
ExprPtr add(ExprPtr a, ExprPtr b);
ExprPtr sub(ExprPtr a, ExprPtr b);
ExprPtr mul(ExprPtr a, ExprPtr b);
ExprPtr compare(CmpOp op, ExprPtr a, ExprPtr b);
ExprPtr eq(ExprPtr a, ExprPtr b);
ExprPtr ne(ExprPtr a, ExprPtr b);
ExprPtr lt(ExprPtr a, ExprPtr b);
ExprPtr le(ExprPtr a, ExprPtr b);
ExprPtr gt(ExprPtr a, ExprPtr b);
ExprPtr ge(ExprPtr a, ExprPtr b);
ExprPtr and_(std::vector<ExprPtr> args);
ExprPtr or_(std::vector<ExprPtr> args);
ExprPtr not_(ExprPtr a);
ExprPtr between(ExprPtr e, ExprPtr lo, ExprPtr hi);  // lo <= e AND e <= hi

// ---------------------------------------------------------------------------
// Bound expressions

enum class BoundKind : uint8_t { Column, Constant, Arith, Compare, And, Or, Not, ConstBool };

struct BoundExpr {
  BoundKind kind = BoundKind::Constant;
  Type type;                         // value type (value expressions)
  PhysType phys = PhysType::I64;     // physical type of the value
  const Dictionary* dict = nullptr;  // U32 values
  int column = -1;                   // Column: index into the input schema
  int64_t ival = 0;                  // Constant: I64 / I32 / U32 representation
  std::string sval;                  // Constant: text
  bool bval = false;                 // ConstBool
  ArithOp arith = ArithOp::Add;
  CmpOp cmp = CmpOp::Eq;
  bool compare_as_text = false;      // Compare: compare the operands as strings
  std::vector<std::unique_ptr<BoundExpr>> args;

  bool is_predicate() const {
    return kind == BoundKind::Compare || kind == BoundKind::And || kind == BoundKind::Or || kind == BoundKind::Not ||
           kind == BoundKind::ConstBool;
  }
  std::string to_string(const InputSchema* schema = nullptr) const;
};
using BoundExprPtr = std::unique_ptr<BoundExpr>;

BoundExprPtr bind_value(const Expr& e, const InputSchema& schema);
BoundExprPtr bind_predicate(const Expr& e, const InputSchema& schema);

}  // namespace graupel
