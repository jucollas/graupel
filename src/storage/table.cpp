#include "storage/table.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>
#include <unordered_map>

namespace graupel {

namespace {

constexpr char kMagic[8] = {'G', 'R', 'A', 'U', 'P', 'E', 'L', '1'};
constexpr uint32_t kFormatVersion = 1;

// ---------------------------------------------------------------------------
// Footer serialization: little-endian fixed-width integers and
// length-prefixed strings.

class Writer {
 public:
  void u8(uint8_t v) { buf_.push_back(static_cast<char>(v)); }
  void u32(uint32_t v) { raw(&v, sizeof v); }
  void u64(uint64_t v) { raw(&v, sizeof v); }
  void i64(int64_t v) { raw(&v, sizeof v); }
  void str(std::string_view s) {
    u32(static_cast<uint32_t>(s.size()));
    buf_.append(s);
  }
  const std::string& data() const { return buf_; }

 private:
  void raw(const void* p, size_t n) { buf_.append(static_cast<const char*>(p), n); }
  std::string buf_;
};

class Reader {
 public:
  Reader(const std::byte* p, size_t n) : p_(p), n_(n) {}
  uint8_t u8() { return get<uint8_t>(); }
  uint32_t u32() { return get<uint32_t>(); }
  uint64_t u64() { return get<uint64_t>(); }
  int64_t i64() { return get<int64_t>(); }
  std::string str() {
    const uint32_t len = u32();
    need(len);
    std::string s(reinterpret_cast<const char*>(p_ + pos_), len);
    pos_ += len;
    return s;
  }

 private:
  template <class T>
  T get() {
    need(sizeof(T));
    T v;
    std::memcpy(&v, p_ + pos_, sizeof(T));
    pos_ += sizeof(T);
    return v;
  }
  void need(size_t k) const {
    if (pos_ + k > n_) throw Error("table footer is truncated or corrupt");
  }
  const std::byte* p_;
  size_t n_;
  size_t pos_ = 0;
};

// Buffered file output that tracks the current offset.
class FileOut {
 public:
  explicit FileOut(const std::string& path) : f_(path, std::ios::binary | std::ios::trunc) {
    if (!f_) throw Error("cannot create '" + path + "'");
  }
  void write(const void* p, size_t n) {
    f_.write(static_cast<const char*>(p), static_cast<std::streamsize>(n));
    pos_ += n;
  }
  void pad_to(uint64_t alignment) {
    static const char zeros[64] = {};
    const uint64_t pad = (alignment - pos_ % alignment) % alignment;
    write(zeros, pad);
  }
  uint64_t pos() const { return pos_; }
  void close(const std::string& path) {
    f_.close();
    if (!f_) throw Error("error while writing '" + path + "'");
  }

 private:
  std::ofstream f_;
  uint64_t pos_ = 0;
};

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n')) s.remove_suffix(1);
  return s;
}

}  // namespace

// ---------------------------------------------------------------------------
// format.h helpers

Schema parse_schema(std::string_view spec) {
  Schema schema;
  size_t start = 0;
  int depth = 0;
  for (size_t i = 0; i <= spec.size(); ++i) {
    if (i < spec.size() && spec[i] == '(') ++depth;
    if (i < spec.size() && spec[i] == ')') --depth;
    if (i == spec.size() || (spec[i] == ',' && depth == 0)) {
      const std::string_view item = trim(spec.substr(start, i - start));
      start = i + 1;
      if (item.empty()) continue;
      const size_t colon = item.find(':');
      if (colon == std::string_view::npos) throw Error("schema entry needs name:type: '" + std::string(item) + "'");
      schema.push_back({std::string(trim(item.substr(0, colon))), parse_type(item.substr(colon + 1))});
    }
  }
  if (schema.empty()) throw Error("empty schema");
  return schema;
}

uint32_t Dictionary::lower_bound(std::string_view s) const {
  return static_cast<uint32_t>(std::lower_bound(values.begin(), values.end(), s,
                                                [](const std::string& a, std::string_view b) { return a < b; }) -
                               values.begin());
}

