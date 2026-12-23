#include "support/pair.h"

using namespace cq;
using namespace cq::test;

namespace {

struct Sample : Pair {
  Sample() {
    table("t", R"(SELECT i::BIGINT AS id, CASE WHEN i % 5 <> 0 THEN i % 10 END AS a, (i % 4)::INTEGER AS b,
                         CASE WHEN i % 6 <> 0 THEN 'n' || (i % 7) END AS s, (i * 13 % 1000)::DECIMAL(10,2) / 1 AS f,
                         (i * 13 % 1000)::DECIMAL(10,2) AS d, DATE '1995-01-01' + (i % 400)::INTEGER AS dt, i % 3 = 0 AS flag
                  FROM range(1000) r(i))");
    table("u", R"(SELECT i::BIGINT AS id, CASE WHEN i % 4 <> 0 THEN i % 12 END AS a, 'n' || (i % 9) AS s, (i % 5)::INTEGER AS c
                  FROM range(60) r(i))");
    table("empty", "SELECT 1::BIGINT AS id, 'x' AS s LIMIT 0");
  }
};

}  // namespace

TEST_CASE("sql: expressions") {
  Sample p;
  for (const char* sql : {
           "SELECT * FROM t",
           "SELECT t.*, id + 1, -b, d * 2, d - 0.125, f / 3, id / 0 FROM t WHERE id > 0",
           "SELECT id FROM t WHERE a = 3 AND NOT b = 1 OR s IS NULL",
           "SELECT id FROM t WHERE a IN (1, 2, 7) AND b NOT IN (0, 3)",
           "SELECT id FROM t WHERE a NOT IN (1, NULL)",
           "SELECT id FROM t WHERE d BETWEEN 100 AND 200.5 AND a NOT BETWEEN 2 AND 4",
           "SELECT id FROM t WHERE dt >= DATE '1995-06-30' AND dt < DATE '1995-06-30' + INTERVAL '1' MONTH",
           "SELECT id FROM t WHERE dt < DATE '1996-02-29' - INTERVAL '1 year' OR dt = '1995-12-31'",
           "SELECT id FROM t WHERE flag AND s <> 'n3' AND s >= 'n2'",
           "SELECT id FROM t WHERE a IS NOT NULL AND (a > b) = flag",
           "SELECT id, a = 1 OR flag, NULL IS NULL, 1.5, 'txt', DATE '2000-01-31', 1e3::DOUBLE FROM t",
           "SELECT id FROM t WHERE a = NULL",
           "SELECT id FROM t WHERE 1 = 1 AND TRUE",
           "SELECT id FROM t WHERE FALSE",
           "SELECT b::BIGINT + 9000000000, d::DECIMAL(20,4), d::DOUBLE FROM t",
           "SELECT x.id FROM t AS x WHERE X.ID < 5",
           "SELECT * FROM empty",
       }) {
    CAPTURE(sql);
    CHECK(p.check(sql) == "");
  }
}

TEST_CASE("sql: aggregation") {
  Sample p;
  for (const char* sql : {
           "SELECT count(*), count(a), sum(a), avg(d), min(s), max(dt), sum(f) FROM t",
           "SELECT a, b, count(*) FROM t GROUP BY a, b",
           "SELECT a + b AS k, sum(d * 2) + 1, sum(d) / count(*) FROM t GROUP BY a + b",
           "SELECT a + b AS k, count(*) FROM t GROUP BY k",
           "SELECT s, count(*) FROM t GROUP BY 1 HAVING count(*) > 100 AND s <> 'n1'",
           "SELECT (a + 1) * 2, max(id) FROM t GROUP BY a + 1",
           "SELECT DISTINCT b, flag FROM t",
           "SELECT DISTINCT b FROM t ORDER BY b DESC LIMIT 2",
           "SELECT count(*) FROM empty",
           "SELECT id, count(*) FROM empty GROUP BY id",
           "SELECT 1 FROM t HAVING count(*) > 5",
           "SELECT b, sum(d), sum(d), count(*) + sum(d) FROM t GROUP BY b, b",
           "SELECT flag, min(flag), max(b), min(d) FROM t GROUP BY flag",
           "SELECT 1, count(*) FROM t GROUP BY 1",
       }) {
    CAPTURE(sql);
    CHECK(p.check(sql) == "");
  }
}

