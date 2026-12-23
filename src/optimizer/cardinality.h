// Row count estimates from Parquet statistics.
#pragma once
#include <map>

#include "plan/logical.h"

namespace cq {

struct ColumnEstimate {
  double distinct = 1;
  double null_fraction = 0;
  bool has_range = false;  // numeric, scaled for decimals
  double low = 0;
  double high = 0;
};

struct Estimate {
  double rows = 0;
  std::map<int, ColumnEstimate> columns;
};

Estimate estimate(const LogicalPlan& plan);
Estimate estimate_filter(Estimate input, const std::vector<ExprPtr>& predicates);
Estimate estimate_join(const Estimate& left, const Estimate& right, JoinKind kind, const std::vector<ExprPtr>& left_keys,
                       const std::vector<ExprPtr>& right_keys);

}  // namespace cq
