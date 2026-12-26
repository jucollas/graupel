// Materialized query results.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace graupel {

struct SortKey {
  std::string column;
  bool descending = false;
};

struct ResultTable {
  std::vector<std::string> names;
  std::vector<Type> types;
  std::vector<std::vector<Value>> rows;

  int column_index(std::string_view name) const;  // -1 if missing
  void sort_by(const std::vector<SortKey>& keys);  // stable
  void sort_all();                                 // canonical order of whole rows
  void limit(int64_t n);
  void select(const std::vector<std::string>& columns);
  // Header line and one line per row, fields separated by `delim`.
  std::string to_text(char delim = '|') const;
};

// Cell-by-cell comparison; doubles are compared with a relative tolerance.
// On mismatch returns false and describes the first difference in *why.
bool results_equal(const ResultTable& a, const ResultTable& b, double rel_tol, std::string* why);

}  // namespace graupel