uint32_t Dictionary::upper_bound(std::string_view s) const {
  return static_cast<uint32_t>(std::upper_bound(values.begin(), values.end(), s,
                                                [](std::string_view a, const std::string& b) { return a < b; }) -
                               values.begin());
}

bool Dictionary::find(std::string_view s, uint32_t* code) const {
  const uint32_t k = lower_bound(s);
  if (k < values.size() && values[k] == s) {
    *code = k;
    return true;
  }
  return false;
}

int TableMeta::find_column(std::string_view name) const {
  for (size_t i = 0; i < columns.size(); ++i) {
    if (columns[i].name == name) return static_cast<int>(i);
  }
  return -1;
}

size_t ColumnData::size() const {
  switch (type.id) {
    case TypeId::Int64:
    case TypeId::Decimal: return ints.size();
    case TypeId::Date: return dates.size();
    case TypeId::Text: return offsets.size() - 1;
    case TypeId::Double: return 0;
  }
  return 0;
}

Value ColumnData::value(size_t i) const {
  switch (type.id) {
    case TypeId::Int64: return Value::int64(ints[i]);
    case TypeId::Decimal: return Value::decimal(ints[i], type.scale);
    case TypeId::Date: return Value::date(dates[i]);
    case TypeId::Text: return Value::text(std::string(text(i)));
    case TypeId::Double: break;
  }
  throw Error("unsupported column type");
}

void ColumnData::append(const Value& v) {
  switch (type.id) {
    case TypeId::Int64:
    case TypeId::Decimal: ints.push_back(static_cast<int64_t>(v.i)); return;
    case TypeId::Date: dates.push_back(static_cast<int32_t>(v.i)); return;
    case TypeId::Text: append_text(v.s); return;
    case TypeId::Double: break;
  }
  throw Error("unsupported column type");
}

// ---------------------------------------------------------------------------
// Writer

