#include "exec/evaluator.h"

#include <cstring>
#include <functional>

namespace graupel {

namespace {

// ---- Arithmetic kernels: out[r] = a op b for active rows r. Overflow is
// detected with the compiler builtins and reported once per batch.

struct AddOp {
  static bool apply(int64_t a, int64_t b, int64_t* r) { return __builtin_add_overflow(a, b, r); }
};
struct SubOp {
  static bool apply(int64_t a, int64_t b, int64_t* r) { return __builtin_sub_overflow(a, b, r); }
};
struct MulOp {
  static bool apply(int64_t a, int64_t b, int64_t* r) { return __builtin_mul_overflow(a, b, r); }
};

// When most rows are active, computing every physical row in [0, extent) is
// faster than indirecting through the selection vector (no gather, tighter
// loop). Inactive rows must not raise errors, so if any overflow is seen the
// active rows alone are checked again.
inline bool dense_enough(const uint32_t* sel, uint32_t n) { return sel != nullptr && n > 0 && 4 * (sel[n - 1] + 1) <= 5 * n; }

template <class Op, class A, class B>
bool arith_loop(A a, B b, int64_t* out, const uint32_t* sel, uint32_t n) {
  bool ovf = false;
  if (sel == nullptr) {
    for (uint32_t i = 0; i < n; ++i) ovf |= Op::apply(a(i), b(i), &out[i]);
    return ovf;
  }
  if (dense_enough(sel, n)) {
    const uint32_t extent = sel[n - 1] + 1;
    for (uint32_t r = 0; r < extent; ++r) ovf |= Op::apply(a(r), b(r), &out[r]);
    if (!ovf) return false;
    ovf = false;  // recheck only the active rows
  }
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t r = sel[i];
    ovf |= Op::apply(a(r), b(r), &out[r]);
  }
  return ovf;
}

template <class Op>
bool arith_vv(const int64_t* a, const int64_t* b, int64_t* out, const uint32_t* sel, uint32_t n) {
  return arith_loop<Op>([a](uint32_t r) { return a[r]; }, [b](uint32_t r) { return b[r]; }, out, sel, n);
}

template <class Op>
bool arith_vc(const int64_t* a, int64_t c, int64_t* out, const uint32_t* sel, uint32_t n) {
  return arith_loop<Op>([a](uint32_t r) { return a[r]; }, [c](uint32_t) { return c; }, out, sel, n);
}

template <class Op>
bool arith_cv(int64_t c, const int64_t* b, int64_t* out, const uint32_t* sel, uint32_t n) {
  return arith_loop<Op>([c](uint32_t) { return c; }, [b](uint32_t r) { return b[r]; }, out, sel, n);
}

template <template <class> class Kernel, class... Args>
bool dispatch_arith(ArithOp op, Args... args) {
  switch (op) {
    case ArithOp::Add: return Kernel<AddOp>::run(args...);
    case ArithOp::Sub: return Kernel<SubOp>::run(args...);
    case ArithOp::Mul: return Kernel<MulOp>::run(args...);
  }
  return false;
}

template <class Op>
struct VV {
  static bool run(const int64_t* a, const int64_t* b, int64_t* o, const uint32_t* s, uint32_t n) {
    return arith_vv<Op>(a, b, o, s, n);
  }
};
template <class Op>
struct VC {
  static bool run(const int64_t* a, int64_t c, int64_t* o, const uint32_t* s, uint32_t n) {
    return arith_vc<Op>(a, c, o, s, n);
  }
};
template <class Op>
struct CV {
  static bool run(int64_t c, const int64_t* b, int64_t* o, const uint32_t* s, uint32_t n) {
    return arith_cv<Op>(c, b, o, s, n);
  }
};

// ---- Selection kernels. Branch-free: every active row is written to out[k]
// and k only advances if the row passes. Reading sel[i] before writing
// out[k] with k <= i makes them safe to run in place (out == sel).

template <class T, class Cmp>
uint32_t select_vc_impl(const T* a, T c, const uint32_t* sel, uint32_t n, uint32_t* out, Cmp cmp) {
  uint32_t k = 0;
  if (sel != nullptr) {
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t r = sel[i];
      out[k] = r;
      k += cmp(a[r], c) ? 1 : 0;
    }
  } else {
    for (uint32_t i = 0; i < n; ++i) {
      out[k] = i;
      k += cmp(a[i], c) ? 1 : 0;
    }
  }
  return k;
}

