// SQL text to logical plan: libpg_query parses, the binder resolves names and
// types and rejects what the engine does not support.
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "plan/logical.h"

namespace cq {

struct BoundStatement {
  PlanPtr plan;
  bool explain = false;
  bool analyze = false;  // EXPLAIN ANALYZE: run the query, too
};

using TableLookup = std::function<std::shared_ptr<const ParquetTable>(const std::string&)>;

BoundStatement bind_sql(const std::string& sql, const TableLookup& tables);

}  // namespace cq
