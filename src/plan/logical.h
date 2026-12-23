// Logical plan. Every column has a plan-wide id, so operators can be moved
// around without renumbering expressions.
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "exec/aggregate.h"
#include "plan/expr.h"
#include "storage/parquet_table.h"

namespace cq {

struct Field {
  int id;
  Type type;
  std::string name;
};

enum class PlanKind : uint8_t {
  Scan,
  Filter,
  Project,
  JoinGroup,  // relations and predicates in any order; the optimizer turns it into joins
  Join,
  Aggregate,
  Sort,       // with or without LIMIT
};

enum class JoinKind : uint8_t { Inner, Left, Semi };

struct SortKey {
  int id;
  bool descending = false;
  bool nulls_first = false;
};

struct AggCall {
  AggFn fn;
  int arg = -1;  // column id
  Type arg_type;
};

struct LogicalPlan;
using PlanPtr = std::unique_ptr<LogicalPlan>;

struct LogicalPlan {
  PlanKind kind;
  std::vector<PlanPtr> children;  // Join: probe side, build side
  std::vector<Field> fields;      // output columns

  // Scan
  std::shared_ptr<const ParquetTable> table;
  std::string table_name;
  std::vector<int> table_columns;  // parallel to fields
  std::vector<ExprPtr> skip;       // row groups that cannot satisfy all of these are not read
  // Filter, JoinGroup: a conjunction
  std::vector<ExprPtr> predicates;
  // Project: parallel to fields
  std::vector<ExprPtr> exprs;
  // Join: equal pairs. No keys: cross product
  JoinKind join = JoinKind::Inner;
  std::vector<ExprPtr> left_keys;
  std::vector<ExprPtr> right_keys;
  // Aggregate: fields are the groups, then the aggregates
  std::vector<int> groups;
  std::vector<AggCall> aggregates;
  // Sort
  std::vector<SortKey> sort_keys;
  std::optional<uint64_t> limit;
  uint64_t offset = 0;

  double estimated_rows = 0;
  std::vector<const OperatorStats*> stats;  // of the operators that run this node

  bool has_field(int id) const;
  size_t position(int id) const;  // throws Internal
};

PlanPtr make_plan(PlanKind kind, std::vector<PlanPtr> children = {});
PlanPtr make_filter(PlanPtr child, std::vector<ExprPtr> predicates);  // no predicates: returns child
// Whether every column of e is produced by the plan.
bool covers(const LogicalPlan& plan, const Expr& e);

}  // namespace cq
