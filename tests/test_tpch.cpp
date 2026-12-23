#include <fstream>
#include <iterator>

#include "support/pair.h"

using namespace cq;
using namespace cq::test;

namespace {
ExprPtr date(const char* text) { return make_literal(Value::integer({TypeId::Date}, parse_date(text))); }
ExprPtr decimal(int64_t v, int p, int s) { return make_literal(Value::integer(Type::decimal(p, s), v)); }
ExprPtr one() { return make_literal(Value::integer({TypeId::Int64}, 1)); }
const Type kMoney = Type::decimal(15, 2);
const Type kText{TypeId::Varchar};
}  // namespace

TEST_CASE("tpch: hand-built Q6") {
  ref::DuckDb db;
  const auto expected = db.query(
      "SELECT sum(l_extendedprice * l_discount) FROM '" + tpch("lineitem") +
      "' WHERE l_shipdate >= DATE '1994-01-01' AND l_shipdate < DATE '1995-01-01' AND l_discount BETWEEN 0.05 AND 0.07 AND l_quantity < 24");
  for (uint32_t batch : {1u, 7u, 2048u}) {
    Run run(batch);
    auto lineitem = std::make_shared<ParquetTable>(tpch("lineitem"));
    const auto quantity = make_column(0, kMoney), price = make_column(1, kMoney), discount = make_column(2, kMoney),
               shipdate = make_column(3, {TypeId::Date});
    const auto product = make_arith(ArithOp::Mul, price, discount);
    auto state = std::make_shared<AggregateState>(std::vector<Type>{}, std::vector<int>{},
                                                  std::vector<AggSpec>{{AggFn::Sum, product->type, 0}});
    run.pipeline(std::make_unique<ScanOperator>(run.context, lineitem, std::vector<int>{4, 5, 6, 10}),
                 std::make_unique<FilterOperator>(
                     run.context, make_logic(ExprKind::And, {make_compare(CompareOp::Ge, shipdate, date("1994-01-01")),
                                                             make_compare(CompareOp::Lt, shipdate, date("1995-01-01")),
                                                             make_compare(CompareOp::Ge, discount, decimal(5, 2, 2)),
                                                             make_compare(CompareOp::Le, discount, decimal(7, 2, 2)),
                                                             make_compare(CompareOp::Lt, quantity, decimal(24, 2, 0))})),
                 std::make_unique<ProjectOperator>(run.context, std::vector<ExprPtr>{product}),
                 std::make_unique<AggregateSink>(run.context, state));
    run.pipeline(std::make_unique<AggregateSource>(run.context, state), run.result());
    CHECK(ref::compare(run.rows, expected) == "");
  }
}

TEST_CASE("tpch: hand-built Q1") {
  ref::DuckDb db;
  const auto expected = db.query(
      "SELECT l_returnflag, l_linestatus, sum(l_quantity), sum(l_extendedprice), sum(l_extendedprice * (1 - l_discount)), "
      "sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)), avg(l_quantity), avg(l_extendedprice), avg(l_discount), count(*) "
      "FROM '" + tpch("lineitem") + "' WHERE l_shipdate <= DATE '1998-09-02' GROUP BY 1, 2");
  REQUIRE(expected.size() == 4);
  for (uint32_t batch : {1u, 7u, 2048u}) {
    Run run(batch);
    auto lineitem = std::make_shared<ParquetTable>(tpch("lineitem"));
    const auto quantity = make_column(0, kMoney), price = make_column(1, kMoney), discount = make_column(2, kMoney),
               tax = make_column(3, kMoney), flag = make_column(4, kText), status = make_column(5, kText),
               shipdate = make_column(6, {TypeId::Date});
    const auto net = make_arith(ArithOp::Mul, price, make_arith(ArithOp::Sub, one(), discount));
    const auto gross = make_arith(ArithOp::Mul, net, make_arith(ArithOp::Add, one(), tax));
    auto state = std::make_shared<AggregateState>(
        std::vector<Type>{kText, kText}, std::vector<int>{0, 1},
        std::vector<AggSpec>{{AggFn::Sum, kMoney, 2}, {AggFn::Sum, kMoney, 3}, {AggFn::Sum, net->type, 4},
                             {AggFn::Sum, gross->type, 5}, {AggFn::Avg, kMoney, 2}, {AggFn::Avg, kMoney, 3},
                             {AggFn::Avg, kMoney, 6}, {AggFn::CountStar, {}, -1}});
    run.pipeline(std::make_unique<ScanOperator>(run.context, lineitem, std::vector<int>{4, 5, 6, 7, 8, 9, 10}),
                 std::make_unique<FilterOperator>(run.context, make_compare(CompareOp::Le, shipdate, date("1998-09-02"))),
                 std::make_unique<ProjectOperator>(run.context, std::vector<ExprPtr>{flag, status, quantity, price, net, gross, discount}),
                 std::make_unique<AggregateSink>(run.context, state));
    run.pipeline(std::make_unique<AggregateSource>(run.context, state), run.result());
    CHECK(ref::compare(run.rows, expected) == "");
  }
}

namespace {
// The benchmark queries as text, one file each.
std::string query_text(int number) {
  std::ifstream in(std::string(CQ_SOURCE_DIR) + "/bench/queries/q" + std::to_string(number) + ".sql");
  REQUIRE(in.good());
  return {std::istreambuf_iterator<char>(in), {}};
}
}  // namespace

TEST_CASE("tpch: SQL") {
  Pair p;
  p.tpch_tables();
  const std::pair<int, std::vector<ref::OrderKey>> queries[] = {
      {1, {{0}, {1}}}, {3, {{1, true}, {2}}}, {5, {{1, true}}}, {6, {}}, {18, {{4, true}, {3}}}};
  for (const auto& [number, order] : queries) {
    CAPTURE(number);
    CHECK(p.check(query_text(number), order) == "");
  }
}

// The join with customer is built first and probed last. If it kept its memory
// meanwhile, the aggregation would spill 60 MB in tiny pieces, and take minutes.
TEST_CASE("large: an idle join makes room") {
  Pair p;
  for (const char* t : {"customer", "orders", "lineitem"}) p.attach(t, std::string(CQ_SOURCE_DIR) + "/data/tpch-sf0.3/" + t + ".parquet");
  p.config.memory_limit = 8 << 20;
  const auto r = p.engine.query(query_text(18), p.config);
  CHECK(ref::compare(r.rows, p.db.query(query_text(18)), {{4, true}, {3}}) == "");
  CHECK(r.spilled_bytes < 30'000'000);
}

TEST_CASE("large: Q18 in a tenth of its input") {
  const std::string dir = std::string(CQ_SOURCE_DIR) + "/data/tpch-sf0.3/";
  Pair p;
  uint64_t input = 0;
  for (const char* t : {"customer", "orders", "lineitem"}) {
    p.attach(t, dir + t + ".parquet");
    input += std::filesystem::file_size(dir + t + ".parquet");
  }
  p.config.memory_limit = input / 10;
  const auto r = p.engine.query(query_text(18), p.config);
  CHECK(ref::compare(r.rows, p.db.query(query_text(18)), {{4, true}, {3}}) == "");
  CHECK(!r.rows.empty());
  CHECK(r.spilled_bytes > 0);
  CHECK(r.peak_memory <= p.config.memory_limit);
}