template <class T, class Cmp>
uint32_t select_vv_impl(const T* a, const T* b, const uint32_t* sel, uint32_t n, uint32_t* out, Cmp cmp) {
  uint32_t k = 0;
  if (sel != nullptr) {
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t r = sel[i];
      out[k] = r;
      k += cmp(a[r], b[r]) ? 1 : 0;
    }
  } else {
    for (uint32_t i = 0; i < n; ++i) {
      out[k] = i;
      k += cmp(a[i], b[i]) ? 1 : 0;
    }
  }
  return k;
}

template <class T>
uint32_t select_vc(CmpOp op, const T* a, T c, const uint32_t* sel, uint32_t n, uint32_t* out) {
  switch (op) {
    case CmpOp::Eq: return select_vc_impl(a, c, sel, n, out, std::equal_to<T>());
    case CmpOp::Ne: return select_vc_impl(a, c, sel, n, out, std::not_equal_to<T>());
    case CmpOp::Lt: return select_vc_impl(a, c, sel, n, out, std::less<T>());
    case CmpOp::Le: return select_vc_impl(a, c, sel, n, out, std::less_equal<T>());
    case CmpOp::Gt: return select_vc_impl(a, c, sel, n, out, std::greater<T>());
    case CmpOp::Ge: return select_vc_impl(a, c, sel, n, out, std::greater_equal<T>());
  }
  return 0;
}

template <class T>
uint32_t select_vv(CmpOp op, const T* a, const T* b, const uint32_t* sel, uint32_t n, uint32_t* out) {
  switch (op) {
    case CmpOp::Eq: return select_vv_impl(a, b, sel, n, out, std::equal_to<T>());
    case CmpOp::Ne: return select_vv_impl(a, b, sel, n, out, std::not_equal_to<T>());
    case CmpOp::Lt: return select_vv_impl(a, b, sel, n, out, std::less<T>());
    case CmpOp::Le: return select_vv_impl(a, b, sel, n, out, std::less_equal<T>());
    case CmpOp::Gt: return select_vv_impl(a, b, sel, n, out, std::greater<T>());
    case CmpOp::Ge: return select_vv_impl(a, b, sel, n, out, std::greater_equal<T>());
  }
  return 0;
}

uint32_t copy_active(const uint32_t* sel, uint32_t n, uint32_t* out) {
  if (sel == nullptr) {
    for (uint32_t i = 0; i < n; ++i) out[i] = i;
  } else if (sel != out) {
    std::memmove(out, sel, n * sizeof(uint32_t));
  }
  return n;
}

size_t width(PhysType p) {
  switch (p) {
    case PhysType::I64: return sizeof(int64_t);
    case PhysType::I32: return sizeof(int32_t);
    case PhysType::U32: return sizeof(uint32_t);
    case PhysType::Str: return sizeof(std::string_view);
  }
  return 8;
}

}  // namespace

ExprEvaluator::ExprEvaluator(const BoundExpr& expr, uint32_t capacity) : capacity_(capacity) { build(root_, expr); }

void ExprEvaluator::build(Node& node, const BoundExpr& expr) {
  node.expr = &expr;
  node.kids.resize(expr.args.size());
  for (size_t i = 0; i < expr.args.size(); ++i) build(node.kids[i], *expr.args[i]);
  switch (expr.kind) {
    case BoundKind::Constant:
    case BoundKind::Arith:
      // Zeroed: the dense arithmetic path reads inactive rows of child results.
      node.values.reserve(capacity_ * width(expr.phys));
      std::memset(node.values.as<void>(), 0, capacity_ * width(expr.phys));
      break;
    case BoundKind::Compare:
      if (expr.compare_as_text) {
        node.values.reserve(capacity_ * sizeof(std::string_view));
        node.aux.reserve(capacity_ * sizeof(std::string_view));
      }
      break;
    case BoundKind::Or:
      node.aux.reserve(capacity_ * sizeof(uint32_t));
      node.mask.reserve(capacity_);
      std::memset(node.mask.as<uint8_t>(), 0, capacity_);
      break;
    case BoundKind::Not: node.aux.reserve(capacity_ * sizeof(uint32_t)); break;
    default: break;
  }
}

