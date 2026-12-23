// One fuzz case: tables, a query and the settings to run it under. Everything
// follows from a 64-bit seed; the structure is kept so that it can be shrunk.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cerberus/engine.h"

namespace cq::fuzz {

// splitmix64 with hand-written distributions: the standard ones differ
// between library versions, which would break replaying old seeds.
class Random {
 public:
  explicit Random(uint64_t seed) : state_(seed) {}
  uint64_t next() {
    uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  uint64_t below(uint64_t n) { return next() % n; }
  int64_t between(int64_t lo, int64_t hi) { return lo + static_cast<int64_t>(below(static_cast<uint64_t>(hi - lo) + 1)); }
  bool chance(int percent) { return below(100) < static_cast<uint64_t>(percent); }
  double unit() { return static_cast<double>(next() >> 11) * 0x1.0p-53; }
  template <class T>
  const T& pick(const std::vector<T>& v) { return v[below(v.size())]; }

 private:
  uint64_t state_;
};

struct Column {
  std::string name;
  Type type;
};

struct Table {
  std::string name;
  std::vector<Column> columns;
  std::vector<std::vector<Value>> rows;
  std::string copy_options;  // Parquet row group size, compression, version
};

// A typed SQL expression. `text` is a pattern in which $0, $1... stand for the
// arguments.
struct Expression {
  std::string text;
  Type type;
  std::vector<Expression> args;
  bool inexact = false;  // floating point whose last bits depend on evaluation order

  std::string sql() const;
  bool mentions(const std::string& alias) const;
  bool any_inexact() const;
};

struct Source {
  size_t table;
  std::string alias;
  enum Kind { Comma, Inner, Left } kind = Comma;
  std::vector<Expression> on;
};

struct Query {
  std::vector<Source> from;
  std::vector<Expression> where;
  // expression IN (SELECT column FROM table [WHERE ...])
  struct InSubquery {
    Expression value;
    size_t table;
    std::string column;
    std::vector<Expression> where;
  };
  std::optional<InSubquery> in;
  std::vector<Expression> select;
  size_t groups = 0;  // the first items are the GROUP BY keys
  bool grouped = false;
  std::vector<Expression> having;
  bool distinct = false;
  struct Order {
    size_t item;
    bool descending;
    bool nulls_first;
  };
  std::vector<Order> order;
  std::optional<uint64_t> limit;
  uint64_t offset = 0;
};

struct Case {
  std::vector<Table> tables;
  Query query;
  std::vector<QueryConfig> configs;
  // Per configuration: memory limit as a multiple of the least the query
  // accepts, 0: as configured. Empty once a failure fixed the limit.
  std::vector<double> headroom;

  std::string sql() const;
  std::string from_where() const;
  // The first `sources` FROM items joined on their equalities only: how large
  // an intermediate result can get, whatever the filters do.
  std::string join_prefix(size_t sources) const;
  uint64_t cross_product() const;  // rows of all FROM items multiplied
  std::string create_sql() const;  // CREATE TABLE statements
  std::string insert_sql() const;

 private:
  std::string from(size_t sources, bool keys_only = false) const;
};

Case generate(uint64_t seed);
std::string to_string(const QueryConfig& config);
QueryConfig parse_config(const std::string& text);  // the reverse

}  // namespace cq::fuzz