TEST_CASE("sql: joins") {
  Sample p;
  for (const char* sql : {
           // Duplicates and NULLs on both sides.
           "SELECT t.id, u.id, u.s FROM t JOIN u ON t.a = u.a",
           "SELECT t.id, u.id FROM t, u WHERE t.a = u.a AND t.s = u.s",
           "SELECT t.id, u.id, u.a FROM t LEFT JOIN u ON t.a = u.a AND t.s = u.s",
           "SELECT t.id, u.id FROM t LEFT JOIN u ON t.a = u.a AND u.c > 2 WHERE t.id < 300",
           "SELECT t.id, u.id FROM t RIGHT JOIN u ON t.id = u.id * 50",
           "SELECT t.id, u.id FROM t LEFT JOIN u ON t.b = u.c WHERE u.id IS NULL OR u.id > 50",
           "SELECT t.id FROM t LEFT JOIN empty ON t.id = empty.id",
           "SELECT count(*) FROM t JOIN empty ON t.id = empty.id",
           "SELECT count(*) FROM empty JOIN t ON t.id = empty.id",
           "SELECT id FROM t WHERE a IN (SELECT a FROM u WHERE c = 1)",
           "SELECT id FROM t WHERE a IN (SELECT max(a) FROM u GROUP BY c) AND flag",
           "SELECT t.id, u.id FROM t, u WHERE t.b = u.c AND t.a < u.a",
           "SELECT t.id, u.id FROM t, u WHERE t.id < 20 AND u.id > 50",
           "SELECT x.id, y.id FROM u x, u y WHERE x.a = y.a",
           "SELECT t.id, u.id FROM t JOIN u ON t.b + 1 = u.c AND t.d = u.id",
           "SELECT t.id, u.id, x.id FROM t JOIN u ON t.a = u.a JOIN u x ON x.id = u.id AND x.c = t.b",
           "SELECT count(*), sum(x.id) FROM t x, t y WHERE x.b = y.b",
       }) {
    CAPTURE(sql);
    CHECK(p.check(sql) == "");
  }
}

TEST_CASE("sql: order and limit") {
  Sample p;
  CHECK(p.check("SELECT id, a FROM t ORDER BY a, id DESC", {{1}, {0, true}}) == "");
  CHECK(p.check("SELECT id, s FROM t ORDER BY s DESC, id", {{1, true}, {0}}) == "");
  CHECK(p.check("SELECT id, f, d FROM t ORDER BY f DESC, 1", {{1, true}, {0}}) == "");
  CHECK(p.check("SELECT id FROM t ORDER BY d * -1, id") == "");
  CHECK(p.check("SELECT id FROM t ORDER BY a DESC, id LIMIT 17", {}) == "");
  CHECK(p.check("SELECT id FROM t ORDER BY s, id LIMIT 25 OFFSET 990", {{0}}) == "");
  CHECK(p.check("SELECT id FROM t ORDER BY id LIMIT 5 OFFSET 2000") == "");
  CHECK(p.check("SELECT id FROM t ORDER BY id LIMIT 0") == "");
  CHECK(p.check("SELECT id FROM t ORDER BY id OFFSET 998", {{0}}) == "");
  CHECK(p.check("SELECT a, count(*) AS n FROM t GROUP BY a ORDER BY sum(d), a LIMIT 3") == "");
  CHECK(p.check("SELECT id FROM t ORDER BY a NULLS FIRST, id LIMIT 3", {{0}}) == "");
  CHECK(p.check("SELECT id FROM t ORDER BY id LIMIT 9223372036854775807 OFFSET 990", {{0}}) == "");
}

TEST_CASE("sql: ties under LIMIT do not depend on the batch size") {
  Sample p;
  std::vector<std::string> seen;
  for (uint32_t batch : {1u, 7u, 100u, 2048u}) {
    p.config.batch_size = batch;
    std::string all;
    for (const char* sql : {"SELECT b, id FROM t ORDER BY b LIMIT 300", "SELECT s, id FROM t LIMIT 10"}) {
      for (const auto& r : p.engine.query(sql, p.config).rows) all += r[0].to_string() + "," + r[1].to_string() + ";";
    }
    seen.push_back(all);
  }
  for (const auto& s : seen) CHECK(s == seen[0]);
}

TEST_CASE("sql: decimals compare exactly") {
  Pair p;
  p.table("t", "SELECT -0.0037::DECIMAL(38,4) AS a, -0.003663::DECIMAL(18,6) AS b, -0.0037::DECIMAL(18,6) AS c");
  CHECK(p.engine.query("SELECT a = b, a = c FROM t").rows[0][0].to_string() == "false");
  CHECK(p.engine.query("SELECT a = b, a = c FROM t").rows[0][1].to_string() == "true");
}

