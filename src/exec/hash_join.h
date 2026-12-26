// Parallel hash join (milestone 5).
//
// Build: the build-side pipeline runs morsel-driven like any other; each
// thread appends its (key, payload) tuples to thread-local buffers. When the
// pipeline ends, combine() copies the local buffers into one array (each
// thread copies its own part) and inserts all entries into a chained hash
// table in parallel: bucket heads are atomics and an insert is a single
// atomic exchange, so no locks are needed.
//
// Probe: a streaming operator in the probe-side pipeline. The table is
// read-only by then, so probing threads share it freely.
//
// Supported: one INT64 key column, INNER joins whose build keys are unique
// (the N:1 / foreign-key joins of TPC-H; checked at build time) and SEMI joins.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "exec/operators.h"

namespace graupel {

enum class JoinType : uint8_t { Inner, Semi };

class JoinHashTable {
 public:
  static constexpr uint32_t kNone = 0xffffffffu;

  // Entry index of `key`, or kNone.
  uint32_t find(int64_t key) const {
    uint32_t e = heads_[hash_u64(static_cast<uint64_t>(key)) & mask_].load(std::memory_order_relaxed);
    while (e != kNone) {
      if (keys_[e] == key) return e;
      e = next_[e];
    }
    return kNone;
  }
  uint64_t size() const { return keys_.size(); }
  const std::byte* payload(size_t column) const { return payload_[column].data(); }

 private:
  friend class HashJoinGlobal;
  std::vector<int64_t> keys_;
  std::vector<uint32_t> next_;
  std::unique_ptr<std::atomic<uint32_t>[]> heads_;
  uint64_t mask_ = 0;
  std::vector<std::vector<std::byte>> payload_;  // one typed array per payload column
};

class HashJoinGlobal final : public SinkGlobal {
 public:
  // `key_column` and `payload_columns` index the build pipeline's output.
  HashJoinGlobal(JoinType type, int key_column, std::vector<int> payload_columns, InputSchema payload_schema);

  std::unique_ptr<Operator> make_local(int thread_id) override;
  void combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool& pool, int threads) override;

  // Probe operator for the probe-side pipeline; probe_column must be INT64.
  std::unique_ptr<Operator> make_probe(int probe_column, uint32_t capacity, Operator* next) const;

  JoinType type() const { return type_; }
  const InputSchema& payload_schema() const { return payload_schema_; }
  const JoinHashTable& table() const { return table_; }
  int key_column() const { return key_column_; }
  const std::vector<int>& payload_columns() const { return payload_columns_; }

 private:
  JoinType type_;
  int key_column_;
  std::vector<int> payload_columns_;
  InputSchema payload_schema_;
  JoinHashTable table_;
};

}  // namespace graupel
