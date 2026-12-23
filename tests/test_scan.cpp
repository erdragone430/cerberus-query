#include <fstream>
#include <numeric>

#include "support/plan.h"

using namespace cq;
using namespace cq::test;

namespace {

ref::Rows scan(const std::string& path, std::vector<int> columns, uint32_t batch_size, size_t* peak = nullptr) {
  Run run(batch_size);
  auto table = std::make_shared<ParquetTable>(path);
  if (columns.empty()) {
    columns.resize(table->columns().size());
    std::iota(columns.begin(), columns.end(), 0);
  }
  run.pipeline(std::make_unique<ScanOperator>(run.context, table, columns), run.result());
  if (peak) *peak = run.memory.peak();
  return run.rows;
}

}  // namespace

TEST_CASE("scan: all types") {
  TempDir dir;
  ref::DuckDb db;
  db.run(R"(CREATE TABLE t AS SELECT
      CASE WHEN i % 5 <> 0 THEN i % 2 = 0 END AS b,
      CASE WHEN i % 3 <> 0 THEN i::INTEGER - 2500 END AS i32,
      CASE WHEN i % 4 <> 0 THEN i::BIGINT * 1000000007 END AS i64,
      CASE WHEN i % 6 <> 0 THEN DATE '1992-01-01' + i::INTEGER END AS d,
      CASE WHEN i % 7 <> 0 THEN (i - 2500)::DECIMAL(5,1) END AS dec4,
      CASE WHEN i % 7 <> 0 THEN (i * 31 - 9)::DECIMAL(9,2) END AS dec9,
      CASE WHEN i % 7 <> 0 THEN ((i - 77) * 1000003)::DECIMAL(18,4) END AS dec18,
      CASE WHEN i % 7 <> 0 THEN ((i - 77)::HUGEINT * 100000000000000000)::DECIMAL(38,2) END AS dec38,
      CASE WHEN i % 8 <> 0 THEN i / 7.0::DOUBLE END AS f,
      CASE WHEN i % 9 <> 0 THEN repeat('x', (i % 40)::INTEGER) || i END AS s,
      (i % 3)::VARCHAR AS dictionary,
      NULL::BIGINT AS nothing,
      i::BIGINT AS required
    FROM range(5000) r(i))");
  // Small pages and row groups, so that batches cross page boundaries.
  const std::string variants[] = {"ROW_GROUP_SIZE 100000", "ROW_GROUP_SIZE 2048, COMPRESSION zstd",
                                  "PARQUET_VERSION v2, COMPRESSION uncompressed"};
  int k = 0;
  for (const auto& options : variants) {
    const std::string path = dir.file("t" + std::to_string(k++) + ".parquet");
    db.run("COPY t TO '" + path + "' (FORMAT parquet, " + options + ")");
    const auto expected = db.query("SELECT * FROM '" + path + "'");
    for (uint32_t batch : {1u, 7u, 2048u}) {
      CAPTURE(options);
      CAPTURE(batch);
      CHECK(ref::compare(scan(path, {}, batch), expected) == "");
    }
  }
}

TEST_CASE("scan: edge cases") {
  TempDir dir;
  ref::DuckDb db;
  const std::string empty = dir.file("empty.parquet");
  db.run("COPY (SELECT 1::BIGINT AS a, 'x' AS b LIMIT 0) TO '" + empty + "' (FORMAT parquet)");
  CHECK(scan(empty, {}, 2048).empty());
  const std::string nulls = dir.file("nulls.parquet");
  db.run("COPY (SELECT NULL::VARCHAR AS a, '' AS b FROM range(100)) TO '" + nulls + "' (FORMAT parquet)");
  CHECK(ref::compare(scan(nulls, {}, 7), db.query("SELECT * FROM '" + nulls + "'")) == "");
  // No columns at all: only the row count matters.
  Run run;
  uint64_t rows = 0;
  auto table = std::make_shared<ParquetTable>(nulls);
  ScanOperator op(run.context, table, {});
  struct Count final : Next {
    uint64_t& rows;
    explicit Count(uint64_t& r) : rows(r) {}
    void push(Batch& b) override { rows += b.active; }
  } count(rows);
  MemoryClient client(run.memory);
  auto local = op.make_local(client);
  for (size_t t = 0; t < op.prepare_drain(); ++t) op.drain(t, *local, count);
  CHECK(rows == 100);
}

TEST_CASE("scan: projection") {
  size_t one = 0, all = 0;
  scan(tpch("lineitem"), {4}, 2048, &one);
  scan(tpch("lineitem"), {}, 2048, &all);
  CHECK(one * 5 < all);
  // The estimate the memory budget relies on covers what decoding really takes.
  ParquetTable table(tpch("lineitem"));
  std::vector<int> columns(16);
  std::iota(columns.begin(), columns.end(), 0);
  CHECK(all <= table.decode_memory(columns) + 16 * 2048 * 17);
}

