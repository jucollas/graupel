// load, info, query and membw subcommands.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <iostream>

#include "common/perf.h"
#include "common/thread_pool.h"
#include "common/util.h"
#include "exec/engine.h"
#include "row/row_engine.h"
#include "storage/csv.h"
#include "storage/table.h"
#include "tools/commands.h"
#include "tpch/tpch.h"

namespace graupel {

namespace {

const char* encoding_name(const ColumnMeta& c) {
  if (c.type.id != TypeId::Text) return "plain";
  return c.encoding == Encoding::Dict ? "dict" : "plain";
}

std::string zone_value(const ColumnMeta& c, const ChunkMeta& ch, bool max) {
  switch (c.type.id) {
    case TypeId::Int64: return std::to_string(max ? ch.max : ch.min);
    case TypeId::Decimal: return format_decimal(max ? ch.max : ch.min, c.type.scale);
    case TypeId::Date: return format_date(static_cast<int32_t>(max ? ch.max : ch.min));
    case TypeId::Text:
      if (c.encoding == Encoding::Dict) return c.dict->values[static_cast<size_t>(max ? ch.max : ch.min)];
      return max ? ch.max_str : ch.min_str;
    case TypeId::Double: break;
  }
  return "?";
}

}  // namespace

int cmd_load(const Args& a) {
  const std::string spec = a.require("schema");
  const Schema schema = spec.starts_with("tpch:") ? tpch_schema(spec.substr(5)) : parse_schema(spec);
  CsvOptions csv;
  const std::string delim = a.get("delimiter", "|");
  if (delim.size() != 1) throw Error("--delimiter must be a single character");
  csv.delimiter = delim[0];
  csv.header = a.flag("header");
  Schema out_schema;
  const std::vector<std::string> keep = a.get_list("columns");
  if (keep.empty()) {
    out_schema = schema;
  } else {
    for (const std::string& name : keep) {
      const auto it = std::find_if(schema.begin(), schema.end(), [&](const ColumnSpec& c) { return c.name == name; });
      if (it == schema.end()) throw Error("--columns: unknown column '" + name + "'");
      csv.keep.push_back(static_cast<int>(it - schema.begin()));
      out_schema.push_back(*it);
    }
  }
  WriteOptions w;
  w.block_rows = static_cast<uint32_t>(a.get_int("block-rows", 65536));
  w.dictionary = !a.flag("no-dict");
  w.dict_max_values = static_cast<uint32_t>(a.get_int("dict-max", 65536));
  w.sort_by = a.get("sort-by");

  const std::string in = a.require("csv");
  const std::string out = a.require("out");
  const double t0 = now_ms();
  const auto cols = read_csv(in, schema, csv);
  const double t1 = now_ms();
  write_table(out, out_schema, cols, w);
  const double t2 = now_ms();
  const auto t = Table::open(out);
  std::printf("%s: %llu rows, %zu blocks of %u rows, %.1f MiB (parse %.0f ms, write %.0f ms)\n", out.c_str(),
              static_cast<unsigned long long>(t->meta().rows), t->meta().blocks.size(), t->meta().block_rows,
              static_cast<double>(t->file_size()) / (1024.0 * 1024.0), t1 - t0, t2 - t1);
  return 0;
}

int cmd_info(const Args& a) {
  const auto t = Table::open(a.require("table"));
  const TableMeta& m = t->meta();
  std::printf("rows: %llu\nblocks: %zu (block_rows %u)\nsorted_by: %s\nfile size: %.1f MiB\n",
              static_cast<unsigned long long>(m.rows), m.blocks.size(), m.block_rows,
              m.sorted_by.empty() ? "(load order)" : m.sorted_by.c_str(),
              static_cast<double>(t->file_size()) / (1024.0 * 1024.0));
  std::printf("%-18s %-14s %-6s %10s %12s\n", "column", "type", "enc", "dict size", "MiB");
  for (size_t c = 0; c < m.columns.size(); ++c) {
    const ColumnMeta& cm = m.columns[c];
    uint64_t bytes = 0;
    for (const BlockMeta& b : m.blocks) bytes += b.chunks[c].size;
    std::printf("%-18s %-14s %-6s %10s %12.2f\n", cm.name.c_str(), cm.type.to_string().c_str(), encoding_name(cm),
                cm.dict ? std::to_string(cm.dict->values.size()).c_str() : "-",
                static_cast<double>(bytes) / (1024.0 * 1024.0));
  }
  if (a.has("column")) {
    const std::string name = a.require("column");
    const int c = m.find_column(name);
    if (c < 0) throw Error("unknown column '" + name + "'");
    const ColumnMeta& cm = m.columns[static_cast<size_t>(c)];
    std::printf("\nzone maps of %s:\n%6s %10s  %-22s %-22s\n", name.c_str(), "block", "rows", "min", "max");
    for (size_t b = 0; b < m.blocks.size(); ++b) {
      const ChunkMeta& ch = m.blocks[b].chunks[static_cast<size_t>(c)];
      std::printf("%6zu %10u  %-22s %-22s\n", b, m.blocks[b].rows, zone_value(cm, ch, false).c_str(),
                  zone_value(cm, ch, true).c_str());
    }
  }
  return 0;
}

int cmd_query(const Args& a) {
  Catalog catalog(a.require("data"));
  const std::string q = a.require("query");
  const std::string engine = a.get("engine", "vector");
  ExecOptions o;
  o.threads = static_cast<int>(a.get_int("threads", 1));
  o.batch_size = static_cast<uint32_t>(a.get_int("batch", kDefaultBatchSize));
  o.morsel_rows = static_cast<uint32_t>(a.get_int("morsel", 16384));
  o.pruning = !a.flag("no-prune");
  o.prefetch = !a.flag("no-prefetch");
  if (a.flag("explain")) {
    std::cout << Engine(catalog, o).explain(tpch_query(q));
    return 0;
  }
  ResultTable result;
  QueryStats stats;
  const double t0 = now_ms();
  if (engine == "vector") {
    result = Engine(catalog, o).execute(tpch_query(q), &stats);
  } else if (engine == "row") {
    result = RowEngine(catalog, o.pruning).execute(tpch_query(q));
  } else if (engine == "handcoded") {
    result = run_handcoded(q, catalog, o.pruning);
  } else {
    throw Error("unknown engine '" + engine + "' (vector, row, handcoded)");
  }
  const double t1 = now_ms();
  std::cout << result.to_text();
  if (a.flag("stats")) {
    std::fprintf(stderr, "total: %.2f ms (engine %s, %d threads)\n", t1 - t0, engine.c_str(), o.threads);
    for (const PipelineStats& p : stats.pipelines) {
      std::fprintf(stderr, "  %s\n    blocks %llu (pruned %llu), rows scanned %llu, morsels %llu, run %.2f ms, combine %.2f ms\n",
                   p.description.c_str(), static_cast<unsigned long long>(p.blocks_total),
                   static_cast<unsigned long long>(p.blocks_pruned), static_cast<unsigned long long>(p.rows_scanned),
                   static_cast<unsigned long long>(p.morsels), p.run_ms, p.combine_ms);
    }
  }
  return 0;
}

int cmd_membw(const Args& a) {
  const size_t mb = static_cast<size_t>(a.get_int("mb", 1024));
  const auto threads = a.get_int_list("threads", {1, 2, 4, 8});
  const int reps = static_cast<int>(a.get_int("reps", 5));
  const size_t n = mb * 1024 * 1024 / sizeof(uint64_t);
  std::vector<uint64_t> data(n);
  for (size_t i = 0; i < n; ++i) data[i] = i;
  uint64_t checksum = 0;
  std::string json;
  const SystemInfo sys = system_info();
  for (const int64_t t64 : threads) {
    const int t = static_cast<int>(t64);
    ThreadPool pool(t);
    std::vector<uint64_t> sums(static_cast<size_t>(t) * 8, 0);  // one cache line per thread
    std::vector<double> gbps;
    // Work is handed out in 1 MiB chunks from a shared counter, as the engine hands out
    // morsels, so a thread slowed down by another process does not hold up the others.
    constexpr size_t kChunk = (size_t{1} << 20) / sizeof(uint64_t);
    for (int rep = 0; rep < reps + 1; ++rep) {
      std::atomic<size_t> next{0};
      const double t0 = now_ms();
      pool.run(t, [&](int tid) {
        uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        for (size_t begin = next.fetch_add(kChunk, std::memory_order_relaxed); begin < n;
             begin = next.fetch_add(kChunk, std::memory_order_relaxed)) {
          const size_t end = std::min(n, begin + kChunk);
          size_t i = begin;
          for (; i + 4 <= end; i += 4) {
            s0 += data[i];
            s1 += data[i + 1];
            s2 += data[i + 2];
            s3 += data[i + 3];
          }
          for (; i < end; ++i) s0 += data[i];
        }
        sums[static_cast<size_t>(tid) * 8] += s0 + s1 + s2 + s3;
      });
      const double ms = now_ms() - t0;
      if (rep > 0) gbps.push_back(static_cast<double>(n * sizeof(uint64_t)) / (ms * 1e6));  // first run is warm-up
    }
    for (uint64_t s : sums) checksum += s;
    std::sort(gbps.begin(), gbps.end());
    const double median = gbps[gbps.size() / 2];
    std::printf("threads %2d: read bandwidth median %.2f GB/s (min %.2f, max %.2f)\n", t, median, gbps.front(), gbps.back());
    json += "{\"benchmark\":\"membw\",\"threads\":" + std::to_string(t) + ",\"mb\":" + std::to_string(mb) +
            ",\"median_gbps\":" + format_double(median) + ",\"min_gbps\":" + format_double(gbps.front()) +
            ",\"max_gbps\":" + format_double(gbps.back()) + ",\"cpu\":\"" + sys.cpu_model + "\"}\n";
  }
  std::printf("(checksum %llu)\n", static_cast<unsigned long long>(checksum));
  if (a.has("json")) {
    std::ofstream f(a.require("json"), std::ios::app);
    f << json;
  }
  return 0;
}

}  // namespace graupel
