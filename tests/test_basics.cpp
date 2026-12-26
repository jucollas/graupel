// Types, dates and decimals; CSV parsing; the table file format; the thread pool.
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>

#include "common/thread_pool.h"
#include "storage/csv.h"
#include "storage/table.h"
#include "testing.h"

using namespace graupel;

// ---------------------------------------------------------------------------
// Types

TEST(dates_round_trip_and_known_values) {
  CHECK_EQ(parse_date("1970-01-01"), 0);
  CHECK_EQ(parse_date("1970-01-02"), 1);
  CHECK_EQ(parse_date("1969-12-31"), -1);
  CHECK_EQ(parse_date("2000-03-01") - parse_date("2000-02-28"), 2);  // 2000 is a leap year
  CHECK_EQ(parse_date("1900-03-01") - parse_date("1900-02-28"), 1);  // 1900 is not
  CHECK_EQ(format_date(parse_date("1998-09-02")), std::string("1998-09-02"));
  for (int32_t d = parse_date("0001-01-01"); d <= parse_date("9999-12-31"); d += 997) {
    CHECK_EQ(parse_date(format_date(d)), d);
  }
  CHECK_THROWS(parse_date("1999-02-29"));
  CHECK_THROWS(parse_date("2000-13-01"));
  CHECK_THROWS(parse_date("2000-1-01"));
  CHECK_THROWS(parse_date("abcd-ef-gh"));
}

TEST(decimals_parse_and_format) {
  CHECK_EQ(parse_decimal("12.34", 2), 1234);
  CHECK_EQ(parse_decimal("-0.5", 2), -50);
  CHECK_EQ(parse_decimal("7", 2), 700);
  CHECK_EQ(parse_decimal("7.", 2), 700);
  CHECK_EQ(parse_decimal(".25", 2), 25);
  CHECK_EQ(parse_decimal("1.230", 2), 123);  // extra zero digits are fine
  CHECK_THROWS(parse_decimal("1.234", 2));
  CHECK_THROWS(parse_decimal("1.2.3", 2));
  CHECK_THROWS(parse_decimal("", 2));
  CHECK_THROWS(parse_decimal("99999999999999999999", 0));
  CHECK_EQ(format_decimal(-5, 2), std::string("-0.05"));
  CHECK_EQ(format_decimal(0, 2), std::string("0.00"));
  CHECK_EQ(format_decimal(123456, 4), std::string("12.3456"));
  CHECK_EQ(format_decimal(7, 0), std::string("7"));
  const int128_t big = static_cast<int128_t>(std::numeric_limits<int64_t>::max()) * 1000;
  CHECK_EQ(format_int128(big), std::string("9223372036854775807000"));
  CHECK_EQ(format_int128(-big), std::string("-9223372036854775807000"));
  CHECK_EQ(Value::decimal("0.05").i, static_cast<int128_t>(5));
  CHECK_EQ(Value::decimal("0.05").type.scale, 2);
}

TEST(types_and_schemas_parse) {
  CHECK(parse_type("decimal(15,2)") == Type::decimal(2));
  CHECK(parse_type(" BIGINT ") == Type::int64());
  CHECK(parse_type("varchar") == Type::text());
  CHECK_THROWS(parse_type("decimal(40,2)"));
  CHECK_THROWS(parse_type("float"));
  const Schema s = parse_schema("a:int64, b:decimal(15,2) ,c:date,d:text");
  CHECK_EQ(s.size(), size_t{4});
  CHECK_EQ(s[1].name, std::string("b"));
  CHECK(s[1].type == Type::decimal(2));
  CHECK_THROWS(parse_schema("a"));
}

TEST(values_compare) {
  CHECK(Value::decimal(150, 2).compare(Value::decimal(15, 1)) == 0);
  CHECK(Value::decimal(149, 2).compare(Value::int64(2)) < 0);
  CHECK(Value::text("b").compare(Value::text("ab")) > 0);
  CHECK(Value::null(Type::int64()).compare(Value::int64(-5)) < 0);
}

// ---------------------------------------------------------------------------
// CSV

TEST(csv_parses_quotes_crlf_and_missing_final_newline) {
  const Schema s = parse_schema("id:int64,price:decimal(15,2),day:date,name:text");
  const std::string text =
      "1|17.5|1996-03-13|plain\r\n"
      "2|-0.01|1996-02-12|\"has | pipe\"\n"
      "3|0|1996-03-22|\"say \"\"hi\"\"\"\n"
      "\n"
      "4|12.34|2000-02-29|";
  const auto cols = parse_csv(text, s, CsvOptions{});
  CHECK_EQ(cols[0].size(), size_t{4});
  CHECK_EQ(cols[0].ints[3], 4);
  CHECK_EQ(cols[1].ints[0], 1750);
  CHECK_EQ(cols[1].ints[1], -1);
  CHECK_EQ(cols[2].dates[3], parse_date("2000-02-29"));
  CHECK_EQ(std::string(cols[3].text(0)), std::string("plain"));
  CHECK_EQ(std::string(cols[3].text(1)), std::string("has | pipe"));
  CHECK_EQ(std::string(cols[3].text(2)), std::string("say \"hi\""));
  CHECK_EQ(std::string(cols[3].text(3)), std::string(""));
}

