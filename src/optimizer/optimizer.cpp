#include "optimizer/optimizer.h"

#include <algorithm>
#include <bit>
#include <functional>
#include <limits>
#include <set>

#include "optimizer/cardinality.h"

namespace cq {
namespace {

// Beyond this many relations, enumerating all join orders takes too long and
// the FROM order is kept.
constexpr size_t kMaxEnumerated = 10;

size_t num_columns(const Expr& e) {
  size_t n = 0;
  for_each_column(e, [&](int) { ++n; });
  return n;
}

// l = r with one side from each input. Fills in the pair in (left, right) order.
template <class Covers>
bool joins(const Expr& p, Covers left_covers, Covers right_covers, ExprPtr& l, ExprPtr& r) {
  if (p.kind != ExprKind::Compare || p.compare != CompareOp::Eq) return false;
  const auto &a = p.args[0], &b = p.args[1];
  if (num_columns(*a) == 0 || num_columns(*b) == 0) return false;
  if (left_covers(*a) && right_covers(*b)) {
    l = a;
    r = b;
    return true;
  }
  if (left_covers(*b) && right_covers(*a)) {
    l = b;
    r = a;
    return true;
  }
  return false;
}

bool joins(const LogicalPlan& left, const LogicalPlan& right, const Expr& p, ExprPtr& l, ExprPtr& r) {
  using Covers = std::function<bool(const Expr&)>;
  return joins<Covers>(p, [&](const Expr& e) { return covers(left, e); }, [&](const Expr& e) { return covers(right, e); }, l, r);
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

// Moves the predicates that `plan` can already answer into a filter on it.
PlanPtr apply_covered(PlanPtr plan, std::vector<ExprPtr>& predicates) {
  std::vector<ExprPtr> here;
  std::erase_if(predicates, [&](const ExprPtr& p) {
    if (!covers(*plan, *p)) return false;
    here.push_back(p);
    return true;
  });
  return make_filter(std::move(plan), std::move(here));
}

// Filter pushdown: as close to the scan as the semantics allow.
void push_filter(PlanPtr& plan, const ExprPtr& predicate) {
  // A filter on the preserved side of an outer or semi join can go below it.
  if (plan->kind == PlanKind::Join && plan->join != JoinKind::Inner && covers(*plan->children[0], *predicate)) {
    return push_filter(plan->children[0], predicate);
  }
  if (plan->kind == PlanKind::Filter) {
    if (plan->children[0]->kind == PlanKind::Scan) plan->predicates.push_back(predicate);
    else push_filter(plan->children[0], predicate);
    return;
  }
  if (plan->kind == PlanKind::Join && plan->join == JoinKind::Inner) {
    for (auto& c : plan->children) {
      if (covers(*c, *predicate)) return push_filter(c, predicate);
    }
  }
  plan = make_filter(std::move(plan), {predicate});
}

// Join order: exhaustive over all bushy trees, by estimated work.
class JoinOrder {
 public:
  JoinOrder(std::vector<PlanPtr>& relations, const std::vector<ExprPtr>& predicates) : relations_(relations), predicates_(predicates) {
    best_.resize(size_t{1} << relations.size());
    for (size_t i = 0; i < relations.size(); ++i) best_[size_t{1} << i] = {0, 0, estimate(*relations[i])};
    for (const auto& p : predicates) {
      needs_.push_back(0);
      sides_.push_back({0, 0});
      const bool equality = p->kind == ExprKind::Compare && p->compare == CompareOp::Eq;
      needs_.back() = relations_of(*p);
      if (equality) sides_.back() = {relations_of(*p->args[0]), relations_of(*p->args[1])};
    }
  }

  PlanPtr build(std::vector<ExprPtr>& predicates) {
    const size_t all = best_.size() - 1;
    for (size_t set = 1; set <= all; ++set) {
      if (std::popcount(set) > 1) solve(set);
    }
    return construct(all, predicates);
  }

 private:
  struct Entry {
    double cost = std::numeric_limits<double>::infinity();
    size_t probe = 0;  // the build side is the rest of the set
    Estimate result;
  };

  size_t relations_of(const Expr& e) const {
    size_t set = 0;
    for_each_column(e, [&](int id) {
      for (size_t i = 0; i < relations_.size(); ++i) {
        if (relations_[i]->has_field(id)) set |= size_t{1} << i;
      }
    });
    return set;
  }

  void solve(size_t set) {
    Entry& e = best_[set];
    double joined_rows = 0;
    for (const bool allow_cross : {false, true}) {
      for (size_t probe = (set - 1) & set; probe != 0; probe = (probe - 1) & set) {
        const size_t build = set & ~probe;
        std::vector<ExprPtr> l, r, other;
        for (size_t p = 0; p < predicates_.size(); ++p) {
          const auto [a, b] = sides_[p];
          if ((needs_[p] & ~set) != 0) continue;
          if (a && b && (a & ~probe) == 0 && (b & ~build) == 0) {
            l.push_back(predicates_[p]->args[0]);
            r.push_back(predicates_[p]->args[1]);
          } else if (a && b && (b & ~probe) == 0 && (a & ~build) == 0) {
            l.push_back(predicates_[p]->args[1]);
            r.push_back(predicates_[p]->args[0]);
          } else if ((needs_[p] & probe) != 0 && (needs_[p] & build) != 0) {
            other.push_back(predicates_[p]);
          }
        }
        if (l.empty() && !allow_cross) continue;
        const Entry &x = best_[probe], &y = best_[build];
        if (e.probe == 0) {
          // The size of a set does not depend on how it was joined.
          e.result = estimate_join(x.result, y.result, JoinKind::Inner, l, r);
          joined_rows = e.result.rows;
          e.result = estimate_filter(std::move(e.result), other);
        }
        // Inserting a row costs about twice as much as probing with one.
        const double cost = x.cost + y.cost + x.result.rows + 2 * y.result.rows + joined_rows;
        if (cost < e.cost) {
          e.cost = cost;
          e.probe = probe;
        }
      }
      if (e.probe != 0) return;
    }
  }

  PlanPtr construct(size_t set, std::vector<ExprPtr>& predicates) {
    if (std::popcount(set) == 1) return std::move(relations_[static_cast<size_t>(std::countr_zero(set))]);
    const size_t probe = best_[set].probe;
    PlanPtr left = construct(probe, predicates);
    PlanPtr right = construct(set & ~probe, predicates);
    return apply_covered(join_pair(std::move(left), std::move(right), predicates), predicates);
  }

  std::vector<PlanPtr>& relations_;
  const std::vector<ExprPtr>& predicates_;
  std::vector<Entry> best_;  // by set of relations
  std::vector<size_t> needs_;  // per predicate: the relations it mentions
  std::vector<std::pair<size_t, size_t>> sides_;
};

class Optimizer {
 public:
  explicit Optimizer(const OptimizerRules& rules) : rules_(rules) {}

  PlanPtr run(PlanPtr plan) {
    if (plan->kind == PlanKind::Join && plan->join == JoinKind::Semi && rules_.filter_pushdown) push_semi_join(plan);
    for (auto& c : plan->children) c = run(std::move(c));
    if (plan->kind == PlanKind::JoinGroup) return plan_group(std::move(plan));
    return plan;
  }

 private:
  // A semi join only filters its left input, so it can run on the one relation
  // of a join group that provides its key.
  static void push_semi_join(PlanPtr& plan) {
    PlanPtr* at = &plan->children[0];
    while ((*at)->kind == PlanKind::Join && (*at)->join == JoinKind::Semi) at = &(*at)->children[0];
    if ((*at)->kind != PlanKind::JoinGroup) return;
    for (auto& relation : (*at)->children) {
      if (!std::all_of(plan->left_keys.begin(), plan->left_keys.end(), [&](auto& k) { return covers(*relation, *k); })) continue;
      PlanPtr semi = std::move(plan);
      plan = std::move(semi->children[0]);
      semi->fields = relation->fields;
      semi->children[0] = std::move(relation);
      relation = std::move(semi);
      if (plan->kind == PlanKind::Join && plan->join == JoinKind::Semi) push_semi_join(plan);
      return;
    }
  }

  PlanPtr plan_group(PlanPtr group) {
    std::vector<PlanPtr>& relations = group->children;
    std::vector<ExprPtr>& predicates = group->predicates;
    if (rules_.filter_pushdown) {
      std::erase_if(predicates, [&](const ExprPtr& p) {
        if (num_columns(*p) == 0) return false;
        for (auto& r : relations) {
          if (!covers(*r, *p)) continue;
          push_filter(r, p);
          return true;
        }
        return false;
      });
    }
    PlanPtr tree;
    if (rules_.join_order && relations.size() > 1 && relations.size() <= kMaxEnumerated) {
      const std::vector<ExprPtr> all = predicates;
      if (rules_.filter_pushdown) {
        tree = JoinOrder(relations, all).build(predicates);
      } else {
        // Without pushdown, only equalities may be used inside the tree.
        std::vector<ExprPtr> equalities;
        std::erase_if(predicates, [&](const ExprPtr& p) {
          const bool between = p->kind == ExprKind::Compare && p->compare == CompareOp::Eq &&
                               std::none_of(relations.begin(), relations.end(), [&](auto& r) { return covers(*r, *p); });
          if (between) equalities.push_back(p);
          return between;
        });
        const std::vector<ExprPtr> copy = equalities;
        tree = JoinOrder(relations, copy).build(equalities);
        predicates.insert(predicates.end(), equalities.begin(), equalities.end());
      }
    } else {
      tree = in_from_order(relations, predicates);
    }
    return make_filter(std::move(tree), std::move(predicates));
  }

  PlanPtr in_from_order(std::vector<PlanPtr>& relations, std::vector<ExprPtr>& predicates) const {
    PlanPtr tree = std::move(relations[0]);
    relations.erase(relations.begin());
    while (!relations.empty()) {
      // The next relation that is connected to the tree by an equality; a
      // cross product only if there is none.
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
      if (rules_.filter_pushdown) tree = apply_covered(std::move(tree), predicates);
    }
    return tree;
  }

  const OptimizerRules& rules_;
};

// Projection pushdown: `needed` are the columns the parent reads.
void prune(LogicalPlan& plan, std::set<int> needed) {
  auto need = [&](const std::vector<ExprPtr>& exprs) {
    for (const auto& e : exprs) for_each_column(*e, [&](int id) { needed.insert(id); });
  };
  switch (plan.kind) {
    case PlanKind::Scan: {
      size_t kept = 0;
      for (size_t i = 0; i < plan.fields.size(); ++i) {
        if (!needed.contains(plan.fields[i].id)) continue;
        plan.fields[kept] = plan.fields[i];
        plan.table_columns[kept++] = plan.table_columns[i];
      }
      plan.fields.resize(kept);
      plan.table_columns.resize(kept);
      return;
    }
    case PlanKind::Filter:
      need(plan.predicates);
      prune(*plan.children[0], needed);
      plan.fields = plan.children[0]->fields;
      return;
    case PlanKind::Project: {
      size_t kept = 0;
      for (size_t i = 0; i < plan.fields.size(); ++i) {
        if (!needed.contains(plan.fields[i].id)) continue;
        plan.fields[kept] = plan.fields[i];
        plan.exprs[kept++] = plan.exprs[i];
      }
      plan.fields.resize(kept);
      plan.exprs.resize(kept);
      needed.clear();
      need(plan.exprs);
      prune(*plan.children[0], needed);
      return;
    }
    case PlanKind::Join:
      std::erase_if(plan.fields, [&](const Field& f) { return !needed.contains(f.id); });
      need(plan.left_keys);
      need(plan.right_keys);
      for (auto& c : plan.children) prune(*c, needed);
      return;
    case PlanKind::Aggregate:
      needed = std::set<int>(plan.groups.begin(), plan.groups.end());
      for (const auto& a : plan.aggregates) {
        if (a.arg >= 0) needed.insert(a.arg);
      }
      prune(*plan.children[0], needed);
      return;
    case PlanKind::Sort:
      // Every column takes part in breaking ties.
      needed.clear();
      for (const auto& f : plan.fields) needed.insert(f.id);
      prune(*plan.children[0], needed);
      return;
    case PlanKind::JoinGroup: return;
  }
}

void finish(LogicalPlan& plan, const OptimizerRules& rules) {
  if (rules.row_group_skipping && plan.kind == PlanKind::Filter && plan.children[0]->kind == PlanKind::Scan) {
    plan.children[0]->skip = plan.predicates;
  }
  plan.estimated_rows = estimate(plan).rows;
  for (auto& c : plan.children) finish(*c, rules);
}

}  // namespace

PlanPtr optimize(PlanPtr plan, const OptimizerRules& rules) {
  plan = Optimizer(rules).run(std::move(plan));
  if (rules.projection_pushdown) {
    std::set<int> all;
    for (const auto& f : plan->fields) all.insert(f.id);
    prune(*plan, all);
  }
  finish(*plan, rules);
  return plan;
}

}  // namespace cq
