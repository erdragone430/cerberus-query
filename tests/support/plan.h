// Helpers for tests that build plans by hand.
#pragma once
#include <doctest.h>

#include <filesystem>
#include <functional>

#include "exec/aggregate.h"
#include "exec/basic_operators.h"
#include "exec/scan.h"
#include "support/reference.h"

namespace cq::test {

// A fresh directory, removed with everything in it.
struct TempDir {
  TempDir() {
    std::string name = (std::filesystem::temp_directory_path() / "cq-test-XXXXXX").string();
    REQUIRE(mkdtemp(name.data()) != nullptr);
    path = name;
  }
  ~TempDir() { std::filesystem::remove_all(path); }
  std::string file(const std::string& name) const { return (path / name).string(); }
  std::filesystem::path path;
};

// Collects a result and checks that nothing is left in the budget.
struct Run {
  explicit Run(uint32_t batch_size = 2048, size_t limit = MemoryManager::kUnlimited)
      : memory(limit), context(memory, batch_size) {}
  ~Run() { CHECK(memory.used() == 0); }

  OperatorPtr result() {
    return std::make_unique<ResultOperator>(context, [this](const std::vector<Value>& row) { rows.push_back(row); });
  }
  template <class... Ops>
  void pipeline(Ops... ops) {
    std::vector<Pipeline> p(1);
    (p[0].operators.push_back(std::move(ops)), ...);
    run_pipelines(p, context);
  }

  MemoryManager memory;
  QueryContext context;
  ref::Rows rows;
};

inline std::string tpch(const std::string& table) {
  return std::string(CQ_SOURCE_DIR) + "/data/tpch-sf0.01/" + table + ".parquet";
}

inline ErrorKind error_kind(const std::function<void()>& f) {
  try {
    f();
  } catch (const Error& e) {
    return e.kind;
  }
  FAIL("expected an error");
  return ErrorKind::Internal;
}

}  // namespace cq::test
