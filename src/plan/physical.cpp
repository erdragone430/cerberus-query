#include "plan/physical.h"

#include <algorithm>
#include <cmath>

#include "exec/aggregate.h"
#include "exec/join.h"
#include "exec/scan.h"
#include "exec/sort.h"

namespace cq {
namespace {

ExprPtr to_positions(const ExprPtr& e, const LogicalPlan& input) {
  return map_columns(e, [&](int id) { return static_cast<int>(input.position(id)); });
}

class Builder {
 public:
  Builder(QueryContext& context, std::vector<Pipeline>& pipelines) : context_(context), pipelines_(pipelines) {}

  // Appends the operators that produce `plan` to `out`; pipelines they depend
  // on are finished first.
  void build(LogicalPlan& plan, Pipeline& out) {
    switch (plan.kind) {
      case PlanKind::Scan: {
        std::vector<ExprPtr> skip;
        for (const auto& p : plan.skip) {
          skip.push_back(map_columns(p, [&](int id) { return plan.table_columns[plan.position(id)]; }));
        }
        add(plan, out, std::make_unique<ScanOperator>(context_, plan.table, plan.table_columns, skip));
        return;
      }
      case PlanKind::Filter: {
        LogicalPlan& input = *plan.children[0];
        build(input, out);
        const ExprPtr p = plan.predicates.size() == 1 ? plan.predicates[0] : make_logic(ExprKind::And, plan.predicates);
        add(plan, out, std::make_unique<FilterOperator>(context_, to_positions(p, input)));
        return;
      }
      case PlanKind::Project: {
        LogicalPlan& input = *plan.children[0];
        build(input, out);
        std::vector<ExprPtr> exprs;
        for (const auto& e : plan.exprs) exprs.push_back(to_positions(e, input));
        add(plan, out, std::make_unique<ProjectOperator>(context_, std::move(exprs)));
        return;
      }
      case PlanKind::Aggregate: build_aggregate(plan, out); return;
      case PlanKind::Join: build_join(plan, out); return;
      case PlanKind::Sort: build_sort(plan, out); return;
      case PlanKind::JoinGroup: break;
    }
    throw Error(ErrorKind::Internal, "join group left in the plan");
  }

 private:
  static void add(LogicalPlan& plan, Pipeline& out, OperatorPtr op) {
    plan.stats.push_back(&op->stats);
    out.operators.push_back(std::move(op));
  }

  void build_aggregate(LogicalPlan& plan, Pipeline& out) {
    LogicalPlan& input = *plan.children[0];
    Pipeline p;
    build(input, p);
    std::vector<Type> key_types;
    std::vector<int> key_columns;
    for (int id : plan.groups) {
      key_columns.push_back(static_cast<int>(input.position(id)));
      key_types.push_back(input.fields[input.position(id)].type);
    }
    std::vector<AggSpec> specs;
    for (const auto& a : plan.aggregates) {
      specs.push_back({a.fn, a.arg_type, a.arg < 0 ? -1 : static_cast<int>(input.position(a.arg))});
    }
    auto state = std::make_shared<AggregateState>(std::move(key_types), std::move(key_columns), std::move(specs));
    add(plan, p, std::make_unique<AggregateSink>(context_, state));
    pipelines_.push_back(std::move(p));
    add(plan, out, std::make_unique<AggregateSource>(context_, state));
  }

  // Columns the join keys refer to; computed keys get a projection below.
  static std::vector<int> key_columns(PlanPtr& input, const std::vector<ExprPtr>& keys) {
    const bool computed = std::any_of(keys.begin(), keys.end(), [](auto& k) { return k->kind != ExprKind::Column; });
    std::vector<int> columns;
    if (!computed) {
      for (const auto& k : keys) columns.push_back(static_cast<int>(input->position(k->column)));
      return columns;
    }
    auto project = make_plan(PlanKind::Project);
    for (const auto& f : input->fields) {
      project->fields.push_back(f);
      project->exprs.push_back(make_column(f.id, f.type, f.name));
    }
    for (const auto& k : keys) {
      columns.push_back(static_cast<int>(project->fields.size()));
      project->fields.push_back({-1, k->type, k->to_string()});
      project->exprs.push_back(k);
    }
    project->children.push_back(std::move(input));
    input = std::move(project);
    return columns;
  }

  void build_join(LogicalPlan& plan, Pipeline& out) {
    const std::vector<int> probe_keys = key_columns(plan.children[0], plan.left_keys);
    const std::vector<int> build_keys = key_columns(plan.children[1], plan.right_keys);
    LogicalPlan& probe = *plan.children[0];
    LogicalPlan& build_side = *plan.children[1];
    Pipeline p;
    build(build_side, p);
    JoinSpec spec;
    spec.kind = plan.join;
    spec.probe_keys = probe_keys;
    spec.build_keys = build_keys;
    for (const auto& f : probe.fields) spec.probe_types.push_back(f.type);
    for (const auto& f : build_side.fields) spec.build_types.push_back(f.type);
    for (const auto& f : plan.fields) {
      if (probe.has_field(f.id)) spec.output.push_back({true, static_cast<int>(probe.position(f.id))});
      else spec.output.push_back({false, static_cast<int>(build_side.position(f.id))});
    }
    auto state = std::make_shared<JoinState>(std::move(spec));
    add(plan, p, std::make_unique<JoinBuild>(context_, state));
    pipelines_.push_back(std::move(p));
    build(probe, out);
    add(plan, out, std::make_unique<JoinProbe>(context_, state));
  }

