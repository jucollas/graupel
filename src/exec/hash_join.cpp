#include "exec/hash_join.h"

#include <cstring>

namespace graupel {

namespace {

size_t width(PhysType p) {
  switch (p) {
    case PhysType::I64: return sizeof(int64_t);
    case PhysType::I32: return sizeof(int32_t);
    case PhysType::U32: return sizeof(uint32_t);
    case PhysType::Str: return sizeof(std::string_view);
  }
  return 8;
}

template <class T>
void append_active(std::vector<std::byte>& buf, const Vector& v, const uint32_t* sel, uint32_t n) {
  const size_t old = buf.size();
  buf.resize(old + n * sizeof(T));
  T* dst = reinterpret_cast<T*>(buf.data() + old);
  const T* src = v.as<T>();
  for_each_active(sel, n, [&](uint32_t r) { *dst++ = src[r]; });
}

template <class T>
void scatter(void* out, const std::byte* payload, const uint32_t* sel, const uint32_t* entry, uint32_t k) {
  T* dst = static_cast<T*>(out);
  const T* src = reinterpret_cast<const T*>(payload);
  for (uint32_t j = 0; j < k; ++j) dst[sel[j]] = src[entry[j]];
}

class HashBuildLocal final : public Operator {
 public:
  explicit HashBuildLocal(const HashJoinGlobal& g) : payload(g.payload_columns().size()), g_(g) {}

  void push(Batch& b) override {
    const int64_t* k = b.cols[static_cast<size_t>(g_.key_column())].as<int64_t>();
    for_each_active(b.sel, b.count, [&](uint32_t r) { keys.push_back(k[r]); });
    for (size_t c = 0; c < payload.size(); ++c) {
      const Vector& v = b.cols[static_cast<size_t>(g_.payload_columns()[c])];
      switch (v.phys) {
        case PhysType::I64: append_active<int64_t>(payload[c], v, b.sel, b.count); break;
        case PhysType::I32: append_active<int32_t>(payload[c], v, b.sel, b.count); break;
        case PhysType::U32: append_active<uint32_t>(payload[c], v, b.sel, b.count); break;
        case PhysType::Str: append_active<std::string_view>(payload[c], v, b.sel, b.count); break;
      }
    }
  }

  std::vector<int64_t> keys;
  std::vector<std::vector<std::byte>> payload;

 private:
  const HashJoinGlobal& g_;
};

class HashProbeOp final : public Operator {
 public:
  HashProbeOp(const HashJoinGlobal& g, int probe_column, uint32_t capacity, Operator* next)
      : g_(g), probe_column_(probe_column), next_(next) {
    sel_.reserve(capacity * sizeof(uint32_t));
    entry_.reserve(capacity * sizeof(uint32_t));
    const InputSchema& ps = g.payload_schema();
    bufs_.resize(ps.size());
    for (size_t c = 0; c < ps.size(); ++c) bufs_[c].reserve(capacity * width(ps[c].phys));
  }

  void push(Batch& b) override {
    const JoinHashTable& ht = g_.table();
    const int64_t* keys = b.cols[static_cast<size_t>(probe_column_)].as<int64_t>();
    uint32_t* sel = sel_.as<uint32_t>();
    uint32_t k = 0;
    if (g_.type() == JoinType::Semi) {
      for_each_active(b.sel, b.count, [&](uint32_t r) {
        sel[k] = r;
        k += ht.find(keys[r]) != JoinHashTable::kNone ? 1 : 0;
      });
      if (k == 0) return;
      b.sel = sel;
      b.count = k;
      next_->push(b);
      return;
    }
    uint32_t* entry = entry_.as<uint32_t>();
    for_each_active(b.sel, b.count, [&](uint32_t r) {
      const uint32_t e = ht.find(keys[r]);
      sel[k] = r;
      entry[k] = e;
      k += e != JoinHashTable::kNone ? 1 : 0;
    });
    if (k == 0) return;
    const InputSchema& ps = g_.payload_schema();
    out_.cols.resize(b.cols.size() + ps.size());
    for (size_t i = 0; i < b.cols.size(); ++i) out_.cols[i] = b.cols[i];
    for (size_t c = 0; c < ps.size(); ++c) {
      void* dst = bufs_[c].as<void>();
      switch (ps[c].phys) {
        case PhysType::I64: scatter<int64_t>(dst, ht.payload(c), sel, entry, k); break;
        case PhysType::I32: scatter<int32_t>(dst, ht.payload(c), sel, entry, k); break;
        case PhysType::U32: scatter<uint32_t>(dst, ht.payload(c), sel, entry, k); break;
        case PhysType::Str: scatter<std::string_view>(dst, ht.payload(c), sel, entry, k); break;
      }
      out_.cols[b.cols.size() + c] = Vector{ps[c].type, ps[c].phys, dst, ps[c].dict};
    }
    out_.size = b.size;
    out_.sel = sel;
    out_.count = k;
    next_->push(out_);
  }

