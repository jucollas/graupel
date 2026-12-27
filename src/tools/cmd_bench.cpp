// bench subcommand: repeated, verified timings with optional hardware counters.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>

#include "common/perf.h"
#include "common/util.h"
#include "exec/engine.h"
#include "row/row_engine.h"
#include "tools/commands.h"
#include "tpch/tpch.h"

namespace graupel {

namespace {

double percentile(std::vector<double> v, double p) {
  std::sort(v.begin(), v.end());
  if (v.empty()) return 0;
  const double pos = p * static_cast<double>(v.size() - 1);
  const size_t lo = static_cast<size_t>(pos);
  const size_t hi = std::min(lo + 1, v.size() - 1);
  const double frac = pos - static_cast<double>(lo);
  return v[lo] * (1 - frac) + v[hi] * frac;
}

std::string json_str(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out + "\"";
}

template <class T>
std::string json_list(const std::vector<T>& v) {
  std::string out = "[";
  for (size_t i = 0; i < v.size(); ++i) {
    if (i > 0) out += ",";
    if constexpr (std::is_floating_point_v<T>) {
      out += format_double(v[i]);
    } else {
      out += std::to_string(v[i]);
    }
  }
  return out + "]";
}

struct Runner {
  std::string engine;
  std::string query;
  Catalog& catalog;
  ExecOptions opts;
  std::unique_ptr<Engine> vector_engine;

