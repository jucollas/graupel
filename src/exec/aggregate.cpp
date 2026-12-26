#include "exec/aggregate.h"

#include <limits>

namespace graupel {

// ---------------------------------------------------------------------------
// Specs and binding

std::string AggregateSpec::to_sql() const {
  switch (func) {
    case AggFunc::CountStar: return "count(*)";
    case AggFunc::Count: return "count(" + arg->to_sql() + ")";
    case AggFunc::Sum: return "sum(" + arg->to_sql() + ")";
    case AggFunc::Avg: return "avg(" + arg->to_sql() + ")";
    case AggFunc::Min: return "min(" + arg->to_sql() + ")";
    case AggFunc::Max: return "max(" + arg->to_sql() + ")";
  }
  return "?";
}

AggregateSpec count_star(std::string name) { return {AggFunc::CountStar, nullptr, std::move(name)}; }
AggregateSpec count(ExprPtr arg, std::string name) { return {AggFunc::Count, std::move(arg), std::move(name)}; }
AggregateSpec sum(ExprPtr arg, std::string name) { return {AggFunc::Sum, std::move(arg), std::move(name)}; }
AggregateSpec avg(ExprPtr arg, std::string name) { return {AggFunc::Avg, std::move(arg), std::move(name)}; }
AggregateSpec min(ExprPtr arg, std::string name) { return {AggFunc::Min, std::move(arg), std::move(name)}; }
AggregateSpec max(ExprPtr arg, std::string name) { return {AggFunc::Max, std::move(arg), std::move(name)}; }

BoundAggregate bind_aggregate(const AggregateSpec& spec, const InputSchema& schema) {
  BoundAggregate b;
  b.func = spec.func;
  b.name = spec.name;
  if (spec.func == AggFunc::CountStar) {
    b.result_type = Type::int64();
    return b;
  }
  if (!spec.arg) throw Error("aggregate '" + spec.name + "' needs an argument");
  b.arg = bind_value(*spec.arg, schema);
  b.input_type = b.arg->type;
  b.input_phys = b.arg->phys;
  b.dict = b.arg->dict;
  switch (spec.func) {
    case AggFunc::Count: b.result_type = Type::int64(); break;
    case AggFunc::Sum:
      if (!b.input_type.is_numeric()) throw Error("SUM needs a numeric argument: " + spec.to_sql());
      b.result_type = b.input_type.id == TypeId::Int64 ? Type::int64() : Type::decimal(b.input_type.scale);
      break;
    case AggFunc::Avg:
      if (!b.input_type.is_numeric()) throw Error("AVG needs a numeric argument: " + spec.to_sql());
      b.result_type = Type::f64();
      break;
    case AggFunc::Min:
    case AggFunc::Max: b.result_type = b.input_type; break;
    case AggFunc::CountStar: break;
  }
  return b;
}

// ---------------------------------------------------------------------------
// GroupTable

GroupTable::GroupTable(std::vector<GroupKeyInfo> keys) : keys_(std::move(keys)) {
  const size_t k = keys_.size();
  if (k > 16) throw Error("at most 16 GROUP BY keys are supported");
  is_text_.resize(k);
  fixed_.resize(k);
  text_.resize(k);
  widened_.resize(k);
  for (size_t i = 0; i < k; ++i) is_text_[i] = keys_[i].phys == PhysType::Str ? 1 : 0;
  slots_.assign(64, Slot{0, 0});
  mask_ = slots_.size() - 1;

  // Direct mode if all keys are dictionary codes with a small combined domain.
  uint64_t domain = 1;
  bool direct = k > 0;
  for (const GroupKeyInfo& key : keys_) {
    if (key.phys != PhysType::U32 || key.dict == nullptr) {
      direct = false;
      break;
    }
    direct_stride_.push_back(domain);
    domain *= std::max<uint64_t>(key.dict->values.size(), 1);
    if (domain > kMaxDirectGroups) {
      direct = false;
      break;
    }
  }
  if (direct) {
    direct_.assign(domain, 0);
  } else {
    direct_stride_.clear();
  }
}

bool GroupTable::row_equals(uint32_t g, const int64_t* const* fixed, const std::string_view* const* text,
                            uint32_t r) const {
  for (size_t k = 0; k < keys_.size(); ++k) {
    if (is_text_[k]) {
      if (text_[k][g] != text[k][r]) return false;
    } else if (fixed_[k][g] != fixed[k][r]) {
      return false;
    }
  }
  return true;
}

uint32_t GroupTable::insert_group(const int64_t* const* fixed, const std::string_view* const* text, uint32_t r) {
  const uint32_t g = num_groups_++;
  for (size_t k = 0; k < keys_.size(); ++k) {
    if (is_text_[k]) {
      text_[k].emplace_back(text[k][r]);
    } else {
      fixed_[k].push_back(fixed[k][r]);
    }
  }
  return g;
}

uint32_t GroupTable::lookup(uint64_t h, const int64_t* const* fixed, const std::string_view* const* text, uint32_t r) {
  uint64_t pos = h & mask_;
  for (;;) {
    Slot& s = slots_[pos];
    if (s.gid_plus_one == 0) {
      const uint32_t g = insert_group(fixed, text, r);
      s.hash = h;
      s.gid_plus_one = g + 1;
      if (static_cast<uint64_t>(num_groups_) * 2 > slots_.size()) grow();
      return g;
    }
    if (s.hash == h && row_equals(s.gid_plus_one - 1, fixed, text, r)) return s.gid_plus_one - 1;
    pos = (pos + 1) & mask_;
  }
}

void GroupTable::grow() {
  std::vector<Slot> old = std::move(slots_);
  slots_.assign(old.size() * 2, Slot{0, 0});
  mask_ = slots_.size() - 1;
  for (const Slot& s : old) {
    if (s.gid_plus_one == 0) continue;
    uint64_t pos = s.hash & mask_;
    while (slots_[pos].gid_plus_one != 0) pos = (pos + 1) & mask_;
    slots_[pos] = s;
  }
}

void GroupTable::find_or_insert(const Vector* key_vectors, const uint32_t* sel, uint32_t n, uint32_t* gids) {
  if (n == 0) return;
  const size_t num_keys = keys_.size();
  const int64_t* fixed_ptrs[16] = {};
  const std::string_view* text_ptrs[16] = {};
  const uint32_t extent = sel != nullptr ? sel[n - 1] + 1 : n;

  if (direct()) {
    // Combined code of every active row, built key by key (dense array: i).
    hashes_.resize(n);
    uint64_t* code = hashes_.data();
    for (size_t k = 0; k < num_keys; ++k) {
      const uint32_t* src = key_vectors[k].as<uint32_t>();
      const uint64_t stride = direct_stride_[k];
      uint32_t i = 0;
      if (k == 0) {
        for_each_active(sel, n, [&](uint32_t r) { code[i++] = src[r]; });
      } else {
        for_each_active(sel, n, [&](uint32_t r) { code[i++] += src[r] * stride; });
      }
    }
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t g = direct_[code[i]];
      if (g == 0) {
        // New group: materialize its key values (codes) from the input row.
        const uint32_t r = sel != nullptr ? sel[i] : i;
        int64_t key_codes[16];
        const int64_t* ptrs[16];
        for (size_t k = 0; k < num_keys; ++k) {
          key_codes[k] = key_vectors[k].as<uint32_t>()[r];
          ptrs[k] = &key_codes[k];
        }
        g = insert_group(ptrs, text_ptrs, 0) + 1;
        direct_[code[i]] = g;
      }
      gids[i] = g - 1;
    }
    return;
  }

