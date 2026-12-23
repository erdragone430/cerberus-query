#include "optimizer/cardinality.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace cq {
namespace {

// Used where the statistics say nothing. The usual textbook guess.
constexpr double kUnknownSelectivity = 1.0 / 3;

std::optional<double> as_number(const Value& v) {
  if (v.null || v.type.id == TypeId::Varchar) return std::nullopt;
  if (v.type.id == TypeId::Double) return v.d;
  return static_cast<double>(v.i) / std::pow(10.0, v.type.id == TypeId::Decimal ? v.type.scale : 0);
}

ColumnEstimate estimate_column(const ParquetTable& table, int column) {
  ColumnEstimate e;
  const auto rows = static_cast<double>(table.num_rows());
  e.distinct = std::max(rows, 1.0);
  const Type type = table.columns()[static_cast<size_t>(column)].type;
  double nulls = 0, most_distinct = 0;
  bool all_distinct_known = table.num_row_groups() > 0, all_ranges_known = table.num_row_groups() > 0;
  for (int g = 0; g < table.num_row_groups(); ++g) {
    const ColumnStatistics s = table.statistics(g, column);
    nulls += static_cast<double>(std::max<int64_t>(s.null_count, 0));
    if (s.distinct_count >= 0) most_distinct = std::max(most_distinct, static_cast<double>(s.distinct_count));
    else all_distinct_known = false;
    const auto low = s.min ? as_number(*s.min) : std::nullopt;
    const auto high = s.max ? as_number(*s.max) : std::nullopt;
    if (!low || !high) {
      all_ranges_known &= s.null_count == table.row_group_rows(g);
      continue;
    }
    e.low = e.has_range ? std::min(e.low, *low) : *low;
    e.high = e.has_range ? std::max(e.high, *high) : *high;
    e.has_range = true;
  }
  e.has_range &= all_ranges_known;
  if (e.has_range && type.id != TypeId::Double) {
    const double steps = std::pow(10.0, type.id == TypeId::Decimal ? type.scale : 0);
    e.distinct = std::min(e.distinct, (e.high - e.low) * steps + 1);
  }
  // A dictionary much smaller than its row group has most likely seen every
  // value of the table.
  if (all_distinct_known && most_distinct * 10 < rows / table.num_row_groups()) e.distinct = std::min(e.distinct, most_distinct);
  e.distinct = std::max(e.distinct, 1.0);
  e.null_fraction = rows > 0 ? nulls / rows : 0;
  return e;
}

const ColumnEstimate* column_of(const Estimate& in, const Expr& e) {
  if (e.kind == ExprKind::Cast) return column_of(in, *e.args[0]);
  if (e.kind != ExprKind::Column) return nullptr;
  const auto it = in.columns.find(e.column);
  return it == in.columns.end() ? nullptr : &it->second;
}

double selectivity(const Estimate& in, const Expr& e) {
  switch (e.kind) {
    case ExprKind::Literal: return !e.literal.null && e.literal.i != 0 ? 1 : 0;
    case ExprKind::Not: return 1 - selectivity(in, *e.args[0]);
    case ExprKind::And: {
      double s = 1;
      for (const auto& a : e.args) s *= selectivity(in, *a);
      return s;
    }
    case ExprKind::Or: {
      double none = 1;
      for (const auto& a : e.args) none *= 1 - selectivity(in, *a);
      return 1 - none;
    }
    case ExprKind::IsNull: {
      const auto* c = column_of(in, *e.args[0]);
      return c ? c->null_fraction : kUnknownSelectivity;
    }
    case ExprKind::Compare: {
      const Expr *l = e.args[0].get(), *r = e.args[1].get();
      CompareOp op = e.compare;
      if (l->kind == ExprKind::Literal) {
        std::swap(l, r);
        op = flip(op);
      }
      const auto* c = column_of(in, *l);
      if (!c) return kUnknownSelectivity;
      const double valid = 1 - c->null_fraction;
      if (r->kind != ExprKind::Literal) {
        const auto* d = column_of(in, *r);
        if (op == CompareOp::Eq && d) return valid / std::max(c->distinct, d->distinct);
        return kUnknownSelectivity;
      }
      const auto v = as_number(r->literal);
      if (r->literal.null) return 0;
      if (op == CompareOp::Eq || op == CompareOp::Ne) {
        const bool outside = v && c->has_range && (*v < c->low || *v > c->high);
        const double equal = outside ? 0 : valid / c->distinct;
        return op == CompareOp::Eq ? equal : valid - equal;
      }
      if (!v || !c->has_range) return kUnknownSelectivity;
      const double below = c->high > c->low ? std::clamp((*v - c->low) / (c->high - c->low), 0.0, 1.0) : (*v > c->low ? 1.0 : 0.5);
      return valid * (op == CompareOp::Lt || op == CompareOp::Le ? below : 1 - below);
    }
    default: return kUnknownSelectivity;
  }
}

// Narrows the range of a column that a conjunct bounds, so that a second bound
// on it is estimated within what the first one left.
void apply_bound(Estimate& in, const Expr& e) {
  if (e.kind != ExprKind::Compare) return;
  const Expr *l = e.args[0].get(), *r = e.args[1].get();
  CompareOp op = e.compare;
  if (l->kind == ExprKind::Literal) {
    std::swap(l, r);
    op = flip(op);
  }
  if (l->kind != ExprKind::Column || r->kind != ExprKind::Literal) return;
  const auto it = in.columns.find(l->column);
  const auto v = as_number(r->literal);
  if (it == in.columns.end()) return;
  ColumnEstimate& c = it->second;
  c.null_fraction = 0;
  if (op == CompareOp::Eq) c.distinct = 1;
  if (!v || !c.has_range) return;
  const double width = c.high - c.low;
  if (op == CompareOp::Lt || op == CompareOp::Le || op == CompareOp::Eq) c.high = std::clamp(*v, c.low, c.high);
  if (op == CompareOp::Gt || op == CompareOp::Ge || op == CompareOp::Eq) c.low = std::clamp(*v, c.low, c.high);
  if (op != CompareOp::Eq && op != CompareOp::Ne && width > 0) c.distinct = std::max(1.0, c.distinct * (c.high - c.low) / width);
}

void cap_distinct(Estimate& e) {
  for (auto& [id, c] : e.columns) c.distinct = std::max(1.0, std::min(c.distinct, e.rows));
}

}  // namespace