void write_table(const std::string& path, const Schema& schema, const std::vector<ColumnData>& columns,
                 const WriteOptions& opts) {
  if (schema.size() != columns.size()) throw Error("write_table: schema and data have different column counts");
  if (opts.block_rows == 0) throw Error("write_table: block_rows must be positive");
  const size_t num_cols = schema.size();
  const size_t n = num_cols == 0 ? 0 : columns[0].size();
  for (size_t c = 0; c < num_cols; ++c) {
    if (!(columns[c].type == schema[c].type)) throw Error("write_table: type mismatch in column " + schema[c].name);
    if (schema[c].type.id == TypeId::Double) throw Error("write_table: DOUBLE columns cannot be stored");
    if (columns[c].size() != n) throw Error("write_table: columns have different lengths");
  }
  if (n > std::numeric_limits<uint32_t>::max()) throw Error("write_table: too many rows");

  // Row order: load order, or stably sorted by one column.
  std::vector<uint32_t> perm(n);
  std::iota(perm.begin(), perm.end(), 0u);
  if (!opts.sort_by.empty()) {
    size_t sc = num_cols;
    for (size_t c = 0; c < num_cols; ++c) {
      if (schema[c].name == opts.sort_by) sc = c;
    }
    if (sc == num_cols) throw Error("write_table: unknown sort column '" + opts.sort_by + "'");
    const ColumnData& key = columns[sc];
    switch (key.type.id) {
      case TypeId::Int64:
      case TypeId::Decimal:
        std::stable_sort(perm.begin(), perm.end(), [&](uint32_t a, uint32_t b) { return key.ints[a] < key.ints[b]; });
        break;
      case TypeId::Date:
        std::stable_sort(perm.begin(), perm.end(), [&](uint32_t a, uint32_t b) { return key.dates[a] < key.dates[b]; });
        break;
      case TypeId::Text:
        std::stable_sort(perm.begin(), perm.end(), [&](uint32_t a, uint32_t b) { return key.text(a) < key.text(b); });
        break;
      case TypeId::Double: break;
    }
  }

  TableMeta meta;
  meta.rows = n;
  meta.block_rows = opts.block_rows;
  meta.sorted_by = opts.sort_by;
  meta.columns.resize(num_cols);

  // Dictionary encoding: one sorted dictionary per text column, shared by all
  // blocks, so codes are comparable across blocks and threads.
  std::vector<std::vector<uint32_t>> codes(num_cols);
  for (size_t c = 0; c < num_cols; ++c) {
    meta.columns[c].name = schema[c].name;
    meta.columns[c].type = schema[c].type;
    if (schema[c].type.id != TypeId::Text || !opts.dictionary) continue;
    const ColumnData& col = columns[c];
    std::unordered_map<std::string_view, uint32_t> distinct;
    bool too_many = false;
    for (size_t i = 0; i < n; ++i) {
      if (distinct.emplace(col.text(i), 0).second && distinct.size() > opts.dict_max_values) {
        too_many = true;
        break;
      }
    }
    if (too_many) continue;
    auto dict = std::make_shared<Dictionary>();
    std::vector<std::string_view> sorted;
    sorted.reserve(distinct.size());
    for (const auto& kv : distinct) sorted.push_back(kv.first);
    std::sort(sorted.begin(), sorted.end());
    for (uint32_t k = 0; k < sorted.size(); ++k) {
      distinct[sorted[k]] = k;
      dict->values.emplace_back(sorted[k]);
    }
    codes[c].resize(n);
    for (size_t i = 0; i < n; ++i) codes[c][i] = distinct[col.text(i)];
    meta.columns[c].encoding = Encoding::Dict;
    meta.columns[c].dict = std::move(dict);
  }

  FileOut out(path);
  out.write(kMagic, sizeof kMagic);

  std::vector<int64_t> tmp64;
  std::vector<int32_t> tmp32;
  std::vector<uint32_t> tmpu32;
  std::string tmp_chars;
  for (uint64_t begin = 0; begin < n; begin += opts.block_rows) {
    const uint64_t end = std::min<uint64_t>(n, begin + opts.block_rows);
    const uint32_t rows = static_cast<uint32_t>(end - begin);
    BlockMeta block;
    block.first_row = begin;
    block.rows = rows;
    block.chunks.resize(num_cols);
    for (size_t c = 0; c < num_cols; ++c) {
      const ColumnData& col = columns[c];
      ChunkMeta& chunk = block.chunks[c];
      out.pad_to(64);
      chunk.offset = out.pos();
      if (meta.columns[c].encoding == Encoding::Dict) {
        tmpu32.resize(rows);
        for (uint32_t r = 0; r < rows; ++r) tmpu32[r] = codes[c][perm[begin + r]];
        const auto [mn, mx] = std::minmax_element(tmpu32.begin(), tmpu32.end());
        chunk.min = *mn;
        chunk.max = *mx;
        out.write(tmpu32.data(), rows * sizeof(uint32_t));
      } else {
        switch (col.type.id) {
          case TypeId::Int64:
          case TypeId::Decimal: {
            tmp64.resize(rows);
            for (uint32_t r = 0; r < rows; ++r) tmp64[r] = col.ints[perm[begin + r]];
            const auto [mn, mx] = std::minmax_element(tmp64.begin(), tmp64.end());
            chunk.min = *mn;
            chunk.max = *mx;
            out.write(tmp64.data(), rows * sizeof(int64_t));
            break;
          }
          case TypeId::Date: {
            tmp32.resize(rows);
            for (uint32_t r = 0; r < rows; ++r) tmp32[r] = col.dates[perm[begin + r]];
            const auto [mn, mx] = std::minmax_element(tmp32.begin(), tmp32.end());
            chunk.min = *mn;
            chunk.max = *mx;
            out.write(tmp32.data(), rows * sizeof(int32_t));
            break;
          }
          case TypeId::Text: {
            tmpu32.resize(rows + 1);
            tmp_chars.clear();
            tmpu32[0] = 0;
            std::string_view mn = col.text(perm[begin]);
            std::string_view mx = mn;
            for (uint32_t r = 0; r < rows; ++r) {
              const std::string_view s = col.text(perm[begin + r]);
              mn = std::min(mn, s);
              mx = std::max(mx, s);
              tmp_chars.append(s);
              if (tmp_chars.size() > std::numeric_limits<uint32_t>::max()) {
                throw Error("write_table: text block larger than 4 GiB; use smaller blocks");
              }
              tmpu32[r + 1] = static_cast<uint32_t>(tmp_chars.size());
            }
            chunk.min_str = std::string(mn);
            chunk.max_str = std::string(mx);
            out.write(tmpu32.data(), (rows + 1) * sizeof(uint32_t));
            out.write(tmp_chars.data(), tmp_chars.size());
            break;
          }
          case TypeId::Double: break;
        }
      }
      chunk.size = out.pos() - chunk.offset;
    }
    meta.blocks.push_back(std::move(block));
  }

  // Footer.
  Writer w;
  w.u32(kFormatVersion);
  w.u64(meta.rows);
  w.u32(meta.block_rows);
  w.str(meta.sorted_by);
  w.u32(static_cast<uint32_t>(num_cols));
  for (const ColumnMeta& cm : meta.columns) {
    w.str(cm.name);
    w.u8(static_cast<uint8_t>(cm.type.id));
    w.u8(static_cast<uint8_t>(cm.type.scale));
    w.u8(static_cast<uint8_t>(cm.encoding));
    if (cm.encoding == Encoding::Dict) {
      w.u32(static_cast<uint32_t>(cm.dict->values.size()));
      for (const std::string& v : cm.dict->values) w.str(v);
    }
  }
  w.u32(static_cast<uint32_t>(meta.blocks.size()));
  for (const BlockMeta& b : meta.blocks) {
    w.u64(b.first_row);
    w.u32(b.rows);
    for (size_t c = 0; c < num_cols; ++c) {
      const ChunkMeta& ch = b.chunks[c];
      w.u64(ch.offset);
      w.u64(ch.size);
      w.i64(ch.min);
      w.i64(ch.max);
      if (meta.columns[c].type.id == TypeId::Text && meta.columns[c].encoding == Encoding::Plain) {
        w.str(ch.min_str);
        w.str(ch.max_str);
      }
    }
  }
  out.pad_to(8);
  const uint64_t footer_offset = out.pos();
  out.write(w.data().data(), w.data().size());
  out.write(&footer_offset, sizeof footer_offset);
  out.write(kMagic, sizeof kMagic);
  out.close(path);
}