TEST(csv_header_keep_and_errors) {
  const Schema s = parse_schema("a:int64,b:text,c:int64");
  CsvOptions o;
  o.header = true;
  o.delimiter = ',';
  o.keep = {2, 0};
  const auto cols = parse_csv("a,b,c\n1,x,10\n2,y,20\n", s, o);
  CHECK_EQ(cols.size(), size_t{2});
  CHECK_EQ(cols[0].ints[1], 20);
  CHECK_EQ(cols[1].ints[1], 2);
  bool reported_line = false;
  try {
    parse_csv("1|x|1\n2|y\n", s, CsvOptions{});
  } catch (const Error& e) {
    reported_line = std::string(e.what()).find("line 2") != std::string::npos;
  }
  CHECK(reported_line);
  CHECK_THROWS(parse_csv("1|x|1|9\n", s, CsvOptions{}));
  CHECK_THROWS(parse_csv("1|x|notanumber\n", s, CsvOptions{}));
}

// ---------------------------------------------------------------------------
// Storage

namespace {

// Reads value r of column c in block b straight from the file.
Value stored_value(const Table& t, size_t b, size_t c, uint32_t r) {
  const ColumnMeta& cm = t.meta().columns[c];
  switch (cm.type.id) {
    case TypeId::Int64: return Value::int64(t.fixed<int64_t>(b, c)[r]);
    case TypeId::Decimal: return Value::decimal(t.fixed<int64_t>(b, c)[r], cm.type.scale);
    case TypeId::Date: return Value::date(t.fixed<int32_t>(b, c)[r]);
    case TypeId::Text: {
      if (cm.encoding == Encoding::Dict) return Value::text(cm.dict->values[t.fixed<uint32_t>(b, c)[r]]);
      const uint32_t* off = t.text_offsets(b, c);
      return Value::text(std::string(t.text_bytes(b, c) + off[r], off[r + 1] - off[r]));
    }
    case TypeId::Double: break;
  }
  return Value();
}

}  // namespace

TEST(storage_round_trip_with_zone_maps) {
  std::mt19937_64 rng(tst::seed());
  const std::string dir = tst::temp_dir();
  for (int iter = 0; iter < tst::scaled(12); ++iter) {
    const size_t rows = std::uniform_int_distribution<size_t>(0, 3000)(rng);
    const tst::RandomTable rt = tst::random_table(rng, rows);
    WriteOptions w;
    w.block_rows = static_cast<uint32_t>(std::uniform_int_distribution<int>(1, 700)(rng));
    w.dictionary = iter % 3 != 0;
    w.dict_max_values = 50;
    const char* sort_cols[] = {"", "k", "d", "dt", "s", "t"};
    w.sort_by = sort_cols[iter % 6];
    const std::string path = dir + "/t" + std::to_string(iter) + ".grpl";
    write_table(path, rt.schema, rt.columns, w);
    const auto t = Table::open(path);
    const TableMeta& m = t->meta();
    CHECK_EQ(m.rows, static_cast<uint64_t>(rows));
    CHECK_EQ(m.blocks.size(), (rows + w.block_rows - 1) / w.block_rows);

    // The multiset of rows is preserved (order may change when sorted).
    std::vector<std::vector<Value>> expected(rows), actual;
    for (size_t r = 0; r < rows; ++r) {
      for (const ColumnData& c : rt.columns) expected[r].push_back(c.value(r));
    }
    for (size_t b = 0; b < m.blocks.size(); ++b) {
      const BlockMeta& blk = m.blocks[b];
      for (size_t c = 0; c < m.columns.size(); ++c) {
        // Zone maps are exactly the minimum and maximum of the block.
        Value mn, mx;
        for (uint32_t r = 0; r < blk.rows; ++r) {
          const Value v = stored_value(*t, b, c, r);
          if (r == 0 || v.compare(mn) < 0) mn = v;
          if (r == 0 || v.compare(mx) > 0) mx = v;
        }
        const ColumnMeta& cm = m.columns[c];
        const ChunkMeta& ch = blk.chunks[c];
        if (cm.type.id == TypeId::Text && cm.encoding == Encoding::Plain) {
          CHECK_EQ(ch.min_str, mn.s);
          CHECK_EQ(ch.max_str, mx.s);
        } else if (cm.type.id == TypeId::Text) {
          CHECK_EQ(cm.dict->values[static_cast<size_t>(ch.min)], mn.s);
          CHECK_EQ(cm.dict->values[static_cast<size_t>(ch.max)], mx.s);
        } else {
          CHECK_EQ(static_cast<int128_t>(ch.min), mn.i);
          CHECK_EQ(static_cast<int128_t>(ch.max), mx.i);
        }
      }
      for (uint32_t r = 0; r < blk.rows; ++r) {
        std::vector<Value> row;
        for (size_t c = 0; c < m.columns.size(); ++c) row.push_back(stored_value(*t, b, c, r));
        actual.push_back(std::move(row));
      }
    }
    if (!w.sort_by.empty() && rows > 1) {
      const size_t sc = static_cast<size_t>(m.find_column(w.sort_by));
      for (size_t r = 1; r < actual.size(); ++r) CHECK(actual[r - 1][sc].compare(actual[r][sc]) <= 0);
    }
    auto less = [](const std::vector<Value>& a, const std::vector<Value>& b) {
      for (size_t i = 0; i < a.size(); ++i) {
        const int c = a[i].compare(b[i]);
        if (c != 0) return c < 0;
      }
      return false;
    };
    std::sort(expected.begin(), expected.end(), less);
    std::sort(actual.begin(), actual.end(), less);
    CHECK(expected == actual);

    // Dictionaries are sorted and only used for low-cardinality columns.
    for (const ColumnMeta& cm : m.columns) {
      if (cm.encoding != Encoding::Dict) continue;
      CHECK(w.dictionary);
      CHECK(std::is_sorted(cm.dict->values.begin(), cm.dict->values.end()));
      CHECK(cm.dict->values.size() <= w.dict_max_values);
    }
  }
}