TEST_CASE("sql: errors") {
  Sample p;
  for (const char* sql : {"SELEC 1", "", "SELECT 1; SELECT 2", "SELECT nope FROM t", "SELECT id FROM nope", "SELECT id FROM t, u",
                          "SELECT a, id FROM t GROUP BY a", "SELECT sum(s) FROM t", "SELECT s + 1 FROM t", "SELECT id FROM t WHERE id",
                          "SELECT id FROM t WHERE s = 1", "SELECT id FROM t WHERE sum(id) > 1", "SELECT id FROM t, t",
                          "SELECT id FROM t ORDER BY 2", "SELECT id FROM t LIMIT -1", "SELECT x.id FROM t", "SELECT DATE '1995-02-30' FROM t",
                          "SELECT sum(sum(id)) FROM t", "SELECT id FROM t WHERE id IN (SELECT id, a FROM u)",
                          "SELECT DISTINCT a FROM t ORDER BY b"}) {
    CAPTURE(sql);
    CHECK(p.error(sql) == ErrorKind::InvalidSql);
  }
  for (const char* sql :
       {"INSERT INTO t VALUES (1)", "SELECT 1", "SELECT id FROM t UNION SELECT id FROM u", "WITH x AS (SELECT 1) SELECT * FROM t",
        "SELECT row_number() OVER () FROM t", "SELECT count(DISTINCT a) FROM t", "SELECT upper(s) FROM t", "SELECT id FROM (SELECT * FROM t) x",
        "SELECT t.id FROM t FULL JOIN u ON t.id = u.id", "SELECT t.id FROM t LEFT JOIN u ON t.id < u.id", "SELECT id FROM t WHERE id NOT IN (SELECT id FROM u)",
        "SELECT CASE WHEN a = 1 THEN 1 END FROM t", "SELECT id FROM t WHERE s LIKE 'n%'", "SELECT * FROM t JOIN u USING (id)"}) {
    CAPTURE(sql);
    CHECK(p.error(sql) == ErrorKind::Unsupported);
  }
  CHECK(p.error("SELECT id + 9223372036854775807 FROM t") == ErrorKind::Execution);
  p.config.batch_size = 0;
  CHECK(p.error("SELECT id FROM t") == ErrorKind::InvalidSql);
}

TEST_CASE("sql: explain analyze") {
  Sample p;
  const auto rows_of = [&](const std::string& sql) { return std::to_string(p.db.query(sql).size()); };
  std::string text;
  for (const auto& row : p.engine.query("EXPLAIN ANALYZE SELECT s, count(*) FROM t WHERE id < 9 GROUP BY s ORDER BY s").rows) text += row[0].s + "\n";
  CAPTURE(text);
  const std::string groups = rows_of("SELECT DISTINCT s FROM t WHERE id < 9");
  for (const std::string& part : std::vector<std::string>{"Sort by s  (~", "Aggregate s", "[rows " + groups + ", time ", "[rows " + rows_of("SELECT 1 FROM t WHERE id < 9") + ", time ",
                                  "[rows " + rows_of("SELECT 1 FROM t") + ", time ", "peak memory ", "spilled 0 B", "row groups "}) {
    CHECK_MESSAGE(text.find(part) != std::string::npos, part);
  }
  CHECK(p.error("EXPLAIN (ANALYZE, BUFFERS) SELECT 1 FROM t") == ErrorKind::Unsupported);
}

TEST_CASE("sql: progress is reported") {
  Sample p;
  int calls = 0;
  p.config.on_progress = [&](const Progress& at) { calls += at.seconds >= 0; };
  p.engine.query("SELECT count(*) FROM t", p.config);
  CHECK(calls > 0);
}

TEST_CASE("sql: explain") {
  Sample p;
  const auto r = p.engine.query("EXPLAIN SELECT t.s, count(*) AS n FROM t JOIN u ON t.a = u.a WHERE t.id < 9 GROUP BY t.s ORDER BY n DESC LIMIT 3");
  std::string text;
  for (const auto& row : r.rows) text += row[0].s + "\n";
  CAPTURE(text);
  size_t at = 0;
  for (const char* part : {"Top 3 by n DESC", "\n  Project s, count(*)", "\n    Aggregate s, count(*)", "id < 9", "Join a = a", "Scan t [", "Scan u ["}) {
    at = text.find(part);
    CHECK_MESSAGE(at != std::string::npos, part);
  }
}