// ---------------------------------------------------------------------------
// Reader

std::shared_ptr<Table> Table::open(const std::string& path, const std::string& name) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) throw Error("cannot open table '" + path + "': " + std::strerror(errno));
  struct stat st;
  if (::fstat(fd, &st) != 0) {
    ::close(fd);
    throw Error("cannot stat '" + path + "'");
  }
  const size_t size = static_cast<size_t>(st.st_size);
  if (size < 2 * sizeof kMagic + sizeof(uint64_t)) {
    ::close(fd);
    throw Error("'" + path + "' is not a graupel table (too small)");
  }
  void* p = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) throw Error("cannot mmap '" + path + "'");

  std::shared_ptr<Table> t(new Table());
  t->base_ = static_cast<const std::byte*>(p);
  t->size_ = size;
  t->path_ = path;
  t->name_ = name;

  const std::byte* base = t->base_;
  if (std::memcmp(base, kMagic, sizeof kMagic) != 0 || std::memcmp(base + size - sizeof kMagic, kMagic, sizeof kMagic) != 0) {
    throw Error("'" + path + "' is not a graupel table (bad magic)");
  }
  uint64_t footer_offset = 0;
  std::memcpy(&footer_offset, base + size - sizeof kMagic - sizeof footer_offset, sizeof footer_offset);
  const size_t footer_end = size - sizeof kMagic - sizeof footer_offset;
  if (footer_offset < sizeof kMagic || footer_offset > footer_end) throw Error("'" + path + "': bad footer offset");

  Reader r(base + footer_offset, footer_end - footer_offset);
  if (r.u32() != kFormatVersion) throw Error("'" + path + "': unsupported format version");
  TableMeta& meta = t->meta_;
  meta.rows = r.u64();
  meta.block_rows = r.u32();
  meta.sorted_by = r.str();
  const uint32_t num_cols = r.u32();
  meta.columns.resize(num_cols);
  for (ColumnMeta& cm : meta.columns) {
    cm.name = r.str();
    const uint8_t type_id = r.u8();
    if (type_id > static_cast<uint8_t>(TypeId::Text)) throw Error("'" + path + "': bad column type");
    cm.type.id = static_cast<TypeId>(type_id);
    cm.type.scale = static_cast<int8_t>(r.u8());
    cm.encoding = static_cast<Encoding>(r.u8());
    if (cm.encoding == Encoding::Dict) {
      auto dict = std::make_shared<Dictionary>();
      const uint32_t k = r.u32();
      dict->values.reserve(k);
      for (uint32_t j = 0; j < k; ++j) dict->values.push_back(r.str());
      cm.dict = std::move(dict);
    }
  }
  const uint32_t num_blocks = r.u32();
  meta.blocks.resize(num_blocks);
  uint64_t total_rows = 0;
  for (BlockMeta& b : meta.blocks) {
    b.first_row = r.u64();
    b.rows = r.u32();
    total_rows += b.rows;
    b.chunks.resize(num_cols);
    for (uint32_t c = 0; c < num_cols; ++c) {
      ChunkMeta& ch = b.chunks[c];
      ch.offset = r.u64();
      ch.size = r.u64();
      ch.min = r.i64();
      ch.max = r.i64();
      const ColumnMeta& cm = meta.columns[c];
      if (cm.type.id == TypeId::Text && cm.encoding == Encoding::Plain) {
        ch.min_str = r.str();
        ch.max_str = r.str();
      }
      if (ch.offset + ch.size > footer_offset || ch.offset % 8 != 0) throw Error("'" + path + "': bad chunk range");
    }
  }
  if (total_rows != meta.rows) throw Error("'" + path + "': block row counts do not add up");
  return t;
}

