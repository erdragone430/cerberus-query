#include "support/plan.h"

using namespace cq;
using namespace cq::test;

namespace {

// Runs GROUP BY over a Parquet file: keys are the first `num_keys` columns,
// every aggregate reads the column after them that its spec names.
ref::Rows aggregate(const std::string& path, size_t num_keys, std::vector<AggSpec> specs, uint32_t batch = 2048) {
  Run run(batch);
  auto table = std::make_shared<ParquetTable>(path);
  std::vector<int> all, key_columns;
  std::vector<Type> keys;
  for (size_t c = 0; c < table->columns().size(); ++c) {
    all.push_back(static_cast<int>(c));
    if (c < num_keys) {
      key_columns.push_back(static_cast<int>(c));
      keys.push_back(table->columns()[c].type);
    }
  }
  for (auto& s : specs) {
    if (s.column >= 0) s.arg = table->columns()[static_cast<size_t>(s.column)].type;
  }
  auto state = std::make_shared<AggregateState>(keys, key_columns, specs);
  run.pipeline(std::make_unique<ScanOperator>(run.context, table, all),
               std::make_unique<AggregateSink>(run.context, state));
  run.pipeline(std::make_unique<AggregateSource>(run.context, state), run.result());
  return run.rows;
}

AggSpec spec(AggFn fn, int column = -1) { return {fn, {}, column}; }

struct Data {
  TempDir dir;
  ref::DuckDb db;
  std::string path = dir.file("t.parquet");
  explicit Data(const std::string& select) { db.run("COPY (" + select + ") TO '" + path + "' (FORMAT parquet)"); }
  std::string check(size_t keys, const std::vector<AggSpec>& specs, const std::string& sql, uint32_t batch = 2048) {
    return ref::compare(aggregate(path, keys, specs, batch), db.query("SELECT " + sql));
  }
};

}  // namespace

TEST_CASE("agg: vs duckdb") {
  Data t(R"(SELECT CASE WHEN i % 13 <> 0 THEN i % 5000 END AS k1, CASE WHEN i % 7 <> 0 THEN 'g' || (i % 3) END AS k2,
                   CASE WHEN i % 4 <> 0 THEN i END AS v, (i % 1000 / 3)::DECIMAL(12,3) AS d, i / 7.0::DOUBLE AS f,
                   'some string ' || (i * 7919 % 10007) AS s, DATE '2020-01-01' + (i % 900)::INTEGER AS dt
            FROM range(30000) r(i))");
  const std::vector<AggSpec> specs = {spec(AggFn::CountStar), spec(AggFn::Count, 2), spec(AggFn::Sum, 2),
                                      spec(AggFn::Avg, 2),    spec(AggFn::Sum, 3),   spec(AggFn::Avg, 3),
                                      spec(AggFn::Sum, 4),    spec(AggFn::Avg, 4),   spec(AggFn::Min, 5),
                                      spec(AggFn::Max, 5),    spec(AggFn::Min, 6),   spec(AggFn::Max, 2)};
  const std::string sql = "count(*), count(v), sum(v), avg(v), sum(d), avg(d), sum(f), avg(f), min(s), max(s), min(dt), max(v) FROM '" + t.path + "'";
  for (uint32_t batch : {1u, 7u, 2048u}) {
    CAPTURE(batch);
    CHECK(t.check(2, specs, "k1, k2, " + sql + " GROUP BY k1, k2", batch) == "");
    CHECK(t.check(0, specs, sql, batch) == "");
  }
}

TEST_CASE("agg: key semantics") {
  Data nan(R"(SELECT unnest([0.0::DOUBLE, -0.0, 'nan', '-nan', NULL, NULL, 1]) AS k, 1::BIGINT AS v)");
  const auto rows = aggregate(nan.path, 1, {spec(AggFn::Sum, 1)});
  CHECK(rows.size() == 4);
  for (const auto& r : rows) CHECK(r[1].i == (!r[0].null && r[0].d == 1 ? 1 : 2));

  Data text(R"(SELECT unnest(['', 'a', 'a', NULL, '', 'ab', 'b' || chr(0), 'b']) AS k, 1::BIGINT AS v)");
  CHECK(text.check(1, {spec(AggFn::Sum, 1)}, "k, sum(v) FROM '" + text.path + "' GROUP BY k") == "");
}

TEST_CASE("agg: empty input") {
  Data t("SELECT 1::BIGINT AS k, 2::BIGINT AS v LIMIT 0");
  CHECK(aggregate(t.path, 1, {spec(AggFn::Sum, 1)}).empty());
  const auto rows = aggregate(t.path, 0, {spec(AggFn::CountStar), spec(AggFn::Sum, 1), spec(AggFn::Avg, 1), spec(AggFn::Min, 0)});
  REQUIRE(rows.size() == 1);
  CHECK(rows[0][0].to_string() == "0");
  for (size_t c = 1; c < 4; ++c) CHECK(rows[0][c].null);
}

TEST_CASE("agg: all arguments NULL") {
  Data t("SELECT i % 3 AS k, NULL::BIGINT AS v FROM range(10) r(i)");
  CHECK(t.check(1, {spec(AggFn::Count, 1), spec(AggFn::Sum, 1), spec(AggFn::Avg, 1), spec(AggFn::Max, 1)},
                "k, count(v), sum(v), avg(v), max(v) FROM '" + t.path + "' GROUP BY k") == "");
}

TEST_CASE("agg: wide sums") {
  Data t("SELECT i % 2 AS k, 9223372036854775807::BIGINT AS v FROM range(1000) r(i)");
  const auto rows = aggregate(t.path, 1, {spec(AggFn::Sum, 1)});
  REQUIRE(rows.size() == 2);
  CHECK(rows[0][1].to_string() == "4611686018427387903500");
  Data big("SELECT 99999999999999999999999999999999999999::DECIMAL(38,0) AS v FROM range(3)");
  CHECK(error_kind([&] { aggregate(big.path, 0, {spec(AggFn::Sum, 0)}); }) == ErrorKind::Execution);
}

TEST_CASE("agg: string min/max") {
  // Every row of a group improves the maximum and is longer than the last.
  Data t("SELECT i % 3 AS k, repeat('m', (i / 3)::INTEGER) || 'z' AS up, repeat('m', 300 - (i / 3)::INTEGER) AS down FROM range(900) r(i)");
  for (uint32_t batch : {1u, 7u, 2048u}) {
    CHECK(t.check(1, {spec(AggFn::Max, 1), spec(AggFn::Min, 1), spec(AggFn::Max, 2), spec(AggFn::Min, 2)},
                  "k, max(up), min(up), max(down), min(down) FROM '" + t.path + "' GROUP BY k", batch) == "");
  }
}

TEST_CASE("agg: table grows in the middle of a batch") {
  // Regression: growing read the hashes of rows that were not written yet.
  Data t("SELECT i % 3000 AS k, i AS v FROM range(9000) r(i)");
  CHECK(t.check(1, {spec(AggFn::Sum, 1), spec(AggFn::CountStar)}, "k, sum(v), count(*) FROM '" + t.path + "' GROUP BY k", 4096) == "");
}
