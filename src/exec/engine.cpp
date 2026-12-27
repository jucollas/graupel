#include "exec/engine.h"

#include <atomic>
#include <functional>

#include "common/util.h"
#include "exec/pruning.h"

namespace graupel {

namespace {

using OpFactory = std::function<std::unique_ptr<Operator>(int thread_id, Operator* next)>;

// A pipeline under construction (source and streaming operators, no sink yet).
struct Stream {
  std::shared_ptr<Table> table;
  std::vector<int> scan_columns;
  InputSchema scan_schema;
  const BoundExpr* prune = nullptr;  // filter directly above the scan
  std::vector<OpFactory> ops;
  InputSchema schema;  // output of the last operator
  std::string description;
};

struct PipelineSpec {
  Stream stream;
  SinkGlobal* sink = nullptr;
};

struct PhysicalPlan {
  std::vector<PipelineSpec> pipelines;  // in execution order
  std::vector<BoundExprPtr> exprs;      // owns every bound expression
  std::vector<std::unique_ptr<SinkGlobal>> sinks;
  AggregateGlobal* aggregate = nullptr;
  CollectGlobal* collect = nullptr;
};

class Planner {
 public:
  Planner(Catalog& catalog, uint32_t batch_size, PhysicalPlan& plan)
      : catalog_(catalog), batch_(batch_size), plan_(plan) {}

  void build(const Query& q) {
    const PlanNode& root = q.plan.node();
    if (root.kind == PlanKind::Aggregate) {
      Stream s = compile(*root.children[0]);
      std::vector<int> key_cols;
      std::vector<GroupKeyInfo> keys;
      for (const std::string& k : root.group_by) {
        const int idx = find_column(s.schema, k);
        if (idx < 0) throw Error("GROUP BY: unknown column '" + k + "'");
        const ColumnInfo& c = s.schema[static_cast<size_t>(idx)];
        key_cols.push_back(idx);
        keys.push_back({c.name, c.type, c.phys, c.dict});
      }
      std::vector<BoundAggregate> aggs;
      for (const AggregateSpec& a : root.aggregates) aggs.push_back(bind_aggregate(a, s.schema));
      auto sink = std::make_unique<AggregateGlobal>(std::move(key_cols), std::move(keys), std::move(aggs), batch_);
      plan_.aggregate = sink.get();
      s.description += " -> Aggregate";
      finish(std::move(s), std::move(sink));
    } else {
      Stream s = compile(root);
      auto sink = std::make_unique<CollectGlobal>(s.schema);
      plan_.collect = sink.get();
      s.description += " -> Collect";
      finish(std::move(s), std::move(sink));
    }
  }

 private:
  void finish(Stream s, std::unique_ptr<SinkGlobal> sink) {
    plan_.pipelines.push_back({std::move(s), sink.get()});
    plan_.sinks.push_back(std::move(sink));
  }

  const BoundExpr* own(BoundExprPtr e) {
    plan_.exprs.push_back(std::move(e));
    return plan_.exprs.back().get();
  }

