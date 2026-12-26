// Differential tests: vectorized engine (many configurations) == row engine
// == reference implementation, on random tables and random queries; and the
// hash join against the reference.
#include <algorithm>
#include <filesystem>

#include "exec/engine.h"
#include "reference.h"
#include "row/row_engine.h"
#include "storage/table.h"
#include "testing.h"
#include "tools/query_generator.h"

using namespace graupel;

namespace {

ExecOptions random_options(std::mt19937_64& rng) {
  static const uint32_t kBatches[] = {1, 3, 64, 1000, 2048};
  static const uint32_t kMorsels[] = {1, 50, 700, 16384};
  ExecOptions o;
  o.threads = std::uniform_int_distribution<int>(1, 8)(rng);
  o.batch_size = kBatches[std::uniform_int_distribution<int>(0, 4)(rng)];
  o.morsel_rows = kMorsels[std::uniform_int_distribution<int>(0, 3)(rng)];
  o.pruning = std::uniform_int_distribution<int>(0, 1)(rng) == 1;
  return o;
}

std::string describe(const ExecOptions& o) {
  return "threads=" + std::to_string(o.threads) + " batch=" + std::to_string(o.batch_size) +
         " morsel=" + std::to_string(o.morsel_rows) + " pruning=" + (o.pruning ? "on" : "off");
}

void check_same(const ResultTable& expected, const ResultTable& actual, const std::string& context) {
  std::string why;
  CHECK_MSG(results_equal(expected, actual, 1e-9, &why), context + ": " + why);
}

}  // namespace

TEST(engines_agree_on_random_queries) {
  std::mt19937_64 rng(tst::seed() + 10);
  const std::string root = tst::temp_dir();
  int queries = 0;
  for (int iter = 0; iter < tst::scaled(24); ++iter) {
    static const size_t kRows[] = {1, 2, 17, 600, 3000, 9000};
    const size_t rows = kRows[iter % 6];
    const tst::RandomTable rt = tst::random_table(rng, rows);
    WriteOptions w;
    static const uint32_t kBlocks[] = {1, 7, 128, 1000, 65536};
    w.block_rows = kBlocks[std::uniform_int_distribution<int>(0, 4)(rng)];
    if (rows > 2000 && w.block_rows == 1) w.block_rows = 97;
    w.dictionary = iter % 4 != 3;
    w.dict_max_values = 50;
    static const char* kSort[] = {"", "dt", "k", "d", "s", "t"};
    w.sort_by = kSort[std::uniform_int_distribution<int>(0, 5)(rng)];
    const std::string dir = root + "/" + std::to_string(iter);
    std::filesystem::create_directories(dir);
    write_table(dir + "/t.grpl", rt.schema, rt.columns, w);

    Catalog catalog(dir);
    const ref::Catalog rcat{{"t", ref::from_columns(rt.schema, rt.columns)}};
    GeneratorOptions g;
    g.group_keys = {"k", "s", "dt", "t", "p"};
    g.safe_factors = {"p", "k", "v"};
    QueryGenerator gen(catalog.table("t"), "t", tst::seed() + 1000 + static_cast<uint64_t>(iter), g);
    for (int qi = 0; qi < tst::scaled(25); ++qi, ++queries) {
      const Query q = gen.next();
      const std::string sql = query_to_sql(q);
      const ResultTable expected = ref::execute(rcat, q);
      for (int c = 0; c < 3; ++c) {
        const ExecOptions o = random_options(rng);
        check_same(expected, Engine(catalog, o).execute(q), "vectorized (" + describe(o) + ") " + sql);
      }
      check_same(expected, RowEngine(catalog, qi % 2 == 0).execute(q), "row engine: " + sql);
    }
  }
  CHECK(queries > 0);
}

