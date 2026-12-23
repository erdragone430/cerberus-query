#include "cerberus/engine.h"

#include <algorithm>
#include <chrono>
#include <filesystem>

#include "optimizer/optimizer.h"
#include "plan/physical.h"
#include "sql/binder.h"

namespace cq {

Engine::Engine() = default;
Engine::~Engine() = default;

void Engine::register_table(const std::string& name, const std::string& parquet_path) {
  tables_[name] = std::make_shared<ParquetTable>(parquet_path);
}

size_t Engine::register_directory(const std::string& directory) {
  size_t n = 0;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
    if (entry.path().extension() != ".parquet") continue;
    register_table(entry.path().stem().string(), entry.path().string());
    ++n;
  }
  if (ec) throw Error(ErrorKind::Io, "cannot read directory '" + directory + "': " + ec.message());
  return n;
}

QueryResult Engine::query(const std::string& sql, const QueryConfig& config, RowCallback on_row) const {
  if (config.batch_size == 0 || config.batch_size > (1u << 20)) {
    throw Error(ErrorKind::InvalidSql, "batch size must be between 1 and 1048576");
  }
  const auto start = std::chrono::steady_clock::now();
  QueryResult result;
  if (!on_row) on_row = [&](const std::vector<Value>& row) { result.rows.push_back(row); };

  BoundStatement statement = bind_sql(sql, [&](const std::string& name) {
    const auto t = tables_.find(name);
    return t == tables_.end() ? nullptr : t->second;
  });
  PlanPtr plan = optimize(std::move(statement.plan), config.rules);
  if (statement.explain) {
    result.columns = {{"plan", {TypeId::Varchar}}};
    for (auto& line : explain(*plan)) on_row({Value::varchar(std::move(line))});
    return result;
  }
  for (const auto& f : plan->fields) result.columns.push_back({f.name, f.type});

  MemoryManager memory;
  {
    QueryContext context(memory, config.batch_size);
    auto pipelines = build_pipelines(*plan, context, std::move(on_row));
    for (auto& p : pipelines) {
      run_pipeline(p, context);
      p.operators.clear();
    }
  }
  if (memory.used() != 0) throw Error(ErrorKind::Internal, "memory accounting leak");
  result.peak_memory = memory.peak();
  result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return result;
}

}  // namespace cq