  for (size_t k = 0; k < num_keys; ++k) {
    const Vector& v = key_vectors[k];
    switch (v.phys) {
      case PhysType::I64: fixed_ptrs[k] = v.as<int64_t>(); break;
      case PhysType::I32: {
        widened_[k].reserve(extent * sizeof(int64_t));
        int64_t* w = widened_[k].as<int64_t>();
        const int32_t* src = v.as<int32_t>();
        for_each_active(sel, n, [&](uint32_t r) { w[r] = src[r]; });
        fixed_ptrs[k] = w;
        break;
      }
      case PhysType::U32: {
        widened_[k].reserve(extent * sizeof(int64_t));
        int64_t* w = widened_[k].as<int64_t>();
        const uint32_t* src = v.as<uint32_t>();
        for_each_active(sel, n, [&](uint32_t r) { w[r] = src[r]; });
        fixed_ptrs[k] = w;
        break;
      }
      case PhysType::Str: text_ptrs[k] = v.as<std::string_view>(); break;
    }
  }
  // Hash column at a time (tight loops per key), then probe row at a time.
  hashes_.resize(n);
  uint64_t* h = hashes_.data();
  for (size_t k = 0; k < num_keys; ++k) {
    uint32_t i = 0;
    if (is_text_[k]) {
      const std::string_view* t = text_ptrs[k];
      for_each_active(sel, n, [&](uint32_t r) {
        const uint64_t x = hash_bytes(t[r]);
        h[i] = k == 0 ? x : hash_combine(h[i], x);
        ++i;
      });
    } else {
      const int64_t* f = fixed_ptrs[k];
      if (k == 0) {
        for_each_active(sel, n, [&](uint32_t r) { h[i++] = hash_u64(static_cast<uint64_t>(f[r])); });
      } else {
        for_each_active(sel, n, [&](uint32_t r) {
          h[i] = hash_combine(h[i], hash_u64(static_cast<uint64_t>(f[r])));
          ++i;
        });
      }
    }
  }
  uint32_t i = 0;
  for_each_active(sel, n, [&](uint32_t r) {
    gids[i] = lookup(h[i], fixed_ptrs, text_ptrs, r);
    ++i;
  });
}

