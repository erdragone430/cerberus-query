// Logical optimization: turns join groups into trees of binary joins.
#pragma once
#include "plan/logical.h"

namespace cq {

PlanPtr optimize(PlanPtr plan);

}  // namespace cq
