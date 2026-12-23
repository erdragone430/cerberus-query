#include "optimizer/optimizer.h"

#include <algorithm>

namespace cq {
namespace {

// l = r with one side from each input. Fills in the pair in (left, right) order.
bool joins(const LogicalPlan& left, const LogicalPlan& right, const Expr& p, ExprPtr& l, ExprPtr& r) {
  if (p.kind != ExprKind::Compare || p.compare != CompareOp::Eq) return false;
  int columns = 0;
  for (const auto& side : p.args) {
    int n = 0;
    for_each_column(*side, [&](int) { ++n; });
    if (n == 0) return false;
    columns += n;
  }
  if (covers(left, *p.args[0]) && covers(right, *p.args[1])) {
    l = p.args[0];
    r = p.args[1];
    return true;
  }
  if (covers(left, *p.args[1]) && covers(right, *p.args[0])) {
    l = p.args[1];
    r = p.args[0];
    return true;
  }
  return false;
}

// Joins `right` to `left`, consuming every equality between them.
PlanPtr join_pair(PlanPtr left, PlanPtr right, std::vector<ExprPtr>& predicates) {
  auto join = make_plan(PlanKind::Join);
  std::erase_if(predicates, [&](const ExprPtr& p) {
    ExprPtr l, r;
    if (!joins(*left, *right, *p, l, r)) return false;
    join->left_keys.push_back(l);
    join->right_keys.push_back(r);
    return true;
  });
  join->fields = left->fields;
  join->fields.insert(join->fields.end(), right->fields.begin(), right->fields.end());
  join->children.push_back(std::move(left));
  join->children.push_back(std::move(right));
  return join;
}

PlanPtr plan_join_group(PlanPtr group) {
  std::vector<PlanPtr>& relations = group->children;
  std::vector<ExprPtr>& predicates = group->predicates;
  PlanPtr tree = std::move(relations[0]);
  relations.erase(relations.begin());
  while (!relations.empty()) {
    // The next relation in FROM order that is connected to the tree by an
    // equality; a cross product only if there is none.
    size_t next = 0;
    for (size_t i = 0; i < relations.size(); ++i) {
      const bool connected = std::any_of(predicates.begin(), predicates.end(), [&](const ExprPtr& p) {
        ExprPtr l, r;
        return joins(*tree, *relations[i], *p, l, r);
      });
      if (connected) {
        next = i;
        break;
      }
    }
    PlanPtr right = std::move(relations[next]);
    relations.erase(relations.begin() + static_cast<std::ptrdiff_t>(next));
    tree = join_pair(std::move(tree), std::move(right), predicates);
  }
  return make_filter(std::move(tree), std::move(predicates));
}

PlanPtr plan_joins(PlanPtr plan) {
  for (auto& c : plan->children) c = plan_joins(std::move(c));
  if (plan->kind == PlanKind::JoinGroup) return plan_join_group(std::move(plan));
  return plan;
}

}  // namespace

PlanPtr optimize(PlanPtr plan) { return plan_joins(std::move(plan)); }

}  // namespace cq
