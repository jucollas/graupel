#include "tpch/tpch.h"

namespace graupel {

Schema tpch_schema(std::string_view table) {
  if (table == "lineitem") {
    return parse_schema(
        "l_orderkey:int64,l_partkey:int64,l_suppkey:int64,l_linenumber:int64,"
        "l_quantity:decimal(15,2),l_extendedprice:decimal(15,2),l_discount:decimal(15,2),l_tax:decimal(15,2),"
        "l_returnflag:text,l_linestatus:text,l_shipdate:date,l_commitdate:date,l_receiptdate:date,"
        "l_shipinstruct:text,l_shipmode:text,l_comment:text");
  }
  if (table == "orders") {
    return parse_schema(
        "o_orderkey:int64,o_custkey:int64,o_orderstatus:text,o_totalprice:decimal(15,2),o_orderdate:date,"
        "o_orderpriority:text,o_clerk:text,o_shippriority:int64,o_comment:text");
  }
  if (table == "customer") {
    return parse_schema(
        "c_custkey:int64,c_name:text,c_address:text,c_nationkey:int64,c_phone:text,c_acctbal:decimal(15,2),"
        "c_mktsegment:text,c_comment:text");
  }
  throw Error("unknown TPC-H table '" + std::string(table) + "' (supported: lineitem, orders, customer)");
}

std::vector<std::string> tpch_tables() { return {"lineitem", "orders", "customer"}; }

namespace {

// SELECT l_returnflag, l_linestatus, sum(l_quantity), sum(l_extendedprice),
//        sum(l_extendedprice * (1 - l_discount)),
//        sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)),
//        avg(l_quantity), avg(l_extendedprice), avg(l_discount), count(*)
// FROM lineitem WHERE l_shipdate <= date '1998-09-02'
// GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus
Query q1() {
  const ExprPtr disc_price = mul(col("l_extendedprice"), sub(lit(1), col("l_discount")));
  const ExprPtr charge = mul(disc_price, add(lit(1), col("l_tax")));
  Plan p = Plan::scan("lineitem", {"l_returnflag", "l_linestatus", "l_quantity", "l_extendedprice", "l_discount",
                                   "l_tax", "l_shipdate"})
               .filter(le(col("l_shipdate"), lit_date("1998-09-02")))
               .aggregate({"l_returnflag", "l_linestatus"},
                          {sum(col("l_quantity"), "sum_qty"), sum(col("l_extendedprice"), "sum_base_price"),
                           sum(disc_price, "sum_disc_price"), sum(charge, "sum_charge"),
                           avg(col("l_quantity"), "avg_qty"), avg(col("l_extendedprice"), "avg_price"),
                           avg(col("l_discount"), "avg_disc"), count_star("count_order")});
  return Query{p, {{"l_returnflag", false}, {"l_linestatus", false}}, -1, {}};
}

// SELECT l_orderkey, sum(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority
// FROM customer, orders, lineitem
// WHERE c_mktsegment = 'BUILDING' AND c_custkey = o_custkey AND l_orderkey = o_orderkey
//   AND o_orderdate < date '1995-03-15' AND l_shipdate > date '1995-03-15'
// GROUP BY l_orderkey, o_orderdate, o_shippriority ORDER BY revenue DESC, o_orderdate LIMIT 10
//
// Join order: customer is only filtered, so it becomes a semi-join filter on
// orders; orders (key o_orderkey, unique) is the build side for lineitem.
Query q3() {
  const Plan customer =
      Plan::scan("customer", {"c_custkey", "c_mktsegment"}).filter(eq(col("c_mktsegment"), lit_text("BUILDING")));
  const Plan orders = Plan::scan("orders", {"o_orderkey", "o_custkey", "o_orderdate", "o_shippriority"})
                          .filter(lt(col("o_orderdate"), lit_date("1995-03-15")))
                          .semi_join(customer, "o_custkey", "c_custkey");
  Plan p = Plan::scan("lineitem", {"l_orderkey", "l_extendedprice", "l_discount", "l_shipdate"})
               .filter(gt(col("l_shipdate"), lit_date("1995-03-15")))
               .join(orders, "l_orderkey", "o_orderkey", {"o_orderdate", "o_shippriority"})
               .aggregate({"l_orderkey", "o_orderdate", "o_shippriority"},
                          {sum(mul(col("l_extendedprice"), sub(lit(1), col("l_discount"))), "revenue")});
  return Query{p,
               {{"revenue", true}, {"o_orderdate", false}},
               10,
               {"l_orderkey", "revenue", "o_orderdate", "o_shippriority"}};
}

// SELECT sum(l_extendedprice * l_discount) AS revenue FROM lineitem
// WHERE l_shipdate >= date '1994-01-01' AND l_shipdate < date '1995-01-01'
//   AND l_discount BETWEEN 0.05 AND 0.07 AND l_quantity < 24
Query q6() {
  Plan p = Plan::scan("lineitem", {"l_shipdate", "l_discount", "l_quantity", "l_extendedprice"})
               .filter(and_({ge(col("l_shipdate"), lit_date("1994-01-01")), lt(col("l_shipdate"), lit_date("1995-01-01")),
                             between(col("l_discount"), lit_decimal("0.05"), lit_decimal("0.07")),
                             lt(col("l_quantity"), lit(24))}))
               .aggregate({}, {sum(mul(col("l_extendedprice"), col("l_discount")), "revenue")});
  return Query{p, {}, -1, {}};
}

int require_column(const TableMeta& m, const char* name, TypeId type) {
  const int idx = m.find_column(name);
  if (idx < 0) throw Error(std::string("lineitem has no column ") + name);
  if (m.columns[static_cast<size_t>(idx)].type.id != type) throw Error(std::string("unexpected type for ") + name);
  return idx;
}

ResultTable handcoded_q6(Catalog& catalog, bool pruning) {
  auto t = catalog.table("lineitem");
  const TableMeta& m = t->meta();
  const size_t sd = static_cast<size_t>(require_column(m, "l_shipdate", TypeId::Date));
  const size_t di = static_cast<size_t>(require_column(m, "l_discount", TypeId::Decimal));
  const size_t qu = static_cast<size_t>(require_column(m, "l_quantity", TypeId::Decimal));
  const size_t pr = static_cast<size_t>(require_column(m, "l_extendedprice", TypeId::Decimal));
  const int32_t lo = parse_date("1994-01-01");
  const int32_t hi = parse_date("1995-01-01");
  int128_t total = 0;
  int64_t matches = 0;
  for (size_t b = 0; b < m.blocks.size(); ++b) {
    const BlockMeta& blk = m.blocks[b];
    if (pruning && (blk.chunks[sd].max < lo || blk.chunks[sd].min >= hi)) continue;
    const int32_t* ship = t->fixed<int32_t>(b, sd);
    const int64_t* disc = t->fixed<int64_t>(b, di);
    const int64_t* qty = t->fixed<int64_t>(b, qu);
    const int64_t* price = t->fixed<int64_t>(b, pr);
    int64_t s = 0;
    int64_t c = 0;
    for (uint32_t r = 0; r < blk.rows; ++r) {
      const bool keep = (ship[r] >= lo) & (ship[r] < hi) & (disc[r] >= 5) & (disc[r] <= 7) & (qty[r] < 2400);
      s += keep ? price[r] * disc[r] : 0;
      c += keep;
    }
    total += s;
    matches += c;
  }
  ResultTable res;
  res.names = {"revenue"};
  res.types = {Type::decimal(4)};
  res.rows.push_back({matches == 0 ? Value::null(Type::decimal(4)) : Value::decimal(total, 4)});
  return res;
}

ResultTable handcoded_q1(Catalog& catalog) {
  auto t = catalog.table("lineitem");
  const TableMeta& m = t->meta();
  const size_t rf = static_cast<size_t>(require_column(m, "l_returnflag", TypeId::Text));
  const size_t ls = static_cast<size_t>(require_column(m, "l_linestatus", TypeId::Text));
  const size_t qu = static_cast<size_t>(require_column(m, "l_quantity", TypeId::Decimal));
  const size_t pr = static_cast<size_t>(require_column(m, "l_extendedprice", TypeId::Decimal));
  const size_t di = static_cast<size_t>(require_column(m, "l_discount", TypeId::Decimal));
  const size_t tx = static_cast<size_t>(require_column(m, "l_tax", TypeId::Decimal));
  const size_t sd = static_cast<size_t>(require_column(m, "l_shipdate", TypeId::Date));
  if (m.columns[rf].encoding != Encoding::Dict || m.columns[ls].encoding != Encoding::Dict) {
    throw Error("hand-coded Q1 needs dictionary-encoded l_returnflag and l_linestatus");
  }
  const Dictionary& rf_dict = *m.columns[rf].dict;
  const Dictionary& ls_dict = *m.columns[ls].dict;
  const size_t nls = ls_dict.values.size();
  const size_t groups = rf_dict.values.size() * nls;
  std::vector<int64_t> sum_qty(groups, 0), sum_price(groups, 0), sum_disc(groups, 0), cnt(groups, 0);
  std::vector<int128_t> sum_disc_price(groups, 0), sum_charge(groups, 0);
  const int32_t cutoff = parse_date("1998-09-02");
  for (size_t b = 0; b < m.blocks.size(); ++b) {
    const uint32_t rows = m.blocks[b].rows;
    const uint32_t* f = t->fixed<uint32_t>(b, rf);
    const uint32_t* s = t->fixed<uint32_t>(b, ls);
    const int64_t* q = t->fixed<int64_t>(b, qu);
    const int64_t* p = t->fixed<int64_t>(b, pr);
    const int64_t* d = t->fixed<int64_t>(b, di);
    const int64_t* x = t->fixed<int64_t>(b, tx);
    const int32_t* ship = t->fixed<int32_t>(b, sd);
    for (uint32_t r = 0; r < rows; ++r) {
      if (ship[r] > cutoff) continue;
      const size_t g = f[r] * nls + s[r];
      const int64_t disc_price = p[r] * (100 - d[r]);
      sum_qty[g] += q[r];
      sum_price[g] += p[r];
      sum_disc[g] += d[r];
      sum_disc_price[g] += disc_price;
      sum_charge[g] += static_cast<int128_t>(disc_price) * (100 + x[r]);
      ++cnt[g];
    }
  }
  ResultTable res;
  res.names = {"l_returnflag", "l_linestatus", "sum_qty",  "sum_base_price", "sum_disc_price",
               "sum_charge",   "avg_qty",      "avg_price", "avg_disc",      "count_order"};
  res.types = {Type::text(),  Type::text(), Type::decimal(2), Type::decimal(2), Type::decimal(4),
               Type::decimal(6), Type::f64(), Type::f64(),     Type::f64(),      Type::int64()};
  for (size_t g = 0; g < groups; ++g) {
    if (cnt[g] == 0) continue;
    const double n = static_cast<double>(cnt[g]);
    res.rows.push_back({Value::text(rf_dict.values[g / nls]), Value::text(ls_dict.values[g % nls]),
                        Value::decimal(sum_qty[g], 2), Value::decimal(sum_price[g], 2),
                        Value::decimal(sum_disc_price[g], 4), Value::decimal(sum_charge[g], 6),
                        Value::f64(static_cast<double>(sum_qty[g]) / n / 100.0),
                        Value::f64(static_cast<double>(sum_price[g]) / n / 100.0),
                        Value::f64(static_cast<double>(sum_disc[g]) / n / 100.0), Value::int64(cnt[g])});
  }
  return res;
}

}  // namespace

Query tpch_query(std::string_view name) {
  if (name == "q1") return q1();
  if (name == "q3") return q3();
  if (name == "q6") return q6();
  throw Error("unknown query '" + std::string(name) + "' (supported: q1, q3, q6)");
}

std::vector<std::string> tpch_query_names() { return {"q1", "q3", "q6"}; }

std::vector<std::string> tpch_query_tables(std::string_view name) {
  if (name == "q3") return {"lineitem", "orders", "customer"};
  return {"lineitem"};
}

bool has_handcoded(std::string_view name) { return name == "q1" || name == "q6"; }

ResultTable run_handcoded(std::string_view name, Catalog& catalog, bool pruning) {
  if (name == "q1") return handcoded_q1(catalog);
  if (name == "q6") return handcoded_q6(catalog, pruning);
  throw Error("no hand-coded version of '" + std::string(name) + "'");
}

}  // namespace graupel