uint32_t GroupTable::find_or_insert_row(const int64_t* fixed, const std::string_view* text) {
  const int64_t* fixed_ptrs[16] = {};
  const std::string_view* text_ptrs[16] = {};
  for (size_t k = 0; k < keys_.size(); ++k) {
    fixed_ptrs[k] = fixed + k;
    text_ptrs[k] = text + k;
  }
  if (direct()) {
    uint64_t code = 0;
    for (size_t k = 0; k < keys_.size(); ++k) code += static_cast<uint64_t>(fixed[k]) * direct_stride_[k];
    uint32_t& slot = direct_[code];
    if (slot == 0) slot = insert_group(fixed_ptrs, text_ptrs, 0) + 1;
    return slot - 1;
  }
  uint64_t h = 0;
  for (size_t k = 0; k < keys_.size(); ++k) {
    const uint64_t x = is_text_[k] ? hash_bytes(text[k]) : hash_u64(static_cast<uint64_t>(fixed[k]));
    h = k == 0 ? x : hash_combine(h, x);
  }
  return lookup(h, fixed_ptrs, text_ptrs, 0);
}

Value GroupTable::key_value(size_t k, uint32_t g) const {
  const GroupKeyInfo& info = keys_[k];
  switch (info.phys) {
    case PhysType::I64:
      return info.type.id == TypeId::Int64 ? Value::int64(fixed_[k][g]) : Value::decimal(fixed_[k][g], info.type.scale);
    case PhysType::I32: return Value::date(static_cast<int32_t>(fixed_[k][g]));
    case PhysType::U32: return Value::text(info.dict->values[static_cast<size_t>(fixed_[k][g])]);
    case PhysType::Str: return Value::text(text_[k][g]);
  }
  throw Error("internal: bad key type");
}

// ---------------------------------------------------------------------------
// AggStates