TEST(aggregates_over_empty_input) {
  std::mt19937_64 rng(tst::seed());
  const std::string dir = tst::temp_dir();
  const tst::RandomTable rt = tst::random_table(rng, 500);
  write_table(dir + "/t.grpl", rt.schema, rt.columns, WriteOptions{});
  Catalog catalog(dir);
  const ref::Catalog rcat{{"t", ref::from_columns(rt.schema, rt.columns)}};
  const ExprPtr never = lt(col("k"), lit(-1));
  const std::vector<AggregateSpec> aggs = {count_star("n"), sum(col("d"), "s"), avg(col("v"), "a"),
                                           min(col("t"), "lo"), max(col("dt"), "hi")};
  // Without GROUP BY: one row with count 0 and NULLs. With GROUP BY: no rows.
  for (const bool grouped : {false, true}) {
    const Query q{Plan::scan("t", {"k", "v", "d", "dt", "t"}).filter(never).aggregate(grouped ? std::vector<std::string>{"k"} : std::vector<std::string>{}, aggs),
                  {},
                  -1,
                  {}};
    const ResultTable expected = ref::execute(rcat, q);
    CHECK_EQ(expected.rows.size(), grouped ? size_t{0} : size_t{1});
    ExecOptions o;
    o.threads = 4;
    check_same(expected, Engine(catalog, o).execute(q), "vectorized");
    check_same(expected, RowEngine(catalog).execute(q), "row");
  }
}

TEST(overflow_is_an_error) {
  const std::string dir = tst::temp_dir();
  const Schema schema = parse_schema("x:int64");
  std::vector<ColumnData> cols{ColumnData(Type::int64())};
  cols[0].ints = {1, 2, std::numeric_limits<int64_t>::max() / 2 + 1};
  write_table(dir + "/t.grpl", schema, cols, WriteOptions{});
  Catalog catalog(dir);
  const Query q{Plan::scan("t", {"x"}).aggregate({}, {sum(mul(col("x"), lit(2)), "s")}), {}, -1, {}};
  CHECK_THROWS(Engine(catalog, ExecOptions{}).execute(q));
  CHECK_THROWS(RowEngine(catalog).execute(q));
  // Sums themselves are exact in 128 bits and do not overflow.
  const Query s{Plan::scan("t", {"x"}).aggregate({}, {sum(col("x"), "s")}), {}, -1, {}};
  const ResultTable r = Engine(catalog, ExecOptions{}).execute(s);
  CHECK_EQ(r.rows[0][0].i, static_cast<int128_t>(3) + std::numeric_limits<int64_t>::max() / 2 + 1);
}

namespace {

// dim: unique keys dk (a random subset of [0, 3n)), payload of every type.
// fact: foreign keys fk in [-5, 3n + 5], so some rows find no match.
void write_join_tables(std::mt19937_64& rng, const std::string& dir, size_t dims, size_t facts, bool duplicate_key,
                       ref::Catalog& rcat) {
  auto uni = [&](int64_t lo, int64_t hi) { return std::uniform_int_distribution<int64_t>(lo, hi)(rng); };
  const Schema dim_schema = parse_schema("dk:int64,pd:decimal(15,2),ps:text,pt:text,pdt:date");
  std::vector<ColumnData> dim;
  for (const ColumnSpec& c : dim_schema) dim.emplace_back(c.type);
  std::vector<int64_t> keys(3 * dims);
  for (size_t i = 0; i < keys.size(); ++i) keys[i] = static_cast<int64_t>(i);
  std::shuffle(keys.begin(), keys.end(), rng);
  keys.resize(dims);
  if (duplicate_key && dims > 1) keys[dims - 1] = keys[0];
  static const char* kSeg[] = {"AUTOMOBILE", "BUILDING", "FURNITURE", "HOUSEHOLD", "MACHINERY"};
  for (size_t i = 0; i < dims; ++i) {
    dim[0].ints.push_back(keys[i]);
    dim[1].ints.push_back(uni(-10000, 10000));
    dim[2].append_text(kSeg[uni(0, 4)]);
    dim[3].append_text("name#" + std::to_string(uni(0, 1000000)));
    dim[4].dates.push_back(parse_date("1994-01-01") + static_cast<int32_t>(uni(0, 1500)));
  }
  const Schema fact_schema = parse_schema("fk:int64,fv:decimal(15,2),fq:int64");
  std::vector<ColumnData> fact;
  for (const ColumnSpec& c : fact_schema) fact.emplace_back(c.type);
  for (size_t i = 0; i < facts; ++i) {
    fact[0].ints.push_back(uni(-5, static_cast<int64_t>(3 * dims) + 5));
    fact[1].ints.push_back(uni(0, 100000));
    fact[2].ints.push_back(uni(1, 50));
  }
  WriteOptions w;
  w.block_rows = static_cast<uint32_t>(uni(50, 3000));
  w.dict_max_values = 50;
  write_table(dir + "/dim.grpl", dim_schema, dim, w);
  write_table(dir + "/fact.grpl", fact_schema, fact, w);
  rcat["dim"] = ref::from_columns(dim_schema, dim);
  rcat["fact"] = ref::from_columns(fact_schema, fact);
}

}  // namespace

