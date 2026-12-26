// Binder, vectorized evaluator and zone-map pruning.
#include <algorithm>
#include <filesystem>

#include "exec/engine.h"
#include "exec/evaluator.h"
#include "exec/pruning.h"
#include "reference.h"
#include "storage/table.h"
#include "testing.h"
#include "tools/query_generator.h"

using namespace graupel;

namespace {

InputSchema schema_of(const Table& t) {
  InputSchema s;
  for (const ColumnMeta& c : t.meta().columns) s.push_back({c.name, c.type, physical_type(c.type, c.encoding), c.dict.get()});
  return s;
}

std::vector<int> all_columns(const Table& t) {
  std::vector<int> cols(t.meta().columns.size());
  for (size_t i = 0; i < cols.size(); ++i) cols[i] = static_cast<int>(i);
  return cols;
}

// Captures the batches a scan produces.
struct BatchCollector final : Operator {
  std::function<void(Batch&)> fn;
  void push(Batch& b) override { fn(b); }
};

// The predicate part of a generated query.
ExprPtr filter_of(const Query& q) {
  const PlanNode* n = &q.plan.node();
  while (n->kind != PlanKind::Filter && !n->children.empty()) n = n->children[0].get();
  return n->kind == PlanKind::Filter ? n->predicate : nullptr;
}

std::vector<Value> row_of(const tst::RandomTable& rt, size_t r) {
  std::vector<Value> row;
  for (const ColumnData& c : rt.columns) row.push_back(c.value(r));
  return row;
}

}  // namespace

TEST(binder_rejects_type_errors) {
  InputSchema s = {{"i", Type::int64(), PhysType::I64, nullptr},
                   {"d", Type::date(), PhysType::I32, nullptr},
                   {"t", Type::text(), PhysType::Str, nullptr}};
  CHECK_THROWS(bind_predicate(*lt(col("i"), col("d")), s));
  CHECK_THROWS(bind_predicate(*eq(col("t"), lit(3)), s));
  CHECK_THROWS(bind_value(*add(col("t"), lit(1)), s));
  CHECK_THROWS(bind_value(*col("missing"), s));
  CHECK_THROWS(bind_value(*lt(col("i"), lit(1)), s));      // predicate as value
  CHECK_THROWS(bind_predicate(*add(col("i"), lit(1)), s));  // value as predicate
}

TEST(binder_rescales_and_folds) {
  InputSchema s = {{"q", Type::decimal(2), PhysType::I64, nullptr}};
  // q < 24 compares against 2400 at scale 2.
  const BoundExprPtr p = bind_predicate(*lt(col("q"), lit(24)), s);
  CHECK(p->kind == BoundKind::Compare);
  CHECK_EQ(p->args[1]->ival, 2400);
  // Constant on the left is moved to the right with the operator flipped.
  const BoundExprPtr f = bind_predicate(*gt(lit_decimal("1.5"), col("q")), s);
  CHECK(f->cmp == CmpOp::Lt);
  CHECK_EQ(f->args[1]->ival, 150);
  // Constant sub-expressions fold, AND flattens and drops TRUE.
  const BoundExprPtr a = bind_predicate(*and_({lt(lit(1), lit(2)), and_({gt(col("q"), lit(0)), lt(col("q"), lit(9))})}), s);
  CHECK(a->kind == BoundKind::And);
  CHECK_EQ(a->args.size(), size_t{2});
  CHECK(bind_predicate(*or_({lt(lit(1), lit(2)), gt(col("q"), lit(0))}), s)->kind == BoundKind::ConstBool);
  // 1 - q has scale 2, (1 - q) * q has scale 4.
  CHECK_EQ(bind_value(*mul(sub(lit(1), col("q")), col("q")), s)->type.scale, 4);
}