  Stream compile(const PlanNode& n) {
    switch (n.kind) {
      case PlanKind::Scan: {
        Stream s;
        s.table = catalog_.table(n.table);
        const TableMeta& meta = s.table->meta();
        for (const std::string& name : n.columns) {
          const int idx = meta.find_column(name);
          if (idx < 0) throw Error("table '" + n.table + "' has no column '" + name + "'");
          const ColumnMeta& cm = meta.columns[static_cast<size_t>(idx)];
          s.scan_columns.push_back(idx);
          s.schema.push_back({cm.name, cm.type, physical_type(cm.type, cm.encoding), cm.dict.get()});
        }
        s.scan_schema = s.schema;
        s.description = "Scan " + n.table;
        return s;
      }
      case PlanKind::Filter: {
        Stream s = compile(*n.children[0]);
        const BoundExpr* pred = own(bind_predicate(*n.predicate, s.schema));
        if (s.ops.empty() && s.prune == nullptr) s.prune = pred;
        const uint32_t batch = batch_;
        s.ops.push_back([pred, batch](int, Operator* next) { return std::make_unique<FilterOp>(*pred, batch, next); });
        s.description += " -> Filter " + pred->to_string(&s.schema);
        return s;
      }
      case PlanKind::Project: {
        Stream s = compile(*n.children[0]);
        std::vector<const BoundExpr*> exprs;
        InputSchema out;
        for (const NamedExpr& ne : n.projections) {
          const BoundExpr* e = own(bind_value(*ne.expr, s.schema));
          exprs.push_back(e);
          out.push_back({ne.name, e->type, e->phys, e->dict});
        }
        const uint32_t batch = batch_;
        s.ops.push_back([exprs, batch](int, Operator* next) { return std::make_unique<ProjectOp>(exprs, batch, next); });
        s.schema = std::move(out);
        s.description += " -> Project";
        return s;
      }
      case PlanKind::Join: {
        // Build side first: it becomes a complete pipeline that must run
        // before the probe pipeline.
        Stream b = compile(*n.children[1]);
        const int build_key = find_column(b.schema, n.build_key);
        if (build_key < 0) throw Error("join: unknown build key '" + n.build_key + "'");
        if (b.schema[static_cast<size_t>(build_key)].type.id != TypeId::Int64) {
          throw Error("join: keys must be INT64 ('" + n.build_key + "')");
        }
        std::vector<int> payload_cols;
        InputSchema payload_schema;
        for (const std::string& p : n.payload) {
          const int idx = find_column(b.schema, p);
          if (idx < 0) throw Error("join: unknown payload column '" + p + "'");
          payload_cols.push_back(idx);
          payload_schema.push_back(b.schema[static_cast<size_t>(idx)]);
        }
        auto join = std::make_unique<HashJoinGlobal>(n.join_type, build_key, std::move(payload_cols), payload_schema);
        HashJoinGlobal* g = join.get();
        b.description += n.join_type == JoinType::Inner ? " -> HashBuild" : " -> HashBuild(semi)";
        finish(std::move(b), std::move(join));

        Stream s = compile(*n.children[0]);
        const int probe_key = find_column(s.schema, n.probe_key);
        if (probe_key < 0) throw Error("join: unknown probe key '" + n.probe_key + "'");
        if (s.schema[static_cast<size_t>(probe_key)].type.id != TypeId::Int64) {
          throw Error("join: keys must be INT64 ('" + n.probe_key + "')");
        }
        const uint32_t batch = batch_;
        s.ops.push_back([g, probe_key, batch](int, Operator* next) { return g->make_probe(probe_key, batch, next); });
        for (const ColumnInfo& c : g->payload_schema()) s.schema.push_back(c);
        s.description += std::string(n.join_type == JoinType::Inner ? " -> HashProbe " : " -> SemiProbe ") +
                         n.probe_key + "=" + n.build_key;
        return s;
      }
      case PlanKind::Aggregate: throw Error("an aggregation must be the root of the plan");
    }
    throw Error("internal: unknown plan node");
  }

