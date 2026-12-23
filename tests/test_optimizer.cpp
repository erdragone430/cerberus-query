#include <algorithm>
#include <fstream>
#include <iterator>

#include "support/pair.h"

using namespace cq;
using namespace cq::test;

namespace {

std::string plan_of(Pair& p, const std::string& sql) {
  std::string text;
  for (const auto& row : p.engine.query("EXPLAIN " + sql, p.config).rows) text += row[0].s + "\n";
  return text;
}

bool before(const std::string& text, const std::string& a, const std::string& b) {
  const size_t x = text.find(a), y = text.find(b);
  return x != std::string::npos && y != std::string::npos && x < y;
}

// Row groups that a scan would read under this condition.
int groups_read(const std::string& path, const std::string& column, CompareOp op, Value literal) {
  ParquetTable t(path);
  int c = 0;
  while (t.columns()[static_cast<size_t>(c)].name != column) ++c;
  const auto e = make_compare(op, make_column(c, t.columns()[static_cast<size_t>(c)].type), make_literal(std::move(literal)));
  int n = 0;
  for (int g = 0; g < t.num_row_groups(); ++g) n += t.may_match(g, *e);
  return n;
}

}  // namespace

TEST_CASE("optimizer: filter pushdown") {
  Pair p;
  p.tpch_tables();
  const std::string sql = "SELECT count(*) FROM orders, customer WHERE o_custkey = c_custkey AND c_mktsegment = 'BUILDING' AND o_orderkey < 100";
  CHECK(before(plan_of(p, sql), "Join", "Filter c_mktsegment"));
  p.config.rules.filter_pushdown = false;
  CHECK(before(plan_of(p, sql), "Filter c_mktsegment", "Join"));
  p.config.rules.filter_pushdown = true;
  // Below the preserved side of an outer join, but never below the other one.
  const std::string outer = "SELECT count(*) FROM orders LEFT JOIN customer ON o_custkey = c_custkey WHERE o_orderkey < 9 AND c_nationkey = 3";
  CHECK(before(plan_of(p, outer), "Left join", "Filter o_orderkey"));
  CHECK(before(plan_of(p, outer), "Filter c_nationkey", "Left join"));
}

TEST_CASE("optimizer: semi join runs on the table that has its key") {
  Pair p;
  p.tpch_tables();
  std::ifstream in(std::string(CQ_SOURCE_DIR) + "/bench/queries/q18.sql");
  const std::string sql{std::istreambuf_iterator<char>(in), {}};
  const std::string plan = plan_of(p, sql);
  CAPTURE(plan);
  CHECK(before(plan, "Join l_orderkey", "Semi join"));
  p.config.rules.filter_pushdown = false;
  CHECK(before(plan_of(p, sql), "Semi join", "Join l_orderkey"));
}

TEST_CASE("optimizer: projection pushdown") {
  Pair p;
  p.tpch_tables();
  const std::string sql = "SELECT sum(l_quantity) FROM lineitem WHERE l_discount = 0.05";
  CHECK(plan_of(p, sql).find("Scan lineitem [l_quantity, l_discount]") != std::string::npos);
  p.config.rules.projection_pushdown = false;
  CHECK(plan_of(p, sql).find("l_comment") != std::string::npos);
  p.config.rules.projection_pushdown = true;
  CHECK(plan_of(p, "SELECT count(*) FROM lineitem").find("Scan lineitem []") != std::string::npos);
}

TEST_CASE("optimizer: join order") {
  Pair p;
  p.tpch_tables();
  // Written so that FROM order builds on the largest table.
  const std::string sql = "SELECT count(*) FROM nation, customer, orders, lineitem WHERE n_nationkey = c_nationkey AND c_custkey = o_custkey AND o_orderkey = l_orderkey AND n_name = 'FRANCE'";
  CHECK(before(plan_of(p, sql), "Scan lineitem", "Scan orders"));  // probe side is printed first
  p.config.rules.join_order = false;
  CHECK(before(plan_of(p, sql), "Scan nation", "Scan lineitem"));
  p.config.rules.join_order = true;
  // More relations than are enumerated: falls back to FROM order.
  std::string many = "SELECT count(*) FROM region r0", where = " WHERE r0.r_regionkey < 3";
  for (int i = 1; i < 12; ++i) {
    many += ", region r" + std::to_string(i);
    where += " AND r" + std::to_string(i) + ".r_regionkey = r" + std::to_string(i - 1) + ".r_regionkey";
  }
  CHECK(p.check(many + where) == "");
}

TEST_CASE("optimizer: row group skipping") {
  TempDir dir;
  ref::DuckDb db;
  const std::string path = dir.file("t.parquet");
  // Ten row groups of 2048: `a` ascends, `f` hides one NaN, `n` is NULL in the
  // first half, `s` ascends as text, `w` is a wide decimal.
  db.run("COPY (SELECT i AS a, (CASE WHEN i = 5 THEN 'nan' ELSE i / 1000.0 END)::DOUBLE AS f, CASE WHEN i >= 10240 THEN 1 END::BIGINT AS n, "
         "lpad(i::VARCHAR, 6, '0') AS s, (i - 10000)::DECIMAL(25,2) AS w, DATE '2000-01-01' + (i // 100)::INTEGER AS d FROM range(20480) r(i)) TO '" +
         path + "' (FORMAT parquet, ROW_GROUP_SIZE 2048)");
  REQUIRE(ParquetTable(path).num_row_groups() == 10);
  const auto integer = [](int64_t v) { return Value::integer({TypeId::Int64}, v); };
  CHECK(groups_read(path, "a", CompareOp::Lt, integer(2048)) == 1);
  CHECK(groups_read(path, "a", CompareOp::Le, integer(2048)) == 2);
  CHECK(groups_read(path, "a", CompareOp::Gt, integer(20479)) == 0);
  CHECK(groups_read(path, "a", CompareOp::Ge, integer(20479)) == 1);
  CHECK(groups_read(path, "a", CompareOp::Eq, integer(5000)) == 1);
  CHECK(groups_read(path, "a", CompareOp::Ne, integer(5000)) == 10);
  CHECK(groups_read(path, "n", CompareOp::Eq, integer(1)) == 5);
  CHECK(groups_read(path, "s", CompareOp::Lt, Value::varchar("002048")) == 1);
  CHECK(groups_read(path, "w", CompareOp::Lt, Value::integer(Type::decimal(25, 2), -795201)) == 1);
  CHECK(groups_read(path, "d", CompareOp::Eq, Value::integer({TypeId::Date}, parse_date("2000-01-01"))) == 1);
  // The NaN is greater than any bound, so upper bounds prove nothing.
  CHECK(groups_read(path, "f", CompareOp::Gt, Value::real(1e9)) == 10);
  CHECK(groups_read(path, "f", CompareOp::Lt, Value::real(2.0)) == 1);

  Pair p;
  p.attach("t", path);
  CHECK(p.check("SELECT a FROM t WHERE f > 1000000") == "");
  CHECK(p.check("SELECT count(*) FROM t WHERE a < 100 OR (a > 20000 AND s < '020100')") == "");
}