Vector ExprEvaluator::eval(const Batch& batch, const uint32_t* sel, uint32_t n) { return eval_node(root_, batch, sel, n); }

uint32_t ExprEvaluator::select(const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out) {
  return select_node(root_, batch, sel, n, out);
}

Vector ExprEvaluator::eval_node(Node& node, const Batch& batch, const uint32_t* sel, uint32_t n) {
  const BoundExpr& e = *node.expr;
  switch (e.kind) {
    case BoundKind::Column: return batch.cols[static_cast<size_t>(e.column)];
    case BoundKind::Constant: {
      switch (e.phys) {
        case PhysType::I64: {
          int64_t* out = node.values.as<int64_t>();
          for_each_active(sel, n, [&](uint32_t r) { out[r] = e.ival; });
          break;
        }
        case PhysType::I32: {
          int32_t* out = node.values.as<int32_t>();
          for_each_active(sel, n, [&](uint32_t r) { out[r] = static_cast<int32_t>(e.ival); });
          break;
        }
        case PhysType::U32: {
          uint32_t* out = node.values.as<uint32_t>();
          for_each_active(sel, n, [&](uint32_t r) { out[r] = static_cast<uint32_t>(e.ival); });
          break;
        }
        case PhysType::Str: {
          std::string_view* out = node.values.as<std::string_view>();
          for_each_active(sel, n, [&](uint32_t r) { out[r] = e.sval; });
          break;
        }
      }
      return Vector{e.type, e.phys, node.values.as<void>(), e.dict};
    }
    case BoundKind::Arith: {
      const BoundExpr& l = *e.args[0];
      const BoundExpr& r = *e.args[1];
      int64_t* out = node.values.as<int64_t>();
      bool ovf = false;
      if (r.kind == BoundKind::Constant) {
        const Vector lv = eval_node(node.kids[0], batch, sel, n);
        ovf = dispatch_arith<VC>(e.arith, lv.as<int64_t>(), r.ival, out, sel, n);
      } else if (l.kind == BoundKind::Constant) {
        const Vector rv = eval_node(node.kids[1], batch, sel, n);
        ovf = dispatch_arith<CV>(e.arith, l.ival, rv.as<int64_t>(), out, sel, n);
      } else {
        const Vector lv = eval_node(node.kids[0], batch, sel, n);
        const Vector rv = eval_node(node.kids[1], batch, sel, n);
        ovf = dispatch_arith<VV>(e.arith, lv.as<int64_t>(), rv.as<int64_t>(), out, sel, n);
      }
      if (ovf) throw Error("integer overflow while evaluating " + e.to_string());
      return Vector{e.type, PhysType::I64, out, nullptr};
    }
    default: break;
  }
  throw Error("internal: predicate evaluated as a value");
}

const std::string_view* ExprEvaluator::text_view(Node& kid, AlignedBuffer& scratch, const Batch& batch,
                                                 const uint32_t* sel, uint32_t n) {
  const Vector v = eval_node(kid, batch, sel, n);
  if (v.phys == PhysType::Str) return v.as<std::string_view>();
  if (v.phys != PhysType::U32 || v.dict == nullptr) throw Error("internal: text comparison on non-text vector");
  std::string_view* out = scratch.as<std::string_view>();
  const uint32_t* codes = v.as<uint32_t>();
  const std::vector<std::string>& values = v.dict->values;
  for_each_active(sel, n, [&](uint32_t r) { out[r] = values[codes[r]]; });
  return out;
}