TEST(dictionary_comparisons_match_string_semantics) {
  // A one-column table with a sorted dictionary; compare every operator and
  // many constants (present, absent, before, after) against std::string.
  const std::string dir = tst::temp_dir();
  const Schema schema = parse_schema("s:text");
  std::vector<ColumnData> cols{ColumnData(Type::text())};
  const std::vector<std::string> words = {"AIR", "FOB", "MAIL", "RAIL", "REG AIR", "SHIP", "TRUCK"};
  for (int i = 0; i < 700; ++i) cols[0].append_text(words[static_cast<size_t>(i * 7 % 7 + i % 3) % words.size()]);
  write_table(dir + "/t.grpl", schema, cols, WriteOptions{});
  const auto t = Table::open(dir + "/t.grpl");
  CHECK(t->meta().columns[0].encoding == Encoding::Dict);
  const InputSchema is = schema_of(*t);
  const std::vector<std::string> constants = {"", "A", "AIR", "AIRX", "M", "MAIL", "REG", "REG AIR", "TRUCK", "Z"};
  const CmpOp ops[] = {CmpOp::Eq, CmpOp::Ne, CmpOp::Lt, CmpOp::Le, CmpOp::Gt, CmpOp::Ge};
  for (const std::string& c : constants) {
    for (const CmpOp op : ops) {
      for (const bool constant_left : {false, true}) {
        const ExprPtr e = constant_left ? compare(op, lit_text(c), col("s")) : compare(op, col("s"), lit_text(c));
        const BoundExprPtr p = bind_predicate(*e, is);
        ExprEvaluator ev(*p, 2048);
        ScanState scan(*t, {0}, is, 2048);
        BatchCollector sink;
        std::vector<uint32_t> out(2048);
        uint64_t got = 0;
        sink.fn = [&](Batch& b) { got += ev.select(b, b.sel, b.count, out.data()); };
        scan.run(Morsel{0, 0, t->meta().blocks[0].rows}, sink);
        uint64_t expected = 0;
        for (size_t r = 0; r < cols[0].size(); ++r) {
          const int cmp = std::string(cols[0].text(r)).compare(c);
          const int three = cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
          expected += apply_cmp(constant_left ? flip(op) : op, three) ? 1 : 0;
        }
        CHECK_MSG(got == expected, "dictionary predicate " + e->to_sql() + ": got " + std::to_string(got) +
                                       ", expected " + std::to_string(expected));
      }
    }
  }
}

TEST(vectorized_predicates_match_reference_per_row) {
  // Random predicates evaluated with selection vectors (dense and sparse
  // input, odd batch sizes) against the row-wise reference.
  std::mt19937_64 rng(tst::seed() + 1);
  const std::string dir = tst::temp_dir();
  for (int iter = 0; iter < tst::scaled(6); ++iter) {
    const tst::RandomTable rt = tst::random_table(rng, 1500);
    WriteOptions w;
    w.block_rows = 1500;
    w.dict_max_values = 50;
    const std::string path = dir + "/t" + std::to_string(iter) + ".grpl";
    write_table(path, rt.schema, rt.columns, w);
    const auto t = Table::open(path);
    const InputSchema is = schema_of(*t);
    GeneratorOptions g;
    g.filter_probability = 1.0;
    QueryGenerator gen(t, "t", tst::seed() + static_cast<uint64_t>(iter), g);
    for (int qi = 0; qi < tst::scaled(60); ++qi) {
      const ExprPtr pred = filter_of(gen.next());
      const BoundExprPtr p = bind_predicate(*pred, is);
      const uint32_t batch = std::uniform_int_distribution<uint32_t>(1, 700)(rng);
      ExprEvaluator ev(*p, batch);
      ScanState scan(*t, all_columns(*t), is, batch);
      std::vector<uint32_t> in(batch), out(batch);
      std::vector<bool> passed(1500, false);
      uint32_t base = 0;
      BatchCollector sink;
      sink.fn = [&](Batch& b) {
        // Use every other row as the input selection to exercise sparse input.
        uint32_t n = 0;
        for (uint32_t r = (base % 2 == 0 ? 0 : 1); r < b.size; r += 2) in[n++] = r;  // even global rows
        const uint32_t k = ev.select(b, in.data(), n, out.data());
        for (uint32_t j = 0; j < k; ++j) passed[base + out[j]] = true;
        base += b.size;
      };
      scan.run(Morsel{0, 0, 1500}, sink);
      for (uint32_t r = 0; r < 1500; ++r) {
        const std::vector<Value> row = row_of(rt, r);
        const bool expected = r % 2 == 0 && ref::eval_predicate(*pred, rt.schema, row);
        if (passed[r] != expected) {
          std::string values;
          for (size_t c = 0; c < row.size(); ++c) values += " " + rt.schema[c].name + "=" + row[c].to_string();
          tst::fail(__FILE__, __LINE__,
                    "row " + std::to_string(r) + " (batch " + std::to_string(batch) + "):" + values + "\n         predicate " +
                        pred->to_sql() + "\n         bound " + p->to_string() + "\n         engine " +
                        (passed[r] ? "true" : "false") + ", reference " + (expected ? "true" : "false"));
        }
      }
    }
  }
}

