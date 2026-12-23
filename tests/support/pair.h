// The same tables in the engine and in DuckDB, and one call to compare them.
#pragma once
#include "cerberus/engine.h"
#include "support/plan.h"

namespace cq::test {

class Pair {
 public:
  void table(const std::string& name, const std::string& select, const std::string& options = "") {
    const std::string path = dir.file(name + ".parquet");
    db.run("COPY (" + select + ") TO '" + path + "' (FORMAT parquet" + options + ")");
    attach(name, path);
  }
  void attach(const std::string& name, const std::string& path) {
    db.run("CREATE OR REPLACE VIEW " + name + " AS SELECT * FROM '" + path + "'");
    engine.register_table(name, path);
  }
  void tpch_tables() {
    for (const char* t : {"customer", "lineitem", "nation", "orders", "region", "supplier"}) attach(t, tpch(t));
  }

  // Empty if the engine agrees with DuckDB at every batch size, with the
  // optimizer rules on and off.
  std::string check(const std::string& sql, const std::vector<ref::OrderKey>& order = {}) {
    const auto expected = db.query(sql);
    const OptimizerRules none{false, false, false, false};
    for (const auto& [batch, rules] : {std::pair{1u, OptimizerRules{}}, {7u, none}, {2048u, OptimizerRules{}}, {2048u, none}}) {
      config.batch_size = batch;
      config.rules = rules;
      const auto ours = engine.query(sql, config);
      const std::string d = ref::compare(ours.rows, expected, order);
      if (!d.empty()) return "batch size " + std::to_string(batch) + (rules.join_order ? "" : ", no rules") + ": " + d;
    }
    return "";
  }

  ErrorKind error(const std::string& sql) {
    return error_kind([&] { engine.query(sql, config); });
  }

  TempDir dir;
  ref::DuckDb db;
  Engine engine;
  QueryConfig config;
};

}  // namespace cq::test
