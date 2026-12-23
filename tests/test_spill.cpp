// Bounded memory: the same answers under any limit, clean errors otherwise.
#include <algorithm>

#include "support/pair.h"

using namespace cq;
using namespace cq::test;

namespace {

struct Limited {
  int completed = 0;
  int out_of_memory = 0;
  uint64_t most_spilled = 0;
};

// Runs the query under each limit. Every run must agree with DuckDB or end in
// OutOfMemory, and stay within the limit either way.
Limited sweep(Pair& p, const std::string& sql, const std::vector<const char*>& limits, const std::vector<ref::OrderKey>& order = {}) {
  Limited out;
  const auto expected = p.db.query(sql);
  for (const auto& [batch, threads] : {std::pair{7u, 1u}, {2048u, 1u}, {2048u, 6u}}) {
    p.config.threads = threads;
    for (const std::string limit : limits) {
      CAPTURE(limit);
      CAPTURE(batch);
      CAPTURE(threads);
      p.config.batch_size = batch;
      p.config.memory_limit = parse_bytes(limit);
      try {
        const auto r = p.engine.query(sql, p.config);
        CHECK(ref::compare(r.rows, expected, order) == "");
        CHECK(r.peak_memory <= p.config.memory_limit);
        out.most_spilled = std::max(out.most_spilled, r.spilled_bytes);
        ++out.completed;
      } catch (const Error& e) {
        CHECK_MESSAGE(e.kind == ErrorKind::OutOfMemory, std::string(e.what()));
        ++out.out_of_memory;
      }
    }
  }
  p.config.memory_limit = 0;
  return out;
}

const std::vector<const char*> kLimits = {"64MB", "4MB", "2MB", "1MB", "700KB", "500KB"};

}  // namespace

// One test case per query, so that they run in parallel.
static void aggregate(const std::string& sql, uint64_t min_spilled) {
  Pair p;
  p.table("t", "SELECT (i * 7919) % 50000 AS k, i AS v, 'text ' || (i * 31 % 1000) AS s, i % 300 AS g, (i % 977)::DECIMAL(9,2) AS d FROM range(100000) r(i)",
          ", ROW_GROUP_SIZE 10000");
  const Limited r = sweep(p, sql, kLimits);
  CHECK(r.completed >= 8);
  CHECK(r.most_spilled >= min_spilled);
}
TEST_CASE("spill: aggregation, all functions") {
  aggregate("SELECT k, count(*), sum(v), avg(d), min(v), max(d) FROM t GROUP BY k", 1'500'000);
}
TEST_CASE("spill: aggregation, string states") { aggregate("SELECT g, min(s), max(s) FROM t GROUP BY g", 0); }
TEST_CASE("spill: aggregation, string keys") { aggregate("SELECT s, k, min(s) FROM t GROUP BY s, k", 1'500'000); }
TEST_CASE("spill: aggregation, DISTINCT") { aggregate("SELECT DISTINCT v FROM t", 1'500'000); }
TEST_CASE("spill: aggregation, one group") { aggregate("SELECT count(*), sum(v) FROM t", 0); }

TEST_CASE("spill: strings that grow under MIN and MAX") {
  Pair p;
  p.table("t", "SELECT i % 500 AS k, repeat(chr(97 + (i // 500)::INTEGER), 1 + (i // 500)::INTEGER * 150) AS s FROM range(5000) r(i)", ", ROW_GROUP_SIZE 2048");
  const Limited r = sweep(p, "SELECT k, max(s), min(s) FROM t GROUP BY k", {"64MB", "8MB", "4MB", "2MB"});
  CHECK(r.completed >= 6);
  CHECK(r.most_spilled > 0);
}

static void join(const std::string& sql) {
  Pair p;
  p.table("a", "SELECT CASE WHEN i % 11 > 0 THEN (i * 31) % 30000 END AS k, i AS v, 'a' || i AS s FROM range(60000) r(i)", ", ROW_GROUP_SIZE 10000");
  p.table("b", "SELECT CASE WHEN i % 13 > 0 THEN (i * 17) % 40000 END AS k, i AS w, 'some longer text ' || i AS t FROM range(50000) r(i)",
          ", ROW_GROUP_SIZE 10000");
  p.config.rules.join_order = false;  // keep b on the build side
  const Limited r = sweep(p, sql, kLimits);
  CHECK(r.completed >= 6);
  CHECK(r.most_spilled > 1'000'000);
}
TEST_CASE("spill: join, inner") { join("SELECT v, w, s, t FROM a JOIN b ON a.k = b.k"); }
TEST_CASE("spill: join, left") { join("SELECT v, s, t FROM a LEFT JOIN b ON a.k = b.k"); }
TEST_CASE("spill: join, semi") { join("SELECT v, s FROM a WHERE k IN (SELECT k FROM b)"); }