namespace {

constexpr int64_t kMaxI64 = std::numeric_limits<int64_t>::max();
constexpr int64_t kMinI64 = std::numeric_limits<int64_t>::min();

template <class T, bool IsMin>
void update_extreme(int64_t* ext, const T* x, const uint32_t* sel, uint32_t n, const uint32_t* gids) {
  uint32_t i = 0;
  for_each_active(sel, n, [&](uint32_t r) {
    const uint32_t g = gids[i++];
    const int64_t v = static_cast<int64_t>(x[r]);
    if (IsMin ? v < ext[g] : v > ext[g]) ext[g] = v;
  });
}

template <class T, bool IsMin>
void update_extreme_scalar(int64_t* ext, const T* x, const uint32_t* sel, uint32_t n) {
  int64_t e = *ext;
  for_each_active(sel, n, [&](uint32_t r) {
    const int64_t v = static_cast<int64_t>(x[r]);
    e = IsMin ? std::min(e, v) : std::max(e, v);
  });
  *ext = e;
}

template <bool IsMin>
void update_extreme_any(int64_t* ext, const Vector& v, const uint32_t* sel, uint32_t n, const uint32_t* gids) {
  switch (v.phys) {
    case PhysType::I64:
      gids ? update_extreme<int64_t, IsMin>(ext, v.as<int64_t>(), sel, n, gids)
           : update_extreme_scalar<int64_t, IsMin>(ext, v.as<int64_t>(), sel, n);
      break;
    case PhysType::I32:
      gids ? update_extreme<int32_t, IsMin>(ext, v.as<int32_t>(), sel, n, gids)
           : update_extreme_scalar<int32_t, IsMin>(ext, v.as<int32_t>(), sel, n);
      break;
    case PhysType::U32:
      gids ? update_extreme<uint32_t, IsMin>(ext, v.as<uint32_t>(), sel, n, gids)
           : update_extreme_scalar<uint32_t, IsMin>(ext, v.as<uint32_t>(), sel, n);
      break;
    case PhysType::Str: break;
  }
}

}  // namespace

AggStates::AggStates(const std::vector<BoundAggregate>* aggs) : aggs_(aggs), states_(aggs->size()) {}

void AggStates::resize(uint32_t groups) {
  if (groups <= counts_.size()) return;
  counts_.resize(groups, 0);
  for (size_t a = 0; a < aggs_->size(); ++a) {
    const BoundAggregate& agg = (*aggs_)[a];
    State& s = states_[a];
    switch (agg.func) {
      case AggFunc::Sum:
      case AggFunc::Avg: s.sum.resize(groups, 0); break;
      case AggFunc::Min:
      case AggFunc::Max:
        if (agg.input_phys == PhysType::Str) {
          s.text.resize(groups);
          s.has_text.resize(groups, 0);
        } else {
          s.extreme.resize(groups, agg.func == AggFunc::Min ? kMaxI64 : kMinI64);
        }
        break;
      default: break;
    }
  }
}

namespace {

// With few groups, consecutive rows usually update the same accumulator and
// every add waits for the previous store (a store-to-load forwarding chain).
// Spreading rows over kLanes copies of the accumulators breaks the chain.
constexpr uint32_t kLanes = 4;
constexpr uint32_t kSmallGroups = 16;

template <class Acc, class Get>
void scatter_add_small(Acc* acc, uint32_t groups, const uint32_t* gids, uint32_t n, Get get) {
  Acc lanes[kLanes][kSmallGroups] = {};
  uint32_t i = 0;
  for (; i + kLanes <= n; i += kLanes) {
    for (uint32_t l = 0; l < kLanes; ++l) lanes[l][gids[i + l]] += get(i + l);
  }
  for (; i < n; ++i) lanes[0][gids[i]] += get(i);
  for (uint32_t g = 0; g < groups; ++g) {
    Acc total = 0;
    for (uint32_t l = 0; l < kLanes; ++l) total += lanes[l][g];
    acc[g] += total;
  }
}

}  // namespace