  Catalog& catalog_;
  uint32_t batch_;
  PhysicalPlan& plan_;
};

void run_pipeline(PipelineSpec& p, const ExecOptions& opts, ThreadPool& pool, PipelineStats& st) {
  const Stream& s = p.stream;
  const TableMeta& meta = s.table->meta();
  st.description = s.description;

  // 1. Pruning and 2. morsel generation.
  std::vector<Morsel> morsels;
  std::vector<uint32_t> kept;              // surviving blocks, in scan order
  std::vector<uint32_t> morsel_block_pos;  // morsel -> position of its block in `kept`
  const uint32_t morsel_rows = opts.morsel_rows == 0 ? 1 : opts.morsel_rows;
  for (uint32_t b = 0; b < meta.blocks.size(); ++b) {
    ++st.blocks_total;
    const BlockMeta& block = meta.blocks[b];
    if (opts.pruning && s.prune != nullptr && !block_may_match(*s.prune, block, s.scan_columns)) {
      ++st.blocks_pruned;
      continue;
    }
    st.rows_scanned += block.rows;
    for (uint32_t begin = 0; begin < block.rows; begin += morsel_rows) {
      morsels.push_back({b, begin, std::min(block.rows, begin + morsel_rows)});
      morsel_block_pos.push_back(static_cast<uint32_t>(kept.size()));
    }
    kept.push_back(b);
  }
  st.morsels = morsels.size();

  // Read-ahead for cold data: keep the chunks of the next blocks (about 2M
  // rows, at least 4 blocks) in flight. Without it, page faults on the mapped
  // file trigger the kernel's read-around, which also reads the columns the
  // query does not need. The kernel's own read-ahead stays on as a safety net
  // (with MADV_RANDOM, pages the hint missed became synchronous 4 KB reads and
  // cold Q1 got slower, although it read only the bytes it needs).
  size_t lookahead = 0;
  if (opts.prefetch && !kept.empty()) {
    const uint64_t avg_rows = std::max<uint64_t>(1, st.rows_scanned / kept.size());
    lookahead = std::max<size_t>(4, static_cast<size_t>((2u << 20) / avg_rows));
    for (size_t i = 0; i < std::min(lookahead, kept.size()); ++i) s.table->prefetch(kept[i], s.scan_columns);
  }

  // 3. Parallel phase.
  const int threads = opts.threads;
  std::vector<std::unique_ptr<Operator>> locals(static_cast<size_t>(threads));
  st.morsels_per_thread.assign(static_cast<size_t>(threads), 0);
  st.busy_ms_per_thread.assign(static_cast<size_t>(threads), 0);
  std::atomic<size_t> next_morsel{0};
  const double t0 = now_ms();
  pool.run(threads, [&](int tid) {
    const double start = now_ms();
    std::unique_ptr<Operator> sink = p.sink->make_local(tid);
    std::vector<std::unique_ptr<Operator>> chain(s.ops.size());
    Operator* head = sink.get();
    for (size_t i = s.ops.size(); i-- > 0;) {
      chain[i] = s.ops[i](tid, head);
      head = chain[i].get();
    }
    ScanState scan(*s.table, s.scan_columns, s.scan_schema, opts.batch_size);
    uint64_t taken = 0;
    for (size_t m; (m = next_morsel.fetch_add(1, std::memory_order_relaxed)) < morsels.size();) {
      if (lookahead != 0 && morsels[m].begin == 0) {
        const size_t ahead = morsel_block_pos[m] + lookahead;  // first morsel of a block: prefetch one more
        if (ahead < kept.size()) s.table->prefetch(kept[ahead], s.scan_columns);
      }
      scan.run(morsels[m], *head);
      ++taken;
    }
    head->finish();
    st.morsels_per_thread[static_cast<size_t>(tid)] = taken;
    st.busy_ms_per_thread[static_cast<size_t>(tid)] = now_ms() - start;
    locals[static_cast<size_t>(tid)] = std::move(sink);
  });
  st.run_ms = now_ms() - t0;

  // 4. Combine thread-local states.
  const double t1 = now_ms();
  p.sink->combine(locals, pool, threads);
  st.combine_ms = now_ms() - t1;
}

}  // namespace

Engine::Engine(Catalog& catalog, ExecOptions options)
    : catalog_(catalog), options_(options), pool_(options.threads < 1 ? 1 : options.threads) {
  if (options_.threads < 1) options_.threads = 1;
  if (options_.batch_size == 0) throw Error("batch size must be positive");
}

ResultTable Engine::execute(const Query& query, QueryStats* stats) {
  const double t0 = now_ms();
  PhysicalPlan plan;
  Planner(catalog_, options_.batch_size, plan).build(query);
  const double t1 = now_ms();

  std::vector<PipelineStats> pstats(plan.pipelines.size());
  for (size_t i = 0; i < plan.pipelines.size(); ++i) run_pipeline(plan.pipelines[i], options_, pool_, pstats[i]);

  const double t2 = now_ms();
  ResultTable result = plan.aggregate != nullptr ? plan.aggregate->result() : plan.collect->result();
  if (!query.order_by.empty()) result.sort_by(query.order_by);
  result.limit(query.limit);
  if (!query.output.empty()) result.select(query.output);
  const double t3 = now_ms();

  if (stats != nullptr) {
    stats->pipelines = std::move(pstats);
    stats->plan_ms = t1 - t0;
    stats->finalize_ms = t3 - t2;
    stats->total_ms = t3 - t0;
  }
  return result;
}

std::string Engine::explain(const Query& query) {
  PhysicalPlan plan;
  Planner(catalog_, options_.batch_size, plan).build(query);
  std::string out = "Logical plan:\n" + query.plan.to_string() + "Pipelines (in execution order):\n";
  for (size_t i = 0; i < plan.pipelines.size(); ++i) {
    out += "  " + std::to_string(i + 1) + ". " + plan.pipelines[i].stream.description + "\n";
  }
  if (!query.order_by.empty() || query.limit >= 0) {
    out += "Finalize: ORDER BY";
    for (const SortKey& k : query.order_by) out += " " + k.column + (k.descending ? " DESC" : "");
    if (query.limit >= 0) out += " LIMIT " + std::to_string(query.limit);
    out += "\n";
  }
  return out;
}

}  // namespace graupel