TEST(pruning_never_skips_a_matching_block) {
  std::mt19937_64 rng(tst::seed() + 2);
  const std::string dir = tst::temp_dir();
  uint64_t pruned_total = 0;
  for (int iter = 0; iter < tst::scaled(8); ++iter) {
    const tst::RandomTable rt = tst::random_table(rng, 4000);
    WriteOptions w;
    w.block_rows = std::uniform_int_distribution<uint32_t>(16, 500)(rng);
    w.dict_max_values = 50;
    const char* sort_cols[] = {"k", "v", "d", "dt", "s", "t", ""};
    w.sort_by = sort_cols[iter % 7];
    const std::string path = dir + "/t" + std::to_string(iter) + ".grpl";
    write_table(path, rt.schema, rt.columns, w);
    const auto t = Table::open(path);
    const InputSchema is = schema_of(*t);
    // Rows in file order, to evaluate the predicate block by block.
    std::vector<int> cols = all_columns(*t);
    GeneratorOptions g;
    g.filter_probability = 1.0;
    QueryGenerator gen(t, "t", tst::seed() + 100 + static_cast<uint64_t>(iter), g);
    for (int qi = 0; qi < tst::scaled(80); ++qi) {
      const ExprPtr pred = filter_of(gen.next());
      const BoundExprPtr p = bind_predicate(*pred, is);
      for (size_t b = 0; b < t->meta().blocks.size(); ++b) {
        if (block_may_match(*p, t->meta().blocks[b], cols)) continue;
        ++pruned_total;
        // Every row of a pruned block must fail the predicate.
        ScanState scan(*t, cols, is, 4096);
        BatchCollector sink;
        sink.fn = [&](Batch& batch) {
          for (uint32_t r = 0; r < batch.size; ++r) {
            std::vector<Value> row;
            for (const Vector& v : batch.cols) row.push_back(vector_value(v, r));
            CHECK_MSG(!ref::eval_predicate(*pred, rt.schema, row),
                      "pruned block " + std::to_string(b) + " has a matching row for " + pred->to_sql());
          }
        };
        scan.run(Morsel{static_cast<uint32_t>(b), 0, t->meta().blocks[b].rows}, sink);
      }
    }
  }
  CHECK(pruned_total > 0);  // the test is only meaningful if pruning happened
}

TEST(pruning_skips_blocks_of_sorted_data) {
  // On data sorted by dt, a narrow date range touches few blocks; on the
  // original order it touches (almost) all of them.
  std::mt19937_64 rng(tst::seed() + 3);
  const std::string dir = tst::temp_dir();
  const tst::RandomTable rt = tst::random_table(rng, 20000);
  for (const bool sorted : {false, true}) {
    WriteOptions w;
    w.block_rows = 1000;
    w.sort_by = sorted ? "dt" : "";
    const std::string sub = dir + (sorted ? "/sorted" : "/unsorted");
    std::filesystem::create_directories(sub);
    write_table(sub + "/t.grpl", rt.schema, rt.columns, w);
    Catalog catalog(sub);
    const Query q{Plan::scan("t", {"dt", "d"})
                      .filter(and_({ge(col("dt"), lit_date("1996-01-01")), lt(col("dt"), lit_date("1996-03-01"))}))
                      .aggregate({}, {count_star("n"), sum(col("d"), "s")}),
                  {},
                  -1,
                  {}};
    QueryStats st;
    ExecOptions o;
    o.threads = 2;
    const ResultTable with = Engine(catalog, o).execute(q, &st);
    o.pruning = false;
    const ResultTable without = Engine(catalog, o).execute(q);
    std::string why;
    CHECK_MSG(results_equal(with, without, 0, &why), why);
    const PipelineStats& p = st.pipelines[0];
    CHECK_EQ(p.blocks_total, uint64_t{20});
    if (sorted) {
      CHECK(p.blocks_pruned >= 15);
    } else {
      CHECK(p.blocks_pruned <= 2);
    }
  }
}