void AggStates::add_counts(const uint32_t* gids, uint32_t n) {
  int64_t* c = counts_.data();
  const uint32_t groups = static_cast<uint32_t>(counts_.size());
  if (groups <= kSmallGroups) {
    scatter_add_small<int64_t>(c, groups, gids, n, [](uint32_t) { return int64_t{1}; });
    return;
  }
  for (uint32_t i = 0; i < n; ++i) ++c[gids[i]];
}

void AggStates::update(size_t a, const Vector& v, const uint32_t* sel, uint32_t n, const uint32_t* gids) {
  const BoundAggregate& agg = (*aggs_)[a];
  State& s = states_[a];
  switch (agg.func) {
    case AggFunc::Sum:
    case AggFunc::Avg: {
      const int64_t* x = v.as<int64_t>();
      int128_t* acc = s.sum.data();
      const uint32_t groups = static_cast<uint32_t>(counts_.size());
      if (groups <= kSmallGroups) {
        if (sel != nullptr) {
          scatter_add_small<int128_t>(acc, groups, gids, n, [&](uint32_t i) { return int128_t{x[sel[i]]}; });
        } else {
          scatter_add_small<int128_t>(acc, groups, gids, n, [&](uint32_t i) { return int128_t{x[i]}; });
        }
        break;
      }
      uint32_t i = 0;
      for_each_active(sel, n, [&](uint32_t r) { acc[gids[i++]] += x[r]; });
      break;
    }
    case AggFunc::Min:
    case AggFunc::Max: {
      const bool is_min = agg.func == AggFunc::Min;
      if (v.phys == PhysType::Str) {
        const std::string_view* x = v.as<std::string_view>();
        uint32_t i = 0;
        for_each_active(sel, n, [&](uint32_t r) {
          const uint32_t g = gids[i++];
          if (!s.has_text[g] || (is_min ? x[r] < s.text[g] : x[r] > s.text[g])) {
            s.text[g].assign(x[r]);
            s.has_text[g] = 1;
          }
        });
      } else if (is_min) {
        update_extreme_any<true>(s.extreme.data(), v, sel, n, gids);
      } else {
        update_extreme_any<false>(s.extreme.data(), v, sel, n, gids);
      }
      break;
    }
    default: break;
  }
}

void AggStates::update_scalar(size_t a, const Vector& v, const uint32_t* sel, uint32_t n) {
  const BoundAggregate& agg = (*aggs_)[a];
  State& s = states_[a];
  switch (agg.func) {
    case AggFunc::Sum:
    case AggFunc::Avg: {
      const int64_t* x = v.as<int64_t>();
      int128_t acc = 0;
      for_each_active(sel, n, [&](uint32_t r) { acc += x[r]; });
      s.sum[0] += acc;
      break;
    }
    case AggFunc::Min:
    case AggFunc::Max: {
      const bool is_min = agg.func == AggFunc::Min;
      if (v.phys == PhysType::Str) {
        const std::string_view* x = v.as<std::string_view>();
        for_each_active(sel, n, [&](uint32_t r) {
          if (!s.has_text[0] || (is_min ? x[r] < s.text[0] : x[r] > s.text[0])) {
            s.text[0].assign(x[r]);
            s.has_text[0] = 1;
          }
        });
      } else if (is_min) {
        update_extreme_any<true>(s.extreme.data(), v, sel, n, nullptr);
      } else {
        update_extreme_any<false>(s.extreme.data(), v, sel, n, nullptr);
      }
      break;
    }
    default: break;
  }
}

void AggStates::update_row(size_t a, uint32_t g, int64_t ival, std::string_view sval) {
  const BoundAggregate& agg = (*aggs_)[a];
  State& s = states_[a];
  switch (agg.func) {
    case AggFunc::Sum:
    case AggFunc::Avg: s.sum[g] += ival; break;
    case AggFunc::Min:
    case AggFunc::Max: {
      const bool is_min = agg.func == AggFunc::Min;
      if (agg.input_phys == PhysType::Str) {
        if (!s.has_text[g] || (is_min ? sval < s.text[g] : sval > s.text[g])) {
          s.text[g].assign(sval);
          s.has_text[g] = 1;
        }
      } else if (is_min ? ival < s.extreme[g] : ival > s.extreme[g]) {
        s.extreme[g] = ival;
      }
      break;
    }
    default: break;
  }
}