uint32_t ExprEvaluator::select_compare(Node& node, const Batch& batch, const uint32_t* sel, uint32_t n,
                                       uint32_t* out) {
  const BoundExpr& e = *node.expr;
  const BoundExpr& r = *e.args[1];
  if (e.compare_as_text) {
    const std::string_view* a = text_view(node.kids[0], node.values, batch, sel, n);
    if (r.kind == BoundKind::Constant && r.phys == PhysType::Str) {
      return select_vc<std::string_view>(e.cmp, a, std::string_view(r.sval), sel, n, out);
    }
    const std::string_view* b = text_view(node.kids[1], node.aux, batch, sel, n);
    return select_vv<std::string_view>(e.cmp, a, b, sel, n, out);
  }
  const Vector lv = eval_node(node.kids[0], batch, sel, n);
  if (r.kind == BoundKind::Constant) {
    switch (lv.phys) {
      case PhysType::I64: return select_vc<int64_t>(e.cmp, lv.as<int64_t>(), r.ival, sel, n, out);
      case PhysType::I32: return select_vc<int32_t>(e.cmp, lv.as<int32_t>(), static_cast<int32_t>(r.ival), sel, n, out);
      case PhysType::U32:
        return select_vc<uint32_t>(e.cmp, lv.as<uint32_t>(), static_cast<uint32_t>(r.ival), sel, n, out);
      case PhysType::Str: break;
    }
    throw Error("internal: bad constant comparison");
  }
  const Vector rv = eval_node(node.kids[1], batch, sel, n);
  if (lv.phys != rv.phys) throw Error("internal: comparison of different physical types");
  switch (lv.phys) {
    case PhysType::I64: return select_vv<int64_t>(e.cmp, lv.as<int64_t>(), rv.as<int64_t>(), sel, n, out);
    case PhysType::I32: return select_vv<int32_t>(e.cmp, lv.as<int32_t>(), rv.as<int32_t>(), sel, n, out);
    case PhysType::U32: return select_vv<uint32_t>(e.cmp, lv.as<uint32_t>(), rv.as<uint32_t>(), sel, n, out);
    case PhysType::Str:
      return select_vv<std::string_view>(e.cmp, lv.as<std::string_view>(), rv.as<std::string_view>(), sel, n, out);
  }
  return 0;
}

uint32_t ExprEvaluator::select_node(Node& node, const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out) {
  const BoundExpr& e = *node.expr;
  switch (e.kind) {
    case BoundKind::ConstBool: return e.bval ? copy_active(sel, n, out) : 0;
    case BoundKind::Compare: return select_compare(node, batch, sel, n, out);
    case BoundKind::And: {
      const uint32_t* cur = sel;
      uint32_t k = n;
      for (Node& kid : node.kids) {
        k = select_node(kid, batch, cur, k, out);
        cur = out;
        if (k == 0) break;
      }
      return k;
    }
    case BoundKind::Or: {
      // Mark the rows each branch accepts, then emit active rows in order.
      uint8_t* mask = node.mask.as<uint8_t>();
      uint32_t* tmp = node.aux.as<uint32_t>();
      for (Node& kid : node.kids) {
        const uint32_t k = select_node(kid, batch, sel, n, tmp);
        for (uint32_t j = 0; j < k; ++j) mask[tmp[j]] = 1;
      }
      uint32_t m = 0;
      for_each_active(sel, n, [&](uint32_t r) {
        out[m] = r;
        m += mask[r];
        mask[r] = 0;
      });
      return m;
    }
    case BoundKind::Not: {
      uint32_t* tmp = node.aux.as<uint32_t>();
      const uint32_t k = select_node(node.kids[0], batch, sel, n, tmp);
      uint32_t j = 0;
      uint32_t m = 0;
      for_each_active(sel, n, [&](uint32_t r) {
        if (j < k && tmp[j] == r) {
          ++j;
        } else {
          out[m++] = r;
        }
      });
      return m;
    }
    default: break;
  }
  throw Error("internal: value expression evaluated as a predicate");
}

}  // namespace graupel