TEST(hash_join_matches_reference) {
  std::mt19937_64 rng(tst::seed() + 20);
  const std::string root = tst::temp_dir();
  for (int iter = 0; iter < tst::scaled(8); ++iter) {
    const std::string dir = root + "/" + std::to_string(iter);
    std::filesystem::create_directories(dir);
    ref::Catalog rcat;
    const size_t dims = static_cast<size_t>(std::uniform_int_distribution<int>(1, 5000)(rng));
    write_join_tables(rng, dir, dims, 20000, false, rcat);
    Catalog catalog(dir);
    const Plan dim = Plan::scan("dim", {"dk", "pd", "ps", "pt", "pdt"}).filter(gt(col("pd"), lit_decimal("-50.00")));
    const Plan fact = Plan::scan("fact", {"fk", "fv", "fq"}).filter(lt(col("fq"), lit(40)));
    const std::vector<Query> queries = {
        // Inner join + aggregation grouped by a dictionary-encoded payload column.
        Query{fact.join(dim, "fk", "dk", {"pd", "ps", "pdt"})
                  .aggregate({"ps"}, {count_star("n"), sum(mul(col("fv"), col("pd")), "rev"), min(col("pdt"), "first"),
                                      max(col("pd"), "maxpd")}),
              {{"ps", false}},
              -1,
              {}},
        // Semi join.
        Query{fact.semi_join(dim, "fk", "dk").aggregate({"fq"}, {count_star("n"), sum(col("fv"), "s")}),
              {{"fq", false}},
              -1,
              {}},
        // Inner join without aggregation, plain-text payload, top-k.
        Query{fact.join(dim, "fk", "dk", {"pt", "pd"}),
              {{"fv", true}, {"fk", false}, {"fq", false}},
              25,
              {}},
    };
    for (const Query& q : queries) {
      ResultTable expected = ref::execute(rcat, q);
      for (int c = 0; c < 3; ++c) {
        const ExecOptions o = random_options(rng);
        ResultTable actual = Engine(catalog, o).execute(q);
        if (q.limit >= 0) {
          // Ties in the ORDER BY may be broken differently: compare the sort keys only.
          actual.select({"fv", "fk", "fq"});
          ResultTable e = expected;
          e.select({"fv", "fk", "fq"});
          check_same(e, actual, "top-k join (" + describe(o) + ")");
        } else {
          check_same(expected, actual, "join (" + describe(o) + ")\n" + q.plan.to_string());
        }
      }
    }
  }
}

TEST(hash_join_rejects_duplicate_build_keys) {
  std::mt19937_64 rng(tst::seed() + 21);
  const std::string dir = tst::temp_dir();
  ref::Catalog rcat;
  write_join_tables(rng, dir, 100, 1000, true, rcat);
  Catalog catalog(dir);
  const Plan dim = Plan::scan("dim", {"dk", "pd"});
  const Plan fact = Plan::scan("fact", {"fk", "fv"});
  ExecOptions o;
  o.threads = 4;
  CHECK_THROWS(Engine(catalog, o).execute(Query{fact.join(dim, "fk", "dk", {"pd"}).aggregate({}, {count_star("n")}), {}, -1, {}}));
  // A semi join only needs existence, so duplicates are fine.
  const Query semi{fact.semi_join(dim, "fk", "dk").aggregate({}, {count_star("n")}), {}, -1, {}};
  check_same(ref::execute(rcat, semi), Engine(catalog, o).execute(semi), "semi join with duplicate keys");
}
