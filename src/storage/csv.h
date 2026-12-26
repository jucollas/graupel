// Loader for delimited text files (the format DuckDB's COPY ... TO writes).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "storage/format.h"

namespace graupel {

struct CsvOptions {
  char delimiter = '|';
  bool header = false;
  // Indices (into `schema`) of the fields to keep; empty keeps all of them.
  std::vector<int> keep;
};

// `schema` has one entry per field in the file. Fields may be quoted with '"'
// (a doubled quote inside is an escaped quote). Returns one ColumnData per kept
// field. Errors report the line number.
std::vector<ColumnData> parse_csv(std::string_view text, const Schema& schema, const CsvOptions& opts);
std::vector<ColumnData> read_csv(const std::string& path, const Schema& schema, const CsvOptions& opts);

}  // namespace graupel