// All build rows share a key, so no partitioning can make them fit.
static void huge_key(const std::string& sql) {
  Pair p;
  p.table("a", "SELECT CASE WHEN i % 5 = 0 THEN 1 ELSE i + 100 END AS k, i AS v FROM range(40) r(i)");
  p.table("b", "SELECT 1 AS k, i AS w, 'padding padding padding ' || i AS t FROM range(12000) r(i)", ", ROW_GROUP_SIZE 3000");
  p.config.rules.join_order = false;
  const Limited r = sweep(p, sql, kLimits);
  CHECK(r.completed >= 6);
  CHECK(r.most_spilled > 100'000);
}
TEST_CASE("spill: one huge key, inner") { huge_key("SELECT v, w, t FROM a JOIN b ON a.k = b.k"); }
TEST_CASE("spill: one huge key, left") { huge_key("SELECT v, w, t FROM a LEFT JOIN b ON a.k = b.k"); }
TEST_CASE("spill: one huge key, semi") { huge_key("SELECT v FROM a WHERE k IN (SELECT k FROM b)"); }
TEST_CASE("spill: one huge key, cross product") { huge_key("SELECT v, w, t FROM a, b WHERE v < 3"); }

static void sort(const std::string& sql, const std::vector<ref::OrderKey>& order) {
  Pair p;
  p.table("t", "SELECT CASE WHEN i % 17 > 0 THEN (i * 7919) % 100003 END AS k, 'text ' || (i * 31 % 5000) AS s, i AS v FROM range(100000) r(i)",
          ", ROW_GROUP_SIZE 10000");
  const Limited r = sweep(p, sql, kLimits, order);
  CHECK(r.completed >= 8);
  CHECK(r.most_spilled > 1'000'000);
}
TEST_CASE("spill: sort, number first") { sort("SELECT * FROM t ORDER BY k, v", {{0}, {2}}); }
TEST_CASE("spill: sort, string first") { sort("SELECT * FROM t ORDER BY s DESC, v", {{1, true}, {2}}); }
TEST_CASE("spill: sort, top-N larger than memory") {
  sort("SELECT * FROM t ORDER BY k DESC NULLS LAST, v LIMIT 30000 OFFSET 20000", {{0, true}, {2}});
}

TEST_CASE("spill: long strings at the stated minimum") {
  // Each row of a batch starts a group and then needs more room for its string.
  Pair p;
  p.table("t", "SELECT i % 700 AS k, repeat(chr(97 + (i % 26)::INTEGER), 1000) || i AS s FROM range(3000) r(i)", ", ROW_GROUP_SIZE 2048");
  const std::string sql = "SELECT k, s, max(s) FROM t GROUP BY k, s";
  p.config.memory_limit = p.engine.query(sql, p.config).minimum_memory;
  CHECK(ref::compare(p.engine.query(sql, p.config).rows, p.db.query(sql)) == "");
}

TEST_CASE("spill: limit too small") {
  Pair p;
  p.tpch_tables();
  p.config.memory_limit = 1000;
  try {
    p.engine.query("SELECT count(*) FROM lineitem GROUP BY l_orderkey", p.config);
    FAIL("expected an error");
  } catch (const Error& e) {
    CHECK(e.kind == ErrorKind::OutOfMemory);
    CHECK(std::string(e.what()).find("needs at least") != std::string::npos);
  }
}

namespace {
// Aggregation, join and sort all spill in this query under these limits.
struct AllSpill : Pair {
  explicit AllSpill(int rows = 20000, const char* limit = "900KB") {
    const std::string n = std::to_string(rows), half = std::to_string(rows / 2);
    table("a", "SELECT (i * 31) % " + half + " AS k, i AS v FROM range(" + n + ") r(i)", ", ROW_GROUP_SIZE 5000");
    table("b", "SELECT i AS k, 'some text ' || i AS t FROM range(" + half + ") r(i)", ", ROW_GROUP_SIZE 5000");
    config.memory_limit = parse_bytes(limit);
    config.rules.join_order = false;
    config.spill_directory = spill.path.string();
    expected = db.query(sql);
  }
  bool no_files_left() const { return std::filesystem::is_empty(spill.path); }
  const std::string sql = "SELECT t, v, count(*) FROM a, b WHERE a.k = b.k GROUP BY t, v ORDER BY t, v";
  TempDir spill;
  ref::Rows expected;
};
}  // namespace

TEST_CASE("spill: no file left") {
  AllSpill p;
  // The file has no name even while the query runs, so killing the process
  // cannot leave it behind either.
  bool never_visible = true;
  uint64_t rows = 0;
  const auto r = p.engine.query(p.sql, p.config, [&](const auto&) {
    if (rows++ % 1000 == 0) never_visible &= p.no_files_left();
  });
  CHECK(r.spilled_bytes > 500'000);
  CHECK(rows == p.expected.size());
  CHECK(never_visible);
  CHECK(p.no_files_left());
  p.config.spill_directory = p.spill.file("missing");
  CHECK(p.error(p.sql) == ErrorKind::Io);
}

TEST_CASE("spill: failed writes") {
  AllSpill p;
  const uint64_t total = p.engine.query(p.sql, p.config).spilled_bytes;
  REQUIRE(total > 0);
  for (const bool disk_full : {false, true}) {
    for (int step = 0; step < 40; ++step) {
      p.config.faults.spill_fail_after = total * static_cast<uint64_t>(step) / 40;
      p.config.faults.disk_full = disk_full;
      CAPTURE(step);
      try {
        p.engine.query(p.sql, p.config);
        FAIL("expected an error");
      } catch (const Error& e) {
        CHECK(e.kind == ErrorKind::Io);
        CHECK(std::string(e.what()).find(disk_full ? "No space left" : "Input/output error") != std::string::npos);
      }
      CHECK(p.no_files_left());
    }
  }
}

static void refuse(uint64_t first, uint64_t last) {
  AllSpill p(4000, "300KB");
  REQUIRE(p.engine.query(p.sql, p.config).spilled_bytes > 100'000);
  int completed = 0, refused = 0;
  for (uint64_t n = first; n < last; n += n < 400 ? 1 : n / 12) {
    p.config.faults.refuse_reservation = n;
    CAPTURE(n);
    try {
      const auto r = p.engine.query(p.sql, p.config);
      CHECK(ref::compare(r.rows, p.expected) == "");
      ++completed;
    } catch (const Error& e) {
      CHECK_MESSAGE(e.kind == ErrorKind::OutOfMemory, std::string(e.what()));
      ++refused;
    }
  }
  CHECK(completed > 0);
  if (first == 1) CHECK(refused > 10);  // those the operators cannot do without
}
// Each reservation up to the 400th, then a sample. The last n are larger than
// the number of reservations, where nothing may change.
TEST_CASE("spill: reservations refused, 1 to 199") { refuse(1, 200); }
TEST_CASE("spill: reservations refused, 200 to 399") { refuse(200, 400); }
TEST_CASE("spill: reservations refused, sample above") { refuse(400, 100'000); }

// An error in one thread must stop the others and reach the caller, whatever
// they are doing at the time. Many rounds, since the interleaving varies.
TEST_CASE("threads: errors") {
  Pair p;
  p.table("t", "SELECT i % 5000 AS k, CASE WHEN i = 77777 THEN 9223372036854775807 ELSE i END AS v, 'text ' || i AS s FROM range(100000) r(i)",
          ", ROW_GROUP_SIZE 4096");
  p.config.threads = 6;
  SUBCASE("overflow in one row") {
    for (int round = 0; round < 30; ++round) CHECK(p.error("SELECT k, sum(v + 1), min(s) FROM t GROUP BY k") == ErrorKind::Execution);
  }
  SUBCASE("a thread that cannot be started") {
    for (uint32_t n = 1; n < 6; ++n) {
      p.config.faults.fail_thread = n;
      CHECK(p.error("SELECT k, count(*) FROM t GROUP BY k") == ErrorKind::Execution);
    }
  }
  SUBCASE("while spilling") {
    const std::string sql = "SELECT a.k, count(*), min(b.s), max(a.s) FROM t a JOIN t b ON a.s = b.s GROUP BY a.k ORDER BY 1, 3";
    const auto expected = p.db.query(sql);
    p.config.memory_limit = 6 << 20;
    const auto whole = p.engine.query(sql, p.config);
    CHECK(ref::compare(whole.rows, expected, {{0}, {2}}) == "");
    REQUIRE(whole.threads > 1);
    REQUIRE(whole.spilled_bytes > 1'000'000);
    for (int round = 0; round < 20; ++round) {
      CAPTURE(round);
      p.config.faults = {};
      p.config.faults.spill_fail_after = static_cast<uint64_t>(round) * 50'000;
      CHECK(p.error(sql) == ErrorKind::Io);
      p.config.faults = {};
      p.config.faults.refuse_reservation = static_cast<uint64_t>(1 + round * 61);
      try {
        const auto r = p.engine.query(sql, p.config);
        CHECK(ref::compare(r.rows, expected, {{0}, {2}}) == "");
      } catch (const Error& e) {
        CHECK_MESSAGE(e.kind == ErrorKind::OutOfMemory, std::string(e.what()));
      }
    }
  }
}