TEST_CASE("scan: memory estimate is an upper bound") {
  // Chunks that are mostly dictionary, of values that compress well: the decoder
  // then holds far more than the file.
  TempDir dir;
  ref::DuckDb db;
  std::vector<std::string> names;
  for (const char* options : {"COMPRESSION zstd", "COMPRESSION snappy, PARQUET_VERSION v2", "COMPRESSION uncompressed"}) {
    names.push_back(dir.file("dictionary" + std::to_string(names.size()) + ".parquet"));
    db.run("COPY (SELECT i % 20000 AS a, 'x' || (i % 20000) AS b, (i % 20000)::DECIMAL(30,2) AS c, (i % 20000)::DOUBLE AS d, "
           "repeat('y', 1 + i % 900) AS e FROM range(60000) r(i)) TO '" + names.back() +
           "' (FORMAT parquet, DICTIONARY_SIZE_LIMIT 50000, " + options + ")");
  }
  for (const char* name : {"lineitem", "orders", "customer", "nation"}) names.push_back(tpch(name));
  for (const auto& name : names) {
    const ParquetTable t(name);
    std::vector<int> all;
    for (size_t c = 0; c < t.columns().size(); ++c) all.push_back(static_cast<int>(c));
    std::vector<std::vector<int>> sets{all};
    for (int c : all) sets.push_back({c});
    for (const auto& columns : sets) {
      MemoryManager m;
      MemoryClient client(m);
      ParquetReader reader(t, columns, client, 1000);
      const size_t fixed = client.used();
      Batch batch;
      for (int g = 0; g < t.num_row_groups(); ++g) {
        reader.open_row_group(g);
        while (reader.next(batch)) {
        }
        reader.close();
      }
      CAPTURE(name);
      CAPTURE(columns[0]);
      CHECK(m.peak() - fixed <= t.decode_memory(columns));
    }
  }
}

TEST_CASE("scan: errors") {
  TempDir dir;
  CHECK(error_kind([&] { ParquetTable t(dir.file("missing.parquet")); }) == ErrorKind::Io);
  std::ofstream(dir.file("text.parquet")) << "this is not a Parquet file, just some text";
  CHECK(error_kind([&] { ParquetTable t(dir.file("text.parquet")); }) == ErrorKind::Io);

  ref::DuckDb db;
  const std::string odd = dir.file("odd.parquet");
  db.run("COPY (SELECT 1 AS ok, [1, 2] AS list, TIMESTAMP '2020-01-01' AS ts, 1::UBIGINT AS u) TO '" + odd +
         "' (FORMAT parquet)");
  ParquetTable table(odd);
  CHECK(table.columns()[0].unsupported.empty());
  for (size_t c = 1; c < table.columns().size(); ++c) CHECK_FALSE(table.columns()[c].unsupported.empty());
  CHECK(scan(odd, {0}, 1).size() == 1);
  CHECK(error_kind([&] { scan(odd, {1}, 1); }) == ErrorKind::Unsupported);

  // DuckDB packs these INTEGER deltas in 33 bits, which Arrow rejects. That
  // must be an error, not wrong rows.
  const std::string wide = dir.file("wide.parquet");
  db.run("COPY (SELECT unnest([-1::INTEGER, 2147483647]) AS a) TO '" + wide + "' (FORMAT parquet, PARQUET_VERSION v2)");
  CHECK(error_kind([&] { scan(wide, {0}, 1); }) == ErrorKind::Io);

  // A file cut short after its metadata was read.
  const std::string cut = dir.file("cut.parquet");
  std::filesystem::copy_file(tpch("orders"), cut);
  auto orders = std::make_shared<ParquetTable>(cut);
  std::filesystem::resize_file(cut, 1000);
  Run run;
  CHECK(error_kind([&] {
          run.pipeline(std::make_unique<ScanOperator>(run.context, orders, std::vector<int>{0, 8}), run.result());
        }) == ErrorKind::Io);
}

TEST_CASE("scan: memory limit") {
  Run run(2048, 200 * 1024);
  auto table = std::make_shared<ParquetTable>(tpch("lineitem"));
  std::vector<int> columns(16);
  std::iota(columns.begin(), columns.end(), 0);
  CHECK(error_kind([&] {
          run.pipeline(std::make_unique<ScanOperator>(run.context, table, columns), run.result());
        }) == ErrorKind::OutOfMemory);
}
