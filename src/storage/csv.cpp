#include "storage/csv.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace graupel {

std::vector<ColumnData> parse_csv(std::string_view text, const Schema& schema, const CsvOptions& opts) {
  const size_t num_fields = schema.size();
  if (num_fields == 0) throw Error("CSV schema is empty");

  // keep_slot[f] = output column index for field f, or -1 if dropped.
  std::vector<int> keep_slot(num_fields, -1);
  std::vector<ColumnData> out;
  if (opts.keep.empty()) {
    for (size_t f = 0; f < num_fields; ++f) {
      keep_slot[f] = static_cast<int>(f);
      out.emplace_back(schema[f].type);
    }
  } else {
    for (const int f : opts.keep) {
      if (f < 0 || static_cast<size_t>(f) >= num_fields) throw Error("CSV keep index out of range");
      keep_slot[static_cast<size_t>(f)] = static_cast<int>(out.size());
      out.emplace_back(schema[static_cast<size_t>(f)].type);
    }
  }

  const char delim = opts.delimiter;
  const size_t n = text.size();
  size_t pos = 0;
  uint64_t line = 1;
  if (opts.header) {
    const size_t nl = text.find('\n');
    pos = nl == std::string_view::npos ? n : nl + 1;
    ++line;
  }

  std::string unquoted;
  auto error = [&](size_t field, const std::string& msg) {
    return Error("CSV line " + std::to_string(line) + ", column '" + schema[field].name + "': " + msg);
  };

  while (pos < n) {
    // Skip empty lines (including a final "\n").
    if (text[pos] == '\n' || (text[pos] == '\r' && pos + 1 < n && text[pos + 1] == '\n')) {
      pos += text[pos] == '\r' ? 2 : 1;
      ++line;
      continue;
    }
    for (size_t f = 0; f < num_fields; ++f) {
      std::string_view value;
      if (pos < n && text[pos] == '"') {
        unquoted.clear();
        ++pos;
        for (;;) {
          const size_t q = text.find('"', pos);
          if (q == std::string_view::npos) throw error(f, "unterminated quoted field");
          unquoted.append(text.substr(pos, q - pos));
          if (q + 1 < n && text[q + 1] == '"') {
            unquoted.push_back('"');
            pos = q + 2;
          } else {
            pos = q + 1;
            break;
          }
        }
        value = unquoted;
      } else {
        const size_t start = pos;
        while (pos < n && text[pos] != delim && text[pos] != '\n' && text[pos] != '\r') ++pos;
        value = text.substr(start, pos - start);
      }

      // Field terminator.
      if (f + 1 < num_fields) {
        if (pos >= n || text[pos] != delim) throw error(f, "expected " + std::to_string(num_fields) + " fields");
        ++pos;
      } else {
        if (pos < n && text[pos] == '\r') ++pos;
        if (pos < n) {
          if (text[pos] != '\n') throw error(f, "too many fields");
          ++pos;
        }
      }

      const int slot = keep_slot[f];
      if (slot < 0) continue;
      ColumnData& col = out[static_cast<size_t>(slot)];
      try {
        switch (schema[f].type.id) {
          case TypeId::Int64: col.ints.push_back(parse_int64(value)); break;
          case TypeId::Decimal: col.ints.push_back(parse_decimal(value, schema[f].type.scale)); break;
          case TypeId::Date: col.dates.push_back(parse_date(value)); break;
          case TypeId::Text: col.append_text(value); break;
          case TypeId::Double: throw Error("DOUBLE columns cannot be stored");
        }
      } catch (const Error& e) {
        throw error(f, e.what());
      }
    }
    ++line;
  }
  return out;
}

std::vector<ColumnData> read_csv(const std::string& path, const Schema& schema, const CsvOptions& opts) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) throw Error("cannot open '" + path + "': " + std::strerror(errno));
  struct stat st;
  if (::fstat(fd, &st) != 0) {
    ::close(fd);
    throw Error("cannot stat '" + path + "'");
  }
  const size_t size = static_cast<size_t>(st.st_size);
  if (size == 0) {
    ::close(fd);
    return parse_csv(std::string_view(), schema, opts);
  }
  void* p = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) throw Error("cannot mmap '" + path + "'");
  ::madvise(p, size, MADV_SEQUENTIAL);
  try {
    auto result = parse_csv(std::string_view(static_cast<const char*>(p), size), schema, opts);
    ::munmap(p, size);
    return result;
  } catch (...) {
    ::munmap(p, size);
    throw;
  }
}

}  // namespace graupel