  void build_sort(LogicalPlan& plan, Pipeline& out) {
    LogicalPlan& input = *plan.children[0];
    Pipeline p;
    build(input, p);
    std::vector<Type> types;
    for (const auto& f : input.fields) types.push_back(f.type);
    std::vector<SortColumn> keys;
    for (const auto& k : plan.sort_keys) keys.push_back({input.position(k.id), k.descending, k.nulls_first});
    auto state = std::make_shared<SortState>(std::move(types), std::move(keys), plan.limit, plan.offset);
    add(plan, p, std::make_unique<SortSink>(context_, state));
    pipelines_.push_back(std::move(p));
    add(plan, out, std::make_unique<SortSource>(context_, state));
  }

  QueryContext& context_;
  std::vector<Pipeline>& pipelines_;
};

std::string join_texts(const std::vector<ExprPtr>& exprs, const char* separator) {
  std::string s;
  for (size_t i = 0; i < exprs.size(); ++i) s += (i ? separator : "") + exprs[i]->to_string();
  return s;
}

std::string describe(const LogicalPlan& p) {
  std::string s;
  auto name_of = [&](int id) {
    for (const auto& c : p.children) {
      for (const auto& f : c->fields) {
        if (f.id == id) return f.name;
      }
    }
    return "#" + std::to_string(id);
  };
  switch (p.kind) {
    case PlanKind::Scan:
      s = "Scan " + p.table_name + " [";
      for (size_t i = 0; i < p.fields.size(); ++i) s += (i ? ", " : "") + p.fields[i].name;
      return s + "]";
    case PlanKind::Filter: return "Filter " + join_texts(p.predicates, " AND ");
    case PlanKind::Project: return "Project " + join_texts(p.exprs, ", ");
    case PlanKind::Join: {
      static const char* names[] = {"Join", "Left join", "Semi join"};
      s = names[static_cast<int>(p.join)];
      if (p.left_keys.empty()) return p.join == JoinKind::Inner ? "Cross product" : s;
      for (size_t i = 0; i < p.left_keys.size(); ++i) {
        s += (i ? " AND " : " ") + p.left_keys[i]->to_string() + " = " + p.right_keys[i]->to_string();
      }
      return s;
    }
    case PlanKind::Aggregate:
      s = "Aggregate";
      for (size_t i = 0; i < p.fields.size(); ++i) s += (i ? ", " : " ") + p.fields[i].name;
      return s;
    case PlanKind::Sort:
      s = p.limit ? "Top " + std::to_string(*p.limit) : "Sort";
      if (p.offset) s += " offset " + std::to_string(p.offset);
      for (size_t i = 0; i < p.sort_keys.size(); ++i) {
        s += (i ? ", " : " by ") + name_of(p.sort_keys[i].id) + (p.sort_keys[i].descending ? " DESC" : "");
      }
      return s;
    case PlanKind::JoinGroup: return "Join group";
  }
  return s;
}

std::string measured(const LogicalPlan& p) {
  uint64_t time = 0, spilled = 0;
  int64_t memory = 0;  // a node's operators run one after the other
  std::string groups;
  for (const OperatorStats* s : p.stats) {
    time += s->time_ns;
    spilled += s->spilled_bytes;
    memory = std::max<int64_t>(memory, s->peak_memory);
    if (s->row_groups > 0) {
      groups = ", row groups " + std::to_string(s->row_groups_read) + " of " + std::to_string(s->row_groups);
    }
  }
  char ms[32];
  std::snprintf(ms, sizeof ms, "%.2f ms", static_cast<double>(time) / 1e6);
  return "  [rows " + std::to_string(p.stats.back()->rows) + ", time " + ms + ", peak memory " +
         format_bytes(static_cast<uint64_t>(memory)) + ", spilled " + format_bytes(spilled) + groups + "]";
}

void explain(const LogicalPlan& p, int depth, bool analyze, std::vector<std::string>& out) {
  out.push_back(std::string(static_cast<size_t>(depth) * 2, ' ') + describe(p) + "  (~" +
                std::to_string(std::llround(p.estimated_rows)) + " rows)" + (analyze ? measured(p) : ""));
  for (const auto& c : p.children) explain(*c, depth + 1, analyze, out);
}

}  // namespace

std::vector<Pipeline> build_pipelines(LogicalPlan& plan, QueryContext& context, RowCallback on_row) {
  std::vector<Pipeline> pipelines;
  Pipeline last;
  Builder(context, pipelines).build(plan, last);
  last.operators.push_back(std::make_unique<ResultOperator>(context, std::move(on_row)));
  pipelines.push_back(std::move(last));
  return pipelines;
}

std::vector<std::string> explain(const LogicalPlan& plan, bool analyze) {
  std::vector<std::string> out;
  explain(plan, 0, analyze, out);
  return out;
}

}  // namespace cq
