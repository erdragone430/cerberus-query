// DuckDB as the reference engine, and the rules for comparing results with it.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "cerberus/value.h"

namespace cq::ref {

using Rows = std::vector<std::vector<Value>>;

class DuckDb {
 public:
  explicit DuckDb(const std::string& path = "");
  ~DuckDb();
  DuckDb(const DuckDb&) = delete;
  DuckDb& operator=(const DuckDb&) = delete;

  Rows query(const std::string& sql);  // throws std::runtime_error
  void run(const std::string& sql) { query(sql); }
  // Fast bulk insert into an existing table with matching column types.
  void append(const std::string& table, const Rows& rows);

 private:
  struct Handles;
  std::unique_ptr<Handles> handles_;
};

struct OrderKey {
  size_t column;
  bool descending = false;
};

// Compares as multisets: decimals, integers, dates and strings exactly,
// doubles with a relative tolerance. If `order` is given, `ours` must also be
// sorted by it (NULLs last). Returns an empty string or a description of the
// first difference.
std::string compare(const Rows& ours, const Rows& expected, const std::vector<OrderKey>& order = {});

}  // namespace cq::ref
