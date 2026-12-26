// Hash aggregation.
//
// Every worker thread aggregates into its own GroupTable + AggStates (no
// sharing, no locks). When the pipeline ends, AggregateGlobal::combine merges
// the per-thread tables into one. Sums are exact: decimal and integer sums
// accumulate in 128-bit integers, so results do not depend on the number of
// threads or the order in which morsels were processed.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "exec/evaluator.h"
#include "exec/expr.h"
#include "exec/operators.h"
#include "exec/result.h"

namespace graupel {

enum class AggFunc : uint8_t { CountStar, Count, Sum, Avg, Min, Max };

struct AggregateSpec {
  AggFunc func = AggFunc::CountStar;
  ExprPtr arg;  // null for COUNT(*)
  std::string name;

  std::string to_sql() const;
};

AggregateSpec count_star(std::string name);
AggregateSpec count(ExprPtr arg, std::string name);
AggregateSpec sum(ExprPtr arg, std::string name);
AggregateSpec avg(ExprPtr arg, std::string name);
AggregateSpec min(ExprPtr arg, std::string name);
AggregateSpec max(ExprPtr arg, std::string name);

struct BoundAggregate {
  AggFunc func = AggFunc::CountStar;
  BoundExprPtr arg;
  Type input_type;
  PhysType input_phys = PhysType::I64;
  const Dictionary* dict = nullptr;
  Type result_type;
  std::string name;
};

BoundAggregate bind_aggregate(const AggregateSpec& spec, const InputSchema& schema);

struct GroupKeyInfo {
  std::string name;
  Type type;
  PhysType phys = PhysType::I64;
  const Dictionary* dict = nullptr;
};

// Maps group keys to dense group ids (0, 1, ...).
//
// Direct mode: when every key is a dictionary code and the product of the
// dictionary sizes is at most kMaxDirectGroups, the combined code indexes an
// array (a perfect hash), e.g. Q1's (l_returnflag, l_linestatus) has 3 x 2
// slots. Otherwise an open-addressing hash table is used: fixed-width keys
// (integers, dates, dictionary codes) are compared as int64, plain text keys
// as strings.
class GroupTable {
 public:
  explicit GroupTable(std::vector<GroupKeyInfo> keys);

  uint32_t size() const { return num_groups_; }
  const std::vector<GroupKeyInfo>& keys() const { return keys_; }

  // For every active row of the key vectors, writes the row's group id to
  // gids[i] (i is the position in the active list, not the physical row).
  void find_or_insert(const Vector* key_vectors, const uint32_t* sel, uint32_t n, uint32_t* gids);
  // Single-row variant: fixed[k] is used for fixed-width keys, text[k] for
  // plain text keys.
  uint32_t find_or_insert_row(const int64_t* fixed, const std::string_view* text);

  int64_t fixed_key(size_t k, uint32_t g) const { return fixed_[k][g]; }
  const std::string& text_key(size_t k, uint32_t g) const { return text_[k][g]; }
  Value key_value(size_t k, uint32_t g) const;
  bool direct() const { return !direct_.empty(); }

  static constexpr uint64_t kMaxDirectGroups = 1 << 16;

 private:
  struct Slot {
    uint64_t hash;
    uint32_t gid_plus_one;  // 0 = empty
  };
  bool row_equals(uint32_t g, const int64_t* const* fixed, const std::string_view* const* text, uint32_t r) const;
  uint32_t lookup(uint64_t h, const int64_t* const* fixed, const std::string_view* const* text, uint32_t r);
  uint32_t insert_group(const int64_t* const* fixed, const std::string_view* const* text, uint32_t r);
  void grow();

  std::vector<GroupKeyInfo> keys_;
  std::vector<uint8_t> is_text_;
  std::vector<uint32_t> direct_;          // direct mode: combined code -> gid + 1 (0 = not seen)
  std::vector<uint64_t> direct_stride_;   // direct mode: multiplier of each key's code
  std::vector<std::vector<int64_t>> fixed_;    // per key column (fixed-width keys)
  std::vector<std::vector<std::string>> text_; // per key column (plain text keys)
  std::vector<Slot> slots_;
  uint64_t mask_ = 0;
  uint32_t num_groups_ = 0;
  std::vector<AlignedBuffer> widened_;  // per key: I32/U32 keys widened to int64
  std::vector<uint64_t> hashes_;
};

// Aggregate states for every group, stored column-wise per aggregate.
class AggStates {
 public:
  explicit AggStates(const std::vector<BoundAggregate>* aggs);

  void resize(uint32_t groups);
  uint32_t groups() const { return static_cast<uint32_t>(counts_.size()); }

  void add_counts(const uint32_t* gids, uint32_t n);
  void add_count_scalar(uint32_t n) { counts_[0] += n; }
  void update(size_t a, const Vector& v, const uint32_t* sel, uint32_t n, const uint32_t* gids);
  void update_scalar(size_t a, const Vector& v, const uint32_t* sel, uint32_t n);
  void add_count_row(uint32_t g) { ++counts_[g]; }
  void update_row(size_t a, uint32_t g, int64_t ival, std::string_view sval);
  void merge(const AggStates& other, uint32_t from, uint32_t to);
  Value result(size_t a, uint32_t g) const;

  static bool needs_values(AggFunc f) { return f != AggFunc::CountStar && f != AggFunc::Count; }

 private:
  struct State {
    std::vector<int128_t> sum;      // SUM, AVG
    std::vector<int64_t> extreme;   // MIN, MAX on fixed-width values
    std::vector<std::string> text;  // MIN, MAX on plain text
    std::vector<uint8_t> has_text;
  };
  const std::vector<BoundAggregate>* aggs_;
  std::vector<int64_t> counts_;
  std::vector<State> states_;
};

// Builds the result rows (group keys, then aggregates). `table` is null for
// aggregates without GROUP BY, which always produce exactly one row.
ResultTable make_aggregate_result(const std::vector<GroupKeyInfo>& keys, const GroupTable* table,
                                  const std::vector<BoundAggregate>& aggs, const AggStates& states);

class AggregateGlobal final : public SinkGlobal {
 public:
  AggregateGlobal(std::vector<int> key_columns, std::vector<GroupKeyInfo> keys, std::vector<BoundAggregate> aggs,
                  uint32_t capacity);
  std::unique_ptr<Operator> make_local(int thread_id) override;
  void combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool& pool, int threads) override;
  ResultTable result() const;

  const std::vector<int>& key_columns() const { return key_columns_; }
  const std::vector<GroupKeyInfo>& keys() const { return keys_; }
  const std::vector<BoundAggregate>& aggs() const { return aggs_; }
  uint32_t capacity() const { return capacity_; }

 private:
  std::vector<int> key_columns_;
  std::vector<GroupKeyInfo> keys_;
  std::vector<BoundAggregate> aggs_;
  uint32_t capacity_;
  std::unique_ptr<GroupTable> table_;
  std::unique_ptr<AggStates> states_;
};

}  // namespace graupel
