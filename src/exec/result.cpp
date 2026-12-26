#include "exec/result.h"

#include <algorithm>
#include <cmath>

namespace graupel {

int ResultTable::column_index(std::string_view name) const {
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == name) return static_cast<int>(i);
  }
  return -1;
}

void ResultTable::sort_by(const std::vector<SortKey>& keys) {
  std::vector<std::pair<size_t, bool>> idx;
  for (const SortKey& k : keys) {
    const int i = column_index(k.column);
    if (i < 0) throw Error("ORDER BY: unknown result column '" + k.column + "'");
    idx.emplace_back(static_cast<size_t>(i), k.descending);
  }
  std::stable_sort(rows.begin(), rows.end(), [&](const std::vector<Value>& a, const std::vector<Value>& b) {
    for (const auto& [i, desc] : idx) {
      const int c = a[i].compare(b[i]);
      if (c != 0) return desc ? c > 0 : c < 0;
    }
    return false;
  });
}

void ResultTable::sort_all() {
  std::sort(rows.begin(), rows.end(), [](const std::vector<Value>& a, const std::vector<Value>& b) {
    for (size_t i = 0; i < a.size(); ++i) {
      const int c = a[i].compare(b[i]);
      if (c != 0) return c < 0;
    }
    return false;
  });
}

void ResultTable::limit(int64_t n) {
  if (n >= 0 && rows.size() > static_cast<size_t>(n)) rows.resize(static_cast<size_t>(n));
}

void ResultTable::select(const std::vector<std::string>& columns) {
  std::vector<size_t> idx;
  for (const std::string& c : columns) {
    const int i = column_index(c);
    if (i < 0) throw Error("unknown result column '" + c + "'");
    idx.push_back(static_cast<size_t>(i));
  }
  std::vector<std::string> new_names;
  std::vector<Type> new_types;
  for (size_t i : idx) {
    new_names.push_back(names[i]);
    new_types.push_back(types[i]);
  }
  for (auto& row : rows) {
    std::vector<Value> r;
    r.reserve(idx.size());
    for (size_t i : idx) r.push_back(std::move(row[i]));
    row = std::move(r);
  }
  names = std::move(new_names);
  types = std::move(new_types);
}

std::string ResultTable::to_text(char delim) const {
  std::string out;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i > 0) out += delim;
    out += names[i];
  }
  out += '\n';
  for (const auto& row : rows) {
    for (size_t i = 0; i < row.size(); ++i) {
      if (i > 0) out += delim;
      out += row[i].to_string();
    }
    out += '\n';
  }
  return out;
}

bool results_equal(const ResultTable& a, const ResultTable& b, double rel_tol, std::string* why) {
  auto fail = [&](const std::string& msg) {
    if (why != nullptr) *why = msg;
    return false;
  };
  if (a.names != b.names) return fail("different column names");
  if (a.rows.size() != b.rows.size()) {
    return fail("different row counts: " + std::to_string(a.rows.size()) + " vs " + std::to_string(b.rows.size()));
  }
  for (size_t r = 0; r < a.rows.size(); ++r) {
    for (size_t c = 0; c < a.names.size(); ++c) {
      const Value& x = a.rows[r][c];
      const Value& y = b.rows[r][c];
      bool same = false;
      if (x.is_null || y.is_null) {
        same = x.is_null == y.is_null;
      } else if (x.type.id == TypeId::Double || y.type.id == TypeId::Double) {
        const double dx = x.type.id == TypeId::Double ? x.d : static_cast<double>(x.i);
        const double dy = y.type.id == TypeId::Double ? y.d : static_cast<double>(y.i);
        same = std::fabs(dx - dy) <= rel_tol * std::max({1.0, std::fabs(dx), std::fabs(dy)});
      } else {
        same = x.type.id == y.type.id && x.compare(y) == 0;
      }
      if (!same) {
        return fail("row " + std::to_string(r) + ", column '" + a.names[c] + "': " + x.to_string() + " vs " +
                    y.to_string());
      }
    }
  }
  return true;
}

}  // namespace graupel