Table::~Table() {
  if (base_ != nullptr) ::munmap(const_cast<std::byte*>(base_), size_);
}

void Table::prefetch(size_t block, const std::vector<int>& columns) const {
  static const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
  const BlockMeta& b = meta_.blocks[block];
  for (const int c : columns) {
    const ChunkMeta& ch = b.chunks[static_cast<size_t>(c)];
    if (ch.size == 0) continue;
    const size_t begin = ch.offset / page * page;
    const size_t end = ch.offset + ch.size;
    void* addr = const_cast<std::byte*>(base_ + begin);
    unsigned char resident = 0;
    if (::mincore(addr, 1, &resident) == 0 && (resident & 1) != 0) continue;  // already cached
    ::madvise(addr, end - begin, MADV_WILLNEED);
  }
}

void evict_from_page_cache(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) throw Error("cannot open '" + path + "'");
  ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
  ::close(fd);
}

double resident_fraction(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  if (::fstat(fd, &st) != 0 || st.st_size == 0) {
    ::close(fd);
    return 0;
  }
  const size_t size = static_cast<size_t>(st.st_size);
  void* p = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) return 0;
  const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
  const size_t pages = (size + page - 1) / page;
  std::vector<unsigned char> vec(pages);
  double fraction = 0;
  if (::mincore(p, size, vec.data()) == 0) {
    size_t resident = 0;
    for (unsigned char v : vec) resident += v & 1;
    fraction = static_cast<double>(resident) / static_cast<double>(pages);
  }
  ::munmap(p, size);
  return fraction;
}

// ---------------------------------------------------------------------------
// Catalog

std::shared_ptr<Table> Catalog::table(const std::string& name) {
  std::lock_guard lock(mu_);
  auto it = tables_.find(name);
  if (it != tables_.end()) return it->second;
  auto t = Table::open(table_path(name), name);
  tables_[name] = t;
  return t;
}

std::vector<std::string> Catalog::open_paths() const {
  std::lock_guard lock(mu_);
  std::vector<std::string> paths;
  for (const auto& kv : tables_) paths.push_back(kv.second->path());
  return paths;
}

void Catalog::close_all() {
  std::lock_guard lock(mu_);
  tables_.clear();
}

}  // namespace graupel
