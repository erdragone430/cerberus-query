#include "plan/logical.h"

namespace cq {

bool LogicalPlan::has_field(int id) const {
  for (const auto& f : fields) {
    if (f.id == id) return true;
  }
  return false;
}

size_t LogicalPlan::position(int id) const {
  for (size_t i = 0; i < fields.size(); ++i) {
    if (fields[i].id == id) return i;
  }
  throw Error(ErrorKind::Internal, "column #" + std::to_string(id) + " is missing from the plan");
}

PlanPtr make_plan(PlanKind kind, std::vector<PlanPtr> children) {
  auto p = std::make_unique<LogicalPlan>();
  p->kind = kind;
  p->children = std::move(children);
  return p;
}

PlanPtr make_filter(PlanPtr child, std::vector<ExprPtr> predicates) {
  if (predicates.empty()) return child;
  std::vector<PlanPtr> children;
  children.push_back(std::move(child));
  auto p = make_plan(PlanKind::Filter, std::move(children));
  p->fields = p->children[0]->fields;
  p->predicates = std::move(predicates);
  return p;
}

bool covers(const LogicalPlan& plan, const Expr& e) {
  bool all = true;
  for_each_column(e, [&](int id) { all = all && plan.has_field(id); });
  return all;
}

}  // namespace cq