  void finish() override { next_->finish(); }

 private:
  const HashJoinGlobal& g_;
  int probe_column_;
  Operator* next_;
  AlignedBuffer sel_;
  AlignedBuffer entry_;
  std::vector<AlignedBuffer> bufs_;
  Batch out_;
};

}  // namespace

HashJoinGlobal::HashJoinGlobal(JoinType type, int key_column, std::vector<int> payload_columns,
                               InputSchema payload_schema)
    : type_(type),
      key_column_(key_column),
      payload_columns_(std::move(payload_columns)),
      payload_schema_(std::move(payload_schema)) {
  if (type_ == JoinType::Semi) {
    payload_columns_.clear();
    payload_schema_.clear();
  }
}

std::unique_ptr<Operator> HashJoinGlobal::make_local(int) { return std::make_unique<HashBuildLocal>(*this); }

std::unique_ptr<Operator> HashJoinGlobal::make_probe(int probe_column, uint32_t capacity, Operator* next) const {
  return std::make_unique<HashProbeOp>(*this, probe_column, capacity, next);
}

void HashJoinGlobal::combine(std::vector<std::unique_ptr<Operator>>& locals, ThreadPool& pool, int threads) {
  const size_t num_locals = locals.size();
  std::vector<uint64_t> offsets(num_locals + 1, 0);
  for (size_t i = 0; i < num_locals; ++i) {
    offsets[i + 1] = offsets[i] + static_cast<HashBuildLocal&>(*locals[i]).keys.size();
  }
  const uint64_t total = offsets[num_locals];
  if (total >= JoinHashTable::kNone) throw Error("hash join: build side has too many rows");

  JoinHashTable& t = table_;
  t.keys_.resize(total);
  t.next_.resize(total);
  t.payload_.resize(payload_schema_.size());
  for (size_t c = 0; c < payload_schema_.size(); ++c) t.payload_[c].resize(total * width(payload_schema_[c].phys));
  uint64_t buckets = 16;
  while (buckets < 2 * total) buckets <<= 1;
  t.heads_ = std::make_unique<std::atomic<uint32_t>[]>(buckets);
  t.mask_ = buckets - 1;
  const int workers = threads < 1 ? 1 : threads;

  // Phase 1: empty buckets.
  pool.run(workers, [&](int tid) {
    const uint64_t begin = buckets * static_cast<uint64_t>(tid) / static_cast<uint64_t>(workers);
    const uint64_t end = buckets * static_cast<uint64_t>(tid + 1) / static_cast<uint64_t>(workers);
    for (uint64_t b = begin; b < end; ++b) t.heads_[b].store(JoinHashTable::kNone, std::memory_order_relaxed);
  });

  // Phase 2: every thread copies its own local buffers and inserts them.
  pool.run(workers, [&](int tid) {
    for (size_t li = static_cast<size_t>(tid); li < num_locals; li += static_cast<size_t>(workers)) {
      auto& local = static_cast<HashBuildLocal&>(*locals[li]);
      const uint64_t base = offsets[li];
      const size_t n = local.keys.size();
      if (n == 0) continue;
      std::memcpy(t.keys_.data() + base, local.keys.data(), n * sizeof(int64_t));
      for (size_t c = 0; c < payload_schema_.size(); ++c) {
        const size_t w = width(payload_schema_[c].phys);
        std::memcpy(t.payload_[c].data() + base * w, local.payload[c].data(), n * w);
      }
      for (uint64_t e = base; e < base + n; ++e) {
        const uint64_t b = hash_u64(static_cast<uint64_t>(t.keys_[e])) & t.mask_;
        t.next_[e] = t.heads_[b].exchange(static_cast<uint32_t>(e), std::memory_order_relaxed);
      }
    }
  });

  // Phase 3 (inner joins): the probe returns the first match only, so build
  // keys must be unique.
  if (type_ == JoinType::Inner && total > 0) {
    std::atomic<bool> duplicate{false};
    pool.run(workers, [&](int tid) {
      const uint64_t begin = total * static_cast<uint64_t>(tid) / static_cast<uint64_t>(workers);
      const uint64_t end = total * static_cast<uint64_t>(tid + 1) / static_cast<uint64_t>(workers);
      for (uint64_t e = begin; e < end && !duplicate.load(std::memory_order_relaxed); ++e) {
        for (uint32_t x = t.next_[e]; x != JoinHashTable::kNone; x = t.next_[x]) {
          if (t.keys_[x] == t.keys_[e]) {
            duplicate.store(true, std::memory_order_relaxed);
            break;
          }
        }
      }
    });
    if (duplicate.load()) {
      throw Error("hash join: build keys are not unique (only N:1 inner joins are supported)");
    }
  }
  for (auto& l : locals) l.reset();
}

}  // namespace graupel