TEST(dictionary_bounds) {
  Dictionary d;
  d.values = {"AIR", "MAIL", "SHIP"};
  uint32_t code = 0;
  CHECK(d.find("MAIL", &code));
  CHECK_EQ(code, 1u);
  CHECK(!d.find("RAIL", &code));
  CHECK_EQ(d.lower_bound("B"), 1u);
  CHECK_EQ(d.upper_bound("MAIL"), 2u);
  CHECK_EQ(d.lower_bound("ZZZ"), 3u);
}

TEST(storage_rejects_corrupt_files) {
  const std::string dir = tst::temp_dir();
  std::mt19937_64 rng(tst::seed());
  const tst::RandomTable rt = tst::random_table(rng, 100);
  const std::string path = dir + "/t.grpl";
  write_table(path, rt.schema, rt.columns, WriteOptions{});
  CHECK(Table::open(path) != nullptr);
  std::filesystem::resize_file(path, std::filesystem::file_size(path) - 3);
  CHECK_THROWS(Table::open(path));
  std::ofstream(dir + "/junk.grpl") << "not a table at all, just some text";
  CHECK_THROWS(Table::open(dir + "/junk.grpl"));
  CHECK_THROWS(Table::open(dir + "/missing.grpl"));
}

TEST(page_cache_eviction_runs) {
  const std::string dir = tst::temp_dir();
  std::mt19937_64 rng(tst::seed());
  const tst::RandomTable rt = tst::random_table(rng, 5000);
  const std::string path = dir + "/t.grpl";
  write_table(path, rt.schema, rt.columns, WriteOptions{});
  const double before = resident_fraction(path);
  evict_from_page_cache(path);
  const double after = resident_fraction(path);
  CHECK(before >= 0 && before <= 1);
  CHECK(after >= 0 && after <= 1);
}

// ---------------------------------------------------------------------------
// Thread pool

TEST(thread_pool_runs_every_worker_once) {
  ThreadPool pool(8);
  for (int round = 0; round < 200; ++round) {
    const int n = 1 + round % 8;
    std::vector<std::atomic<int>> hits(8);
    pool.run(n, [&](int id) { hits[static_cast<size_t>(id)].fetch_add(1); });
    for (int i = 0; i < 8; ++i) CHECK_EQ(hits[static_cast<size_t>(i)].load(), i < n ? 1 : 0);
  }
  CHECK_THROWS(pool.run(9, [](int) {}));
}

TEST(thread_pool_propagates_exceptions) {
  ThreadPool pool(4);
  CHECK_THROWS(pool.run(4, [](int id) {
    if (id == 2) throw Error("boom");
  }));
  std::atomic<int> after{0};
  pool.run(4, [&](int) { after.fetch_add(1); });  // still usable
  CHECK_EQ(after.load(), 4);
  ThreadPool single(1);
  int calls = 0;
  single.run(1, [&](int) { ++calls; });
  CHECK_EQ(calls, 1);
}
