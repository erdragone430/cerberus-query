// Logical optimization. Building joins from a join group is always done; each
// rule in OptimizerRules can be turned off without changing any result.
#pragma once
#include "cerberus/engine.h"
#include "plan/logical.h"

namespace cq {

PlanPtr optimize(PlanPtr plan, const OptimizerRules& rules);

}  // namespace cq
