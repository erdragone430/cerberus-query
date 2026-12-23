// Logical plan to pipelines, and EXPLAIN.
#pragma once
#include <vector>

#include "exec/basic_operators.h"
#include "exec/operator.h"
#include "plan/logical.h"

namespace cq {

// Pipelines in execution order: whatever one reads, an earlier one produced.
// Fills in LogicalPlan::stats.
std::vector<Pipeline> build_pipelines(LogicalPlan& plan, QueryContext& context, RowCallback on_row);

// One line per operator, children indented; with `analyze`, also what the run
// measured.
std::vector<std::string> explain(const LogicalPlan& plan, bool analyze = false);

}  // namespace cq
