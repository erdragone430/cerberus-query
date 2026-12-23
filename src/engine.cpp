#include "cerberus/engine.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <thread>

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
  if (config.memory_limit > MemoryManager::kUnlimited) throw Error(ErrorKind::InvalidSql, "memory limit too large");
  if (config.threads > 1024) throw Error(ErrorKind::InvalidSql, "at most 1024 threads are supported");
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
  const auto print_plan = [&](bool analyze) {
    result.columns = {{"plan", {TypeId::Varchar}}};
    for (auto& line : explain(*plan, analyze)) on_row({Value::varchar(std::move(line))});
  };
  if (statement.explain && !statement.analyze) {
    print_plan(false);
    return result;
  }
  for (const auto& f : plan->fields) result.columns.push_back({f.name, f.type});

  const uint32_t threads = config.threads == 0 ? std::max(1u, std::thread::hardware_concurrency()) : config.threads;
  MemoryManager memory(config.memory_limit == 0 ? MemoryManager::kUnlimited : config.memory_limit);
  memory.refuse_nth_reservation(config.faults.refuse_reservation);
  try {
    QueryContext context(memory, config.batch_size, config.spill_directory, config.faults, threads);
    context.measure_time = statement.analyze;
    auto pipelines = build_pipelines(*plan, context, statement.analyze ? [](const std::vector<Value>&) {} : on_row);
    {
      std::jthread sampler;
      if (config.on_progress) {
        sampler = std::jthread([&](std::stop_token stop) {
          do {  // at least once, however short the query
            const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
            config.on_progress({elapsed.count(), memory.used(), context.spill.bytes_written()});
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
          } while (!stop.stop_requested());
        });
      }
      run_pipelines(pipelines, context);
    }
    result.spilled_bytes = context.spill.bytes_written();
    result.minimum_memory = context.minimum_memory;
    result.threads = context.threads;
    if (statement.analyze) print_plan(true);
  } catch (...) {
    if (memory.used() != 0) throw Error(ErrorKind::Internal, "memory accounting leak after an error");
    throw;
  }
  if (memory.used() != 0) throw Error(ErrorKind::Internal, "memory accounting leak");
  result.peak_memory = memory.peak();
  result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return result;
}

}  // namespace cq