void AggStates::merge(const AggStates& other, uint32_t from, uint32_t to) {
  counts_[to] += other.counts_[from];
  for (size_t a = 0; a < aggs_->size(); ++a) {
    const BoundAggregate& agg = (*aggs_)[a];
    State& s = states_[a];
    const State& o = other.states_[a];
    switch (agg.func) {
      case AggFunc::Sum:
      case AggFunc::Avg: s.sum[to] += o.sum[from]; break;
      case AggFunc::Min:
      case AggFunc::Max: {
        const bool is_min = agg.func == AggFunc::Min;
        if (agg.input_phys == PhysType::Str) {
          if (o.has_text[from] && (!s.has_text[to] || (is_min ? o.text[from] < s.text[to] : o.text[from] > s.text[to]))) {
            s.text[to] = o.text[from];
            s.has_text[to] = 1;
          }
        } else {
          s.extreme[to] = is_min ? std::min(s.extreme[to], o.extreme[from]) : std::max(s.extreme[to], o.extreme[from]);
        }
        break;
      }
      default: break;
    }
  }
}

Value AggStates::result(size_t a, uint32_t g) const {
  const BoundAggregate& agg = (*aggs_)[a];
  const State& s = states_[a];
  const int64_t cnt = counts_[g];
  switch (agg.func) {
    case AggFunc::CountStar:
    case AggFunc::Count: return Value::int64(cnt);
    case AggFunc::Sum: {
      if (cnt == 0) return Value::null(agg.result_type);
      Value v;
      v.type = agg.result_type;
      v.i = s.sum[g];
      return v;
    }
    case AggFunc::Avg: {
      if (cnt == 0) return Value::null(agg.result_type);
      const double mean = static_cast<double>(s.sum[g]) / static_cast<double>(cnt);
      return Value::f64(mean / static_cast<double>(pow10_i64(agg.input_type.scale)));
    }
    case AggFunc::Min:
    case AggFunc::Max: {
      if (cnt == 0) return Value::null(agg.result_type);
      switch (agg.input_phys) {
        case PhysType::Str: return Value::text(s.text[g]);
        case PhysType::U32: return Value::text(agg.dict->values[static_cast<size_t>(s.extreme[g])]);
        case PhysType::I32: return Value::date(static_cast<int32_t>(s.extreme[g]));
        case PhysType::I64:
          return agg.input_type.id == TypeId::Int64 ? Value::int64(s.extreme[g])
                                                    : Value::decimal(s.extreme[g], agg.input_type.scale);
      }
      break;
    }
  }
  throw Error("internal: bad aggregate");
}

// ---------------------------------------------------------------------------
// Sink

namespace {

class AggregateLocal final : public Operator {
 public:
  explicit AggregateLocal(const AggregateGlobal& g) : g_(g), states_(&g.aggs()) {
    if (g.keys().empty()) {
      states_.resize(1);
    } else {
      table_ = std::make_unique<GroupTable>(g.keys());
    }
    for (const BoundAggregate& agg : g.aggs()) {
      evals_.push_back(agg.arg && AggStates::needs_values(agg.func) ? std::make_unique<ExprEvaluator>(*agg.arg, g.capacity())
                                                                    : nullptr);
    }
    gids_.reserve(g.capacity() * sizeof(uint32_t));
    key_vectors_.resize(g.keys().size());
  }

