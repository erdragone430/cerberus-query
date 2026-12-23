// Public API: register Parquet files, run SQL.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "cerberus/value.h"

namespace cq {

class ParquetTable;

// Each rule can be turned off. That changes the plan, never the result.
struct OptimizerRules {
  bool filter_pushdown = true;
  bool projection_pushdown = true;
  bool row_group_skipping = true;
  bool join_order = true;
};

// Failures on demand, for tests.
struct FaultInjection {
  uint64_t spill_fail_after = UINT64_MAX;  // spill writes fail beyond this many bytes
  bool disk_full = false;                  // ... with ENOSPC instead of EIO
  uint64_t refuse_reservation = 0;         // the nth memory reservation is refused, 0: none
  uint32_t fail_thread = 0;  // the nth additional thread of a pipeline cannot be started
};

// Where a running query stands.
struct Progress {
  double seconds = 0;
  uint64_t tracked_memory = 0;
  uint64_t spilled_bytes = 0;
};

struct QueryConfig {
  uint32_t threads = 0;        // at most; 0: one per hardware thread
  uint32_t batch_size = 2048;  // at most; small memory limits reduce both
  uint64_t memory_limit = 0;   // bytes, 0: unlimited
  std::string spill_directory;  // empty: the system's temporary directory
  std::function<void(const Progress&)> on_progress;  // called every 2 ms from a thread of its own; must not throw
  FaultInjection faults;
  OptimizerRules rules;
};

struct ResultColumn {
  std::string name;
  Type type;
};

struct QueryResult {
  std::vector<ResultColumn> columns;
  std::vector<std::vector<Value>> rows;  // empty when a callback was given
  double seconds = 0;                    // planning and execution
  uint64_t peak_memory = 0;              // tracked bytes
  uint64_t spilled_bytes = 0;            // written to temporary files
  uint32_t threads = 0;                  // used
  uint64_t minimum_memory = 0;           // the smallest limit this query accepts
};

using RowCallback = std::function<void(const std::vector<Value>&)>;

class Engine {
 public:
  Engine();
  ~Engine();

  void register_table(const std::string& name, const std::string& parquet_path);
  // Registers every *.parquet file under its file name. Returns their number.
  size_t register_directory(const std::string& directory);

  // Runs one SELECT or EXPLAIN SELECT. Throws cq::Error. Rows go to `on_row`
  // as they are produced, or into the result if it is empty.
  QueryResult query(const std::string& sql, const QueryConfig& config = {}, RowCallback on_row = {}) const;

 private:
  std::map<std::string, std::shared_ptr<const ParquetTable>> tables_;
};

}  // namespace cq