  ResultTable run(QueryStats* stats) {
    if (engine == "vector") return vector_engine->execute(tpch_query(query), stats);
    if (engine == "row") return RowEngine(catalog, opts.pruning).execute(tpch_query(query));
    if (engine == "handcoded") return run_handcoded(query, catalog, opts.pruning);
    throw Error("unknown engine '" + engine + "' (vector, row, handcoded)");
  }
};

// Bytes this process has caused to be read from storage (/proc/self/io), or
// -1 if unavailable. Includes read-ahead and page-fault reads of mapped files.
int64_t storage_read_bytes() {
  std::ifstream f("/proc/self/io");
  std::string key;
  int64_t value = 0;
  while (f >> key >> value) {
    if (key == "read_bytes:") return value;
  }
  return -1;
}

// Total time the threads of this process have spent runnable but waiting for a
// CPU (run_delay in /proc/self/task/*/schedstat), in ms, or -1 if unavailable.
// It grows when other processes occupy the CPUs the benchmark wants to use.
double cpu_wait_ms() {
  double total = 0;
  bool any = false;
  std::error_code ec;
  for (const auto& task : std::filesystem::directory_iterator("/proc/self/task", ec)) {
    std::ifstream f(task.path() / "schedstat");
    uint64_t on_cpu_ns = 0, waited_ns = 0;
    if (f >> on_cpu_ns >> waited_ns) {
      total += static_cast<double>(waited_ns) / 1e6;
      any = true;
    }
  }
  return any ? total : -1;
}

}  // namespace

int cmd_bench(const Args& a) {
  const std::string data = a.require("data");
  const std::string query = a.require("query");
  const std::string engine = a.get("engine", "vector");
  const auto thread_list = a.get_int_list("threads", {1});
  const int reps = static_cast<int>(a.get_int("reps", 10));
  const int warmup = static_cast<int>(a.get_int("warmup", 2));
  const bool cold = a.flag("cold");
  const bool counters = a.flag("counters");
  const std::string label = a.get("label");
  const SystemInfo sys = system_info();
  Catalog catalog(data);

  for (const int64_t t64 : thread_list) {
    ExecOptions o;
    o.threads = static_cast<int>(t64);
    o.batch_size = static_cast<uint32_t>(a.get_int("batch", kDefaultBatchSize));
    o.morsel_rows = static_cast<uint32_t>(a.get_int("morsel", 16384));
    o.pruning = !a.flag("no-prune");
    o.prefetch = !a.flag("no-prefetch");
    if (engine != "vector" && o.threads != 1) throw Error("the " + engine + " engine is single-threaded; use --threads 1");
    Runner runner{engine, query, catalog, o, nullptr};
    if (engine == "vector") runner.vector_engine = std::make_unique<Engine>(catalog, o);

    // Hardware counters: one set per worker thread (worker 0 is this thread).
    std::vector<std::unique_ptr<PerfCounters>> ctrs(static_cast<size_t>(o.threads));
    std::string counter_error;
    if (counters) {
      auto open_one = [&](int tid) {
        auto pc = std::make_unique<PerfCounters>();
        std::string err;
        if (!pc->open(&err)) counter_error = err;
        ctrs[static_cast<size_t>(tid)] = std::move(pc);
      };
      if (runner.vector_engine) {
        runner.vector_engine->pool().run(o.threads, open_one);
      } else {
        open_one(0);
      }
      if (!counter_error.empty()) std::fprintf(stderr, "warning: %s; counters disabled\n", counter_error.c_str());
    }
    auto read_counters = [&]() {
      CounterSample s;
      for (const auto& c : ctrs) {
        if (c && c->is_open()) s += c->read();
      }
      return s;
    };

    ResultTable reference = runner.run(nullptr);
    for (int i = 1; i < warmup; ++i) runner.run(nullptr);
    const std::vector<std::string> paths = catalog.open_paths();

    std::vector<double> times, run_ms, combine_ms, resident, read_mb, wait_ms;
    QueryStats last;
    CounterSample total_counters;
    for (int rep = 0; rep < reps; ++rep) {
      if (cold) {
        catalog.close_all();
        double res = 0;
        for (const std::string& p : paths) {
          evict_from_page_cache(p);
          res += resident_fraction(p);
        }
        resident.push_back(paths.empty() ? 0 : res / static_cast<double>(paths.size()));
      }
      QueryStats st;
      const int64_t io0 = storage_read_bytes();
      const double w0 = cpu_wait_ms();
      const CounterSample c0 = read_counters();
      const double t0 = now_ms();
      ResultTable r = runner.run(&st);
      const double t1 = now_ms();
      total_counters += read_counters() - c0;
      const double w1 = cpu_wait_ms();
      const int64_t io1 = storage_read_bytes();
      if (io0 >= 0 && io1 >= 0) read_mb.push_back(static_cast<double>(io1 - io0) / 1e6);
      if (w0 >= 0 && w1 >= 0) wait_ms.push_back(w1 - w0);
      std::string why;
      if (!results_equal(reference, r, 1e-9, &why)) throw Error("result changed between repetitions: " + why);
      times.push_back(t1 - t0);
      double run = 0, comb = 0;
      for (const PipelineStats& p : st.pipelines) {
        run += p.run_ms;
        comb += p.combine_ms;
      }
      run_ms.push_back(run);
      combine_ms.push_back(comb);
      last = std::move(st);
    }

    uint64_t blocks = 0, pruned = 0, rows = 0;
    std::vector<uint64_t> morsels_per_thread;
    std::vector<double> busy;
    for (const PipelineStats& p : last.pipelines) {
      blocks += p.blocks_total;
      pruned += p.blocks_pruned;
      rows += p.rows_scanned;
    }
    if (!last.pipelines.empty()) {
      morsels_per_thread = last.pipelines.back().morsels_per_thread;
      busy = last.pipelines.back().busy_ms_per_thread;
    }
    const double median = percentile(times, 0.5);
    std::printf("%-4s %-9s threads %2d batch %5u: median %8.2f ms  [p25 %8.2f, p75 %8.2f, min %8.2f, max %8.2f]",
                query.c_str(), engine.c_str(), o.threads, o.batch_size, median, percentile(times, 0.25),
                percentile(times, 0.75), *std::min_element(times.begin(), times.end()),
                *std::max_element(times.begin(), times.end()));
    if (engine == "vector") std::printf("  blocks %llu/%llu scanned", static_cast<unsigned long long>(blocks - pruned), static_cast<unsigned long long>(blocks));
    if (cold && !read_mb.empty()) std::printf("  read from storage %.0f MB", percentile(read_mb, 0.5));
    std::printf("\n");

    if (a.has("json")) {
      const auto d = [](double v) { return format_double(v); };
      std::string j = "{";
      j += "\"benchmark\":\"query\",\"query\":" + json_str(query) + ",\"engine\":" + json_str(engine);
      j += ",\"label\":" + json_str(label) + ",\"data\":" + json_str(data);
      j += ",\"threads\":" + std::to_string(o.threads) + ",\"batch\":" + std::to_string(o.batch_size);
      j += ",\"morsel\":" + std::to_string(o.morsel_rows) + ",\"pruning\":" + (o.pruning ? "true" : "false");
      j += std::string(",\"cold\":") + (cold ? "true" : "false");
      j += ",\"reps_ms\":" + json_list(times);
      j += ",\"median_ms\":" + d(median) + ",\"p25_ms\":" + d(percentile(times, 0.25)) +
           ",\"p75_ms\":" + d(percentile(times, 0.75));
      j += ",\"min_ms\":" + d(*std::min_element(times.begin(), times.end())) +
           ",\"max_ms\":" + d(*std::max_element(times.begin(), times.end()));
      j += ",\"run_ms_median\":" + d(percentile(run_ms, 0.5)) + ",\"combine_ms_median\":" + d(percentile(combine_ms, 0.5));
      j += ",\"blocks_total\":" + std::to_string(blocks) + ",\"blocks_pruned\":" + std::to_string(pruned);
      j += ",\"rows_scanned\":" + std::to_string(rows);
      j += ",\"morsels_per_thread\":" + json_list(morsels_per_thread) + ",\"busy_ms_per_thread\":" + json_list(busy);
      if (cold) j += ",\"resident_fraction_before\":" + json_list(resident);
      j += std::string(",\"prefetch\":") + (o.prefetch ? "true" : "false");
      if (!read_mb.empty()) j += ",\"storage_read_mb\":" + json_list(read_mb);
      if (!wait_ms.empty()) j += ",\"cpu_wait_ms\":" + json_list(wait_ms);
      if (counters && counter_error.empty()) {
        const double r = static_cast<double>(reps);
        j += ",\"counters_per_rep\":{\"cycles\":" + d(static_cast<double>(total_counters.cycles) / r) +
             ",\"instructions\":" + d(static_cast<double>(total_counters.instructions) / r) +
             ",\"branch_misses\":" + d(static_cast<double>(total_counters.branch_misses) / r) +
             ",\"l1d_misses\":" + d(static_cast<double>(total_counters.l1d_misses) / r) +
             ",\"llc_misses\":" + d(static_cast<double>(total_counters.llc_misses) / r) + "}";
      }
      j += ",\"system\":{\"cpu\":" + json_str(sys.cpu_model) + ",\"logical_cpus\":" + std::to_string(sys.logical_cpus) +
           ",\"mem_mb\":" + std::to_string(sys.mem_total_mb) + ",\"kernel\":" + json_str(sys.kernel) +
           ",\"compiler\":" + json_str(sys.compiler) + ",\"flags\":" + json_str(sys.flags) +
           ",\"build_type\":" + json_str(sys.build_type) + "}";
      j += "}\n";
      std::ofstream f(a.require("json"), std::ios::app);
      f << j;
    }
  }
  return 0;
}

}  // namespace graupel
