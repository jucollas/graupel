// In-memory description of the on-disk table format.
//
// A table is one file. Rows are split into blocks of `block_rows` rows (the
// last block may be smaller). Inside a block every column is stored
// contiguously (PAX layout), so a scan reads only the columns it needs. The
// footer stores, for every block and column, the byte range and a zone map
// (minimum and maximum), which is what pruning uses to skip blocks.
//
//   [magic "GRAUPEL1"]
//   [block 0: column 0 | column 1 | ...]    each column 64-byte aligned
//   [block 1: ...]
//   [footer: schema, dictionaries, block and chunk metadata]
//   [u64 footer offset][magic "GRAUPEL1"]
//
// Column chunk encodings:
//   INT64, DECIMAL   int64_t[rows]
//   DATE             int32_t[rows]   days since 1970-01-01
//   TEXT, dict       uint32_t[rows]  codes into a sorted, table-wide dictionary
//   TEXT, plain      uint32_t offsets[rows + 1] followed by the bytes
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace graupel {

enum class Encoding : uint8_t { Plain = 0, Dict = 1 };

struct ColumnSpec {
  std::string name;
  Type type;
};
using Schema = std::vector<ColumnSpec>;

// Parses "a:int64,b:decimal(15,2),c:date,d:text".
Schema parse_schema(std::string_view spec);

// Sorted, de-duplicated values of a dictionary-encoded text column. Because it
// is sorted, comparing codes gives the same answer as comparing the strings,
// which lets predicates and zone maps work on codes.
struct Dictionary {
  std::vector<std::string> values;

  uint32_t lower_bound(std::string_view s) const;  // first code whose value >= s
  uint32_t upper_bound(std::string_view s) const;  // first code whose value > s
  bool find(std::string_view s, uint32_t* code) const;
};

struct ColumnMeta {
  std::string name;
  Type type;
  Encoding encoding = Encoding::Plain;
  std::shared_ptr<const Dictionary> dict;  // only for Encoding::Dict
};

// Location and zone map of one column inside one block.
struct ChunkMeta {
  uint64_t offset = 0;
  uint64_t size = 0;
  int64_t min = 0;  // integers, unscaled decimals, dates or dictionary codes
  int64_t max = 0;
  std::string min_str;  // plain text only
  std::string max_str;
};

struct BlockMeta {
  uint64_t first_row = 0;
  uint32_t rows = 0;
  std::vector<ChunkMeta> chunks;  // one per column
};

struct TableMeta {
  std::vector<ColumnMeta> columns;
  uint64_t rows = 0;
  uint32_t block_rows = 0;
  std::string sorted_by;  // empty when rows are in load order
  std::vector<BlockMeta> blocks;

  int find_column(std::string_view name) const;  // -1 if missing
};

// A whole column held in memory. Used by the CSV loader, the writer and tests.
struct ColumnData {
  Type type;
  std::vector<int64_t> ints;          // INT64 and DECIMAL
  std::vector<int32_t> dates;         // DATE
  std::vector<uint64_t> offsets{0};   // TEXT: value i is chars[offsets[i], offsets[i+1])
  std::string chars;

  explicit ColumnData(Type t = Type::int64()) : type(t) {}

  size_t size() const;
  void append_text(std::string_view s) {
    chars.append(s);
    offsets.push_back(chars.size());
  }
  std::string_view text(size_t i) const {
    return std::string_view(chars).substr(offsets[i], offsets[i + 1] - offsets[i]);
  }
  Value value(size_t i) const;
  void append(const Value& v);
};

}  // namespace graupel
