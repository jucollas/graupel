// Vectors and batches: the unit of data that flows between operators.
//
// A Batch holds up to `batch_size` rows (2048 by default) as one Vector per
// column. Vectors are views: a scan points them straight into the
// memory-mapped table, and expression results point into buffers owned by the
// operator that computed them. Filtering does not move data; it narrows the
// batch's selection vector, the ascending list of physical row positions that
// are still active. Every kernel reads and writes values at physical
// positions, so all vectors of a batch stay aligned with one selection.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"
#include "storage/format.h"

namespace graupel {

inline constexpr uint32_t kDefaultBatchSize = 2048;

// Physical representation of a vector's values.
enum class PhysType : uint8_t {
  I64,  // INT64 and DECIMAL (unscaled)
  I32,  // DATE (days since epoch)
  U32,  // dictionary-encoded TEXT (codes)
  Str,  // plain TEXT (std::string_view)
};

PhysType physical_type(Type t, Encoding e);
const char* to_string(PhysType p);

struct Vector {
  Type type;
  PhysType phys = PhysType::I64;
  const void* data = nullptr;
  const Dictionary* dict = nullptr;  // for U32 vectors

  template <class T>
  const T* as() const {
    return static_cast<const T*>(data);
  }
};

struct Batch {
  std::vector<Vector> cols;
  uint32_t size = 0;              // physical rows
  const uint32_t* sel = nullptr;  // active rows (ascending); nullptr means all of [0, size)
  uint32_t count = 0;             // number of active rows
};

// Name and type of one column flowing between operators.
struct ColumnInfo {
  std::string name;
  Type type;
  PhysType phys = PhysType::I64;
  const Dictionary* dict = nullptr;
};
using InputSchema = std::vector<ColumnInfo>;

int find_column(const InputSchema& schema, std::string_view name);  // -1 if missing

// Calls f(row) for every active row position.
template <class F>
inline void for_each_active(const uint32_t* sel, uint32_t n, F&& f) {
  if (sel != nullptr) {
    for (uint32_t i = 0; i < n; ++i) f(sel[i]);
  } else {
    for (uint32_t i = 0; i < n; ++i) f(i);
  }
}

}  // namespace graupel