Estimate estimate_filter(Estimate in, const std::vector<ExprPtr>& predicates) {
  for (const auto& p : predicates) {
    in.rows *= std::clamp(selectivity(in, *p), 0.0, 1.0);
    apply_bound(in, *p);
  }
  cap_distinct(in);
  return in;
}

Estimate estimate_join(const Estimate& l, const Estimate& r, JoinKind kind, const std::vector<ExprPtr>& left_keys,
                       const std::vector<ExprPtr>& right_keys) {
  Estimate out;
  // Keys of one join are rarely independent, so each further one counts less.
  std::vector<double> fractions;
  double match = 1;
  for (size_t k = 0; k < left_keys.size(); ++k) {
    const auto *a = column_of(l, *left_keys[k]), *b = column_of(r, *right_keys[k]);
    const double da = a ? a->distinct : l.rows, db = b ? b->distinct : r.rows;
    fractions.push_back(1 / std::max({da, db, 1.0}));
    match = std::min(match, db / std::max(da, 1.0));
  }
  std::sort(fractions.begin(), fractions.end());
  double fraction = 1, weight = 1;
  for (double f : fractions) {
    fraction *= std::pow(f, weight);
    weight /= 2;
  }
  out.rows = kind == JoinKind::Semi ? l.rows * match : l.rows * r.rows * fraction;
  if (kind == JoinKind::Left) out.rows = std::max(out.rows, l.rows);
  out.columns = l.columns;
  if (kind != JoinKind::Semi) out.columns.insert(r.columns.begin(), r.columns.end());
  cap_distinct(out);
  return out;
}

Estimate estimate(const LogicalPlan& plan) {
  switch (plan.kind) {
    case PlanKind::Scan: {
      Estimate e;
      e.rows = static_cast<double>(plan.table->num_rows());
      for (size_t i = 0; i < plan.fields.size(); ++i) e.columns[plan.fields[i].id] = estimate_column(*plan.table, plan.table_columns[i]);
      return e;
    }
    case PlanKind::Filter: return estimate_filter(estimate(*plan.children[0]), plan.predicates);
    case PlanKind::Join:
      return estimate_join(estimate(*plan.children[0]), estimate(*plan.children[1]), plan.join, plan.left_keys, plan.right_keys);
    case PlanKind::Project: {
      const Estimate in = estimate(*plan.children[0]);
      Estimate e;
      e.rows = in.rows;
      for (size_t i = 0; i < plan.fields.size(); ++i) {
        const auto* c = column_of(in, *plan.exprs[i]);
        e.columns[plan.fields[i].id] = c ? *c : ColumnEstimate{std::max(in.rows, 1.0)};
      }
      return e;
    }
    case PlanKind::Aggregate: {
      const Estimate in = estimate(*plan.children[0]);
      Estimate e;
      e.rows = 1;
      for (int g : plan.groups) {
        e.columns[g] = in.columns.at(g);
        e.rows = std::min(e.rows * in.columns.at(g).distinct, std::max(in.rows, 1.0));
      }
      for (size_t i = plan.groups.size(); i < plan.fields.size(); ++i) e.columns[plan.fields[i].id] = {std::max(e.rows, 1.0)};
      cap_distinct(e);
      return e;
    }
    case PlanKind::Sort: {
      Estimate e = estimate(*plan.children[0]);
      if (plan.limit) e.rows = std::min(e.rows, static_cast<double>(*plan.limit));
      cap_distinct(e);
      return e;
    }
    case PlanKind::JoinGroup: break;
  }
  return {};
}

}  // namespace cq
