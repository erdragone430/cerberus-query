// Runs a case on DuckDB and on the engine, and shrinks it if they disagree.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "case.h"
#include "support/reference.h"

namespace cq::fuzz {

struct Totals {
  uint64_t cases = 0;
  uint64_t runs = 0;             // engine executions compared with DuckDB
  uint64_t nonempty = 0;         // of these, with at least one result row
  uint64_t skipped = 0;          // cases DuckDB rejects (overflow) or that are too large
  uint64_t engine_overflow = 0;  // runs both sides end in a numeric error, or ours alone
  uint64_t lost_limits = 0;      // cases where DuckDB ignored a LIMIT, so that its plain plan was asked
  uint64_t lost_limits_unchecked = 0;  // of these, cases where that plan failed: nothing was compared
  uint64_t limited = 0;          // runs with a memory limit
  uint64_t spilled = 0;          // runs that wrote to disk and completed
  uint64_t out_of_memory = 0;    // runs that ended in a clean out-of-memory error
  uint64_t io_errors = 0;        // runs that ended in an injected I/O error
};

struct Failure {
  std::string kind;     // stable while shrinking: "mismatch", "error: ..."
  std::string message;
  QueryConfig config;
};

class Runner {
 public:
  explicit Runner(std::string directory) : directory_(std::move(directory)) { db_.run("SET threads = 1"); }

  // The first configuration that fails, if any.
  std::optional<Failure> run(const Case& c, Totals& totals);
  // The same for a script written by to_script().
  std::optional<Failure> replay(const std::string& script, Totals& totals);
  // Greedily removes parts of the query, rows and settings while the case
  // keeps failing in the same way.
  Case shrink(Case c, const Failure& failure, double max_seconds);

 private:
  // Runs the query on the tables now in DuckDB under each configuration.
  std::optional<Failure> check(const std::vector<std::pair<std::string, std::string>>& copy_options, const std::string& sql,
                               const std::vector<ref::OrderKey>& order, const std::vector<QueryConfig>& configs, const std::vector<double>& headroom, Totals& totals);

  std::string directory_;
  ref::DuckDb db_;  // starting one takes longer than most cases
};

// A self-contained reproduction: setup, query and settings.
std::string to_script(const Case& c, const Failure& f, uint64_t seed);

}  // namespace cq::fuzz
