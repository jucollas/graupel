// Writing and reading table files, and a catalog that maps table names to
// files in a data directory.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "storage/format.h"

namespace graupel {

struct WriteOptions {
  uint32_t block_rows = 65536;
  bool dictionary = true;              // dictionary-encode low-cardinality text
  uint32_t dict_max_values = 65536;    // above this many distinct values, store plain
  std::string sort_by;                 // optional column to sort rows by before writing
};

// Writes `columns` (described by `schema`) to a new table file.
void write_table(const std::string& path, const Schema& schema, const std::vector<ColumnData>& columns,
                 const WriteOptions& opts);

// A read-only, memory-mapped table file. Column chunks are used in place:
// scans hand out pointers into the mapping instead of copying.
class Table {
 public:
  static std::shared_ptr<Table> open(const std::string& path, const std::string& name = "");
  ~Table();
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  const TableMeta& meta() const { return meta_; }
  const std::string& name() const { return name_; }
  const std::string& path() const { return path_; }
  uint64_t file_size() const { return size_; }

  // Asks the kernel to start reading the chunks of `columns` in `block`
  // (madvise MADV_WILLNEED), unless the chunk's first page is already in
  // memory. Only a hint: it never changes results.
  void prefetch(size_t block, const std::vector<int>& columns) const;

  const std::byte* chunk(size_t block, size_t column) const {
    return base_ + meta_.blocks[block].chunks[column].offset;
  }
  template <class T>
  const T* fixed(size_t block, size_t column) const {
    return reinterpret_cast<const T*>(chunk(block, column));
  }
  // Plain text chunk accessors.
  const uint32_t* text_offsets(size_t block, size_t column) const { return fixed<uint32_t>(block, column); }
  const char* text_bytes(size_t block, size_t column) const {
    return reinterpret_cast<const char*>(text_offsets(block, column) + meta_.blocks[block].rows + 1);
  }

 private:
  Table() = default;
  std::string name_;
  std::string path_;
  TableMeta meta_;
  const std::byte* base_ = nullptr;
  size_t size_ = 0;
};

// Asks the kernel to drop the file from the page cache (posix_fadvise
// DONTNEED), so the next scan reads from disk. Works without root as long as
// no process keeps the pages mapped.
void evict_from_page_cache(const std::string& path);
// Fraction of the file's pages that are currently in the page cache.
double resident_fraction(const std::string& path);

// Tables of a data directory: <dir>/<name>.grpl, opened on first use.
class Catalog {
 public:
  explicit Catalog(std::string dir) : dir_(std::move(dir)) {}

  std::shared_ptr<Table> table(const std::string& name);
  std::string table_path(const std::string& name) const { return dir_ + "/" + name + ".grpl"; }
  std::vector<std::string> open_paths() const;
  void close_all();
  const std::string& dir() const { return dir_; }

 private:
  std::string dir_;
  mutable std::mutex mu_;
  std::map<std::string, std::shared_ptr<Table>> tables_;
};

}  // namespace graupel