  void push(Batch& b) override {
    const uint32_t n = b.count;
    if (n == 0) return;
    if (!table_) {
      states_.add_count_scalar(n);
      for (size_t a = 0; a < evals_.size(); ++a) {
        if (evals_[a]) states_.update_scalar(a, evals_[a]->eval(b, b.sel, n), b.sel, n);
      }
      return;
    }
    for (size_t k = 0; k < key_vectors_.size(); ++k) {
      key_vectors_[k] = b.cols[static_cast<size_t>(g_.key_columns()[k])];
    }
    uint32_t* gids = gids_.as<uint32_t>();
    table_->find_or_insert(key_vectors_.data(), b.sel, n, gids);
    states_.resize(table_->size());
    states_.add_counts(gids, n);
    for (size_t a = 0; a < evals_.size(); ++a) {
      if (evals_[a]) states_.update(a, evals_[a]->eval(b, b.sel, n), b.sel, n, gids);
    }
  }

  GroupTable* table() { return table_.get(); }
  AggStates& states() { return states_; }

 private:
  const AggregateGlobal& g_;
  std::unique_ptr<GroupTable> table_;
  AggStates states_;
  std::vector<std::unique_ptr<ExprEvaluator>> evals_;
  AlignedBuffer gids_;
  std::vector<Vector> key_vectors_;
};

}  // namespace

AggregateGlobal::AggregateGlobal(std::vector<int> key_columns, std::vector<GroupKeyInfo> keys,
                                 std::vector<BoundAggregate> aggs, uint32_t capacity)
    : key_columns_(std::move(key_columns)), keys_(std::move(keys)), aggs_(std::move(aggs)), capacity_(capacity) {}

std::unique_ptr<Operator> AggregateGlobal::make_local(int) { return std::make_unique<AggregateLocal>(*this); }

void AggregateGlobal::combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool&, int) {
  states_ = std::make_unique<AggStates>(&aggs_);
  if (keys_.empty()) {
    states_->resize(1);
    for (auto& l : locals) states_->merge(static_cast<AggregateLocal&>(*l).states(), 0, 0);
    return;
  }
  table_ = std::make_unique<GroupTable>(keys_);
  const size_t num_keys = keys_.size();
  std::vector<int64_t> fixed(num_keys);
  std::vector<std::string_view> text(num_keys);
  for (auto& l : locals) {
    auto& local = static_cast<AggregateLocal&>(*l);
    const GroupTable& lt = *local.table();
    for (uint32_t g = 0; g < lt.size(); ++g) {
      for (size_t k = 0; k < num_keys; ++k) {
        if (keys_[k].phys == PhysType::Str) {
          text[k] = lt.text_key(k, g);
        } else {
          fixed[k] = lt.fixed_key(k, g);
        }
      }
      const uint32_t gg = table_->find_or_insert_row(fixed.data(), text.data());
      states_->resize(table_->size());
      states_->merge(local.states(), g, gg);
    }
  }
}

ResultTable make_aggregate_result(const std::vector<GroupKeyInfo>& keys, const GroupTable* table,
                                  const std::vector<BoundAggregate>& aggs, const AggStates& states) {
  ResultTable t;
  for (const GroupKeyInfo& k : keys) {
    t.names.push_back(k.name);
    t.types.push_back(k.type);
  }
  for (const BoundAggregate& a : aggs) {
    t.names.push_back(a.name);
    t.types.push_back(a.result_type);
  }
  const uint32_t groups = table == nullptr ? 1 : table->size();
  t.rows.reserve(groups);
  for (uint32_t g = 0; g < groups; ++g) {
    std::vector<Value> row;
    row.reserve(t.names.size());
    for (size_t k = 0; k < keys.size(); ++k) row.push_back(table->key_value(k, g));
    for (size_t a = 0; a < aggs.size(); ++a) row.push_back(states.result(a, g));
    t.rows.push_back(std::move(row));
  }
  return t;
}

ResultTable AggregateGlobal::result() const {
  return make_aggregate_result(keys_, keys_.empty() ? nullptr : table_.get(), aggs_, *states_);
}

}  // namespace graupel
