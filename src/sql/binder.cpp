#include "sql/binder.h"

#include <pg_query.h>
#include <pg_query.pb-c.h>

#include <algorithm>
#include <charconv>
#include <limits>

namespace cq {
namespace {

using Node = PgQuery__Node;

[[noreturn]] void invalid(const std::string& message) { throw Error(ErrorKind::InvalidSql, message); }
[[noreturn]] void unsupported(const std::string& what) {
  throw Error(ErrorKind::Unsupported, what + " is not supported");
}

std::string lower(std::string s) {
  for (char& c : s) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
  return s;
}

bool is(const Node* n, PgQuery__Node__NodeCase kind) { return n != nullptr && n->node_case == kind; }

std::string string_of(const Node* n) {
  if (!is(n, PG_QUERY__NODE__NODE_STRING)) unsupported("this name");
  return n->string->sval;
}

struct ScopeColumn {
  std::string table;
  std::string name;
  int id;
  Type type;
  std::string unsupported_type;
};
using Scope = std::vector<ScopeColumn>;

struct Interval {
  int months = 0;
  int days = 0;
};

Interval parse_interval(std::string text, int typmod_mask) {
  text = lower(text);
  long amount = 0;
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), amount);
  if (ec != std::errc() || amount < -120000 || amount > 120000) invalid("invalid interval '" + text + "'");
  std::string unit(end, static_cast<size_t>(text.data() + text.size() - end));
  std::erase(unit, ' ');
  if (!unit.empty() && unit.back() == 's') unit.pop_back();
  // INTERVAL '90' DAY carries the unit as a bit mask (PostgreSQL's datetime.h).
  if (unit.empty()) unit = typmod_mask == 1 << 1 ? "month" : typmod_mask == 1 << 2 ? "year" : typmod_mask == 1 << 3 ? "day" : "";
  const int n = static_cast<int>(amount);
  if (unit == "day") return {0, n};
  if (unit == "week") return {0, 7 * n};
  if (unit == "month" || unit == "mon") return {n, 0};
  if (unit == "year") return {12 * n, 0};
  unsupported("interval '" + text + "'");
}

int32_t add_interval(int32_t date, Interval by, int sign) {
  int y, m, d;
  civil_from_date(date, y, m, d);
  const int month = y * 12 + (m - 1) + sign * by.months;
  y = month / 12;
  m = month % 12 + 1;
  // The 31st plus one month is the last day of the next month.
  static const int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  if (month < 12 || y > 9999) invalid("date out of range");
  d = std::min(d, lengths[m - 1] + (m == 2 && leap));
  return date_from_civil(y, m, d) + sign * by.days;
}

ExprPtr number_literal(const std::string& text) {
  if (text.find_first_of("eE") != std::string::npos) return make_literal(Value::real(std::stod(text)));
  int128 v = 0;
  int digits = 0, scale = 0;
  bool fraction = false, negative = false;
  for (char c : text) {
    if (c == '-') negative = true;
    else if (c == '.') fraction = true;
    else if (c < '0' || c > '9') unsupported("number '" + text + "'");
    else {
      if (digits > 0 || c != '0') ++digits;
      if (digits > 38) unsupported("number with more than 38 digits");
      scale += fraction;
      v = v * 10 + (c - '0');
    }
  }
  if (scale > 38) unsupported("number with more than 38 digits");
  if (negative) v = -v;
  const bool fits = v >= std::numeric_limits<int64_t>::min() && v <= std::numeric_limits<int64_t>::max();
  if (!fraction && fits) return make_literal(Value::integer({TypeId::Int64}, v));
  return make_literal(Value::integer(Type::decimal(std::max({digits, scale, 1}), scale), v));
}

class Binder {
 public:
  explicit Binder(const TableLookup& tables) : tables_(tables) {}
  PlanPtr select(const PgQuery__SelectStmt& s);

 private:
  // Aggregates found while binding a SELECT with grouping.
  struct Aggregation {
    std::vector<ExprPtr> groups;
    std::vector<Field> group_fields;
    std::vector<AggCall> calls;
    std::vector<ExprPtr> args;
    std::vector<Field> call_fields;
  };

  int new_id() { return next_id_++; }
  PlanPtr from_item(const Node* n, Scope& scope);
  PlanPtr join_item(const PgQuery__JoinExpr& j, Scope& scope);
  void conjuncts(const Node* n, std::vector<const Node*>& out);
  PlanPtr semi_join(PlanPtr plan, const PgQuery__SubLink& link, const Scope& scope);

  // `agg` is null where aggregates are not allowed.
  ExprPtr expr(const Node* n, const Scope& scope, Aggregation* agg);
  ExprPtr operation(const PgQuery__AExpr& e, const Scope& scope, Aggregation* agg);
  ExprPtr call(const PgQuery__FuncCall& f, const Scope& scope, Aggregation* agg);
  ExprPtr cast(const PgQuery__TypeCast& c, const Scope& scope, Aggregation* agg);
  ExprPtr column(const PgQuery__ColumnRef& c, const Scope& scope);
  bool interval(const Node* n, Interval& out);
  // Rewrites an expression over the input into one over groups and aggregates.
  ExprPtr over_groups(const ExprPtr& e, const Aggregation& agg);

  const TableLookup& tables_;
  int next_id_ = 0;
};

void Binder::conjuncts(const Node* n, std::vector<const Node*>& out) {
  if (is(n, PG_QUERY__NODE__NODE_BOOL_EXPR) && n->bool_expr->boolop == PG_QUERY__BOOL_EXPR_TYPE__AND_EXPR) {
    for (size_t i = 0; i < n->bool_expr->n_args; ++i) conjuncts(n->bool_expr->args[i], out);
  } else if (n != nullptr) {
    out.push_back(n);
  }
}

ExprPtr Binder::column(const PgQuery__ColumnRef& c, const Scope& scope) {
  if (c.n_fields > 2) unsupported("a qualified name with a schema");
  for (size_t i = 0; i < c.n_fields; ++i) {
    if (!is(c.fields[i], PG_QUERY__NODE__NODE_STRING)) unsupported("'*' here");
  }
  const std::string table = c.n_fields == 2 ? lower(string_of(c.fields[0])) : "";
  const std::string name = lower(string_of(c.fields[c.n_fields - 1]));
  const ScopeColumn* found = nullptr;
  for (const auto& s : scope) {
    if (s.name != name || (!table.empty() && s.table != table)) continue;
    if (found) invalid("column '" + name + "' is ambiguous");
    found = &s;
  }
  if (!found) invalid("unknown column '" + (table.empty() ? "" : table + ".") + name + "'");
  if (!found->unsupported_type.empty()) unsupported("column '" + name + "' (" + found->unsupported_type + ")");
  return make_column(found->id, found->type, name);
}

bool Binder::interval(const Node* n, Interval& out) {
  if (!is(n, PG_QUERY__NODE__NODE_TYPE_CAST)) return false;
  const auto& c = *n->type_cast;
  if (string_of(c.type_name->names[c.type_name->n_names - 1]) != "interval") return false;
  if (!is(c.arg, PG_QUERY__NODE__NODE_A_CONST) || c.arg->a_const->val_case != PG_QUERY__A__CONST__VAL_SVAL) {
    unsupported("a computed interval");
  }
  int mask = 0;
  if (c.type_name->n_typmods > 0 && is(c.type_name->typmods[0], PG_QUERY__NODE__NODE_A_CONST) &&
      c.type_name->typmods[0]->a_const->ival) {
    mask = c.type_name->typmods[0]->a_const->ival->ival;
  }
  out = parse_interval(c.arg->a_const->sval->sval, mask);
  return true;
}

ExprPtr Binder::cast(const PgQuery__TypeCast& c, const Scope& scope, Aggregation* agg) {
  const auto& t = *c.type_name;
  if (t.n_array_bounds > 0) unsupported("array type");
  const std::string name = string_of(t.names[t.n_names - 1]);
  Type to;
  if (name == "date") to = {TypeId::Date};
  else if (name == "int4") to = {TypeId::Int32};
  else if (name == "int8" || name == "bigint") to = {TypeId::Int64};
  else if (name == "float8" || name == "double") to = {TypeId::Double};
  else if (name == "bool") to = {TypeId::Bool};
  else if (name == "varchar" || name == "text") to = {TypeId::Varchar};
  else if (name == "numeric") {
    int args[2] = {18, 3};
    for (size_t i = 0; i < t.n_typmods && i < 2; ++i) {
      const Node* m = t.typmods[i];
      if (!is(m, PG_QUERY__NODE__NODE_A_CONST) || m->a_const->val_case != PG_QUERY__A__CONST__VAL_IVAL) invalid("invalid decimal type");
      args[i] = m->a_const->ival->ival;
      if (t.n_typmods == 1) args[1] = 0;
    }
    if (args[0] < 1 || args[0] > 38 || args[1] < 0 || args[1] > args[0]) invalid("invalid decimal type");
    to = Type::decimal(args[0], args[1]);
  } else {
    unsupported("type '" + name + "'");
  }
  return make_cast(expr(c.arg, scope, agg), to);
}

ExprPtr Binder::operation(const PgQuery__AExpr& e, const Scope& scope, Aggregation* agg) {
  auto negate_if = [](bool negate, ExprPtr x) { return negate ? make_logic(ExprKind::Not, {std::move(x)}) : x; };
  const std::string op = string_of(e.name[0]);
  switch (e.kind) {
    case PG_QUERY__A__EXPR__KIND__AEXPR_OP: break;
    case PG_QUERY__A__EXPR__KIND__AEXPR_BETWEEN:
    case PG_QUERY__A__EXPR__KIND__AEXPR_NOT_BETWEEN: {
      const auto x = expr(e.lexpr, scope, agg);
      const auto& bounds = *e.rexpr->list;
      auto both = make_logic(ExprKind::And, {make_compare(CompareOp::Ge, x, expr(bounds.items[0], scope, agg)),
                                             make_compare(CompareOp::Le, x, expr(bounds.items[1], scope, agg))});
      return negate_if(e.kind == PG_QUERY__A__EXPR__KIND__AEXPR_NOT_BETWEEN, std::move(both));
    }
    case PG_QUERY__A__EXPR__KIND__AEXPR_IN: {
      const auto x = expr(e.lexpr, scope, agg);
      std::vector<ExprPtr> any;
      for (size_t i = 0; i < e.rexpr->list->n_items; ++i) {
        any.push_back(make_compare(CompareOp::Eq, x, expr(e.rexpr->list->items[i], scope, agg)));
      }
      return negate_if(op == "<>", any.size() == 1 ? any[0] : make_logic(ExprKind::Or, std::move(any)));
    }
    default: unsupported("operator '" + op + "'");
  }
  if (e.lexpr == nullptr) {
    const auto x = expr(e.rexpr, scope, agg);
    if (op == "+") return x;
    if (op != "-") unsupported("operator '" + op + "'");
    return make_arith(ArithOp::Sub, make_literal(Value::integer({TypeId::Int64}, 0)), x);
  }
  const auto l = expr(e.lexpr, scope, agg);
  Interval by;
  if ((op == "+" || op == "-") && interval(e.rexpr, by)) {
    if (l->kind != ExprKind::Literal || l->type.id != TypeId::Date) unsupported("interval arithmetic on columns");
    if (l->literal.null) return l;
    return make_literal(Value::integer(l->type, add_interval(static_cast<int32_t>(l->literal.i), by, op == "+" ? 1 : -1)));
  }
  const auto r = expr(e.rexpr, scope, agg);
  static const std::pair<const char*, ArithOp> arith[] = {
      {"+", ArithOp::Add}, {"-", ArithOp::Sub}, {"*", ArithOp::Mul}, {"/", ArithOp::Div}};
  for (auto [symbol, a] : arith) {
    if (op == symbol) return make_arith(a, l, r);
  }
  static const std::pair<const char*, CompareOp> compare[] = {{"=", CompareOp::Eq},  {"<>", CompareOp::Ne},
                                                              {"<", CompareOp::Lt},  {"<=", CompareOp::Le},
                                                              {">", CompareOp::Gt},  {">=", CompareOp::Ge}};
  for (auto [symbol, c] : compare) {
    if (op == symbol) return make_compare(c, l, r);
  }
  unsupported("operator '" + op + "'");
}

ExprPtr Binder::call(const PgQuery__FuncCall& f, const Scope& scope, Aggregation* agg) {
  const std::string name = lower(string_of(f.funcname[f.n_funcname - 1]));
  static const std::pair<const char*, AggFn> functions[] = {
      {"count", AggFn::Count}, {"sum", AggFn::Sum}, {"avg", AggFn::Avg}, {"min", AggFn::Min}, {"max", AggFn::Max}};
  const auto* known = std::find_if(std::begin(functions), std::end(functions), [&](auto& x) { return name == x.first; });
  if (known == std::end(functions)) unsupported("function '" + name + "'");
  if (f.over) unsupported("a window function");
  if (f.agg_distinct) unsupported("DISTINCT inside an aggregate");
  if (f.agg_filter || f.n_agg_order > 0 || f.agg_within_group) unsupported("this aggregate modifier");
  if (agg == nullptr) invalid("aggregate '" + name + "' is not allowed here");
  AggCall c{known->second, -1, {}};
  ExprPtr arg;
  if (f.agg_star) {
    if (c.fn != AggFn::Count) invalid(name + "(*) does not exist");
    c.fn = AggFn::CountStar;
  } else {
    if (f.n_args != 1) invalid(name + " takes one argument");
    arg = expr(f.args[0], scope, nullptr);
    check_aggregate(c.fn, arg->type);
    c.arg_type = arg->type;
  }
  // The same aggregate written twice is computed once.
  for (size_t i = 0; i < agg->calls.size(); ++i) {
    if (agg->calls[i].fn == c.fn && (arg ? agg->args[i] && agg->args[i]->equals(*arg) : !agg->args[i])) {
      return make_column(agg->call_fields[i].id, agg->call_fields[i].type, agg->call_fields[i].name);
    }
  }
  const Type type = AggSpec{c.fn, c.arg_type}.result();
  const Field field{new_id(), type, arg ? name + "(" + arg->to_string() + ")" : "count(*)"};
  agg->calls.push_back(c);
  agg->args.push_back(arg);
  agg->call_fields.push_back(field);
  return make_column(field.id, field.type, field.name);
}

ExprPtr Binder::expr(const Node* n, const Scope& scope, Aggregation* agg) {
  if (n == nullptr) invalid("missing expression");
  switch (n->node_case) {
    case PG_QUERY__NODE__NODE_COLUMN_REF: return column(*n->column_ref, scope);
    case PG_QUERY__NODE__NODE_A_EXPR: return operation(*n->a_expr, scope, agg);
    case PG_QUERY__NODE__NODE_FUNC_CALL: return call(*n->func_call, scope, agg);
    case PG_QUERY__NODE__NODE_TYPE_CAST: return cast(*n->type_cast, scope, agg);
    case PG_QUERY__NODE__NODE_A_CONST: {
      const auto& c = *n->a_const;
      if (c.isnull) return make_literal(Value::null_of({TypeId::Int64}));
      switch (c.val_case) {
        case PG_QUERY__A__CONST__VAL_IVAL: return make_literal(Value::integer({TypeId::Int64}, c.ival->ival));
        case PG_QUERY__A__CONST__VAL_FVAL: return number_literal(c.fval->fval);
        case PG_QUERY__A__CONST__VAL_BOOLVAL: return make_literal(Value::integer({TypeId::Bool}, c.boolval->boolval));
        case PG_QUERY__A__CONST__VAL_SVAL: return make_literal(Value::varchar(c.sval->sval));
        default: unsupported("this literal");
      }
    }
    case PG_QUERY__NODE__NODE_BOOL_EXPR: {
      const auto& b = *n->bool_expr;
      std::vector<ExprPtr> args;
      for (size_t i = 0; i < b.n_args; ++i) args.push_back(expr(b.args[i], scope, agg));
      const ExprKind kind = b.boolop == PG_QUERY__BOOL_EXPR_TYPE__AND_EXPR  ? ExprKind::And
                            : b.boolop == PG_QUERY__BOOL_EXPR_TYPE__OR_EXPR ? ExprKind::Or
                                                                            : ExprKind::Not;
      return make_logic(kind, std::move(args));
    }
    case PG_QUERY__NODE__NODE_NULL_TEST: {
      auto e = make_is_null(expr(n->null_test->arg, scope, agg));
      const bool is_not = n->null_test->nulltesttype == PG_QUERY__NULL_TEST_TYPE__IS_NOT_NULL;
      return is_not ? make_logic(ExprKind::Not, {std::move(e)}) : e;
    }
    case PG_QUERY__NODE__NODE_SUB_LINK: unsupported("a subquery other than a top-level 'column IN (SELECT ...)' condition");
    case PG_QUERY__NODE__NODE_CASE_EXPR: unsupported("CASE");
    default: unsupported("this expression");
  }
}

PlanPtr Binder::from_item(const Node* n, Scope& scope) {
  if (is(n, PG_QUERY__NODE__NODE_JOIN_EXPR)) return join_item(*n->join_expr, scope);
  if (is(n, PG_QUERY__NODE__NODE_RANGE_SUBSELECT)) unsupported("a subquery in FROM");
  if (!is(n, PG_QUERY__NODE__NODE_RANGE_VAR)) unsupported("this FROM item");
  const auto& r = *n->range_var;
  auto scan = make_plan(PlanKind::Scan);
  scan->table_name = r.relname;
  scan->table = tables_(lower(r.relname));
  if (!scan->table) invalid("unknown table '" + std::string(r.relname) + "'");
  const std::string alias = lower(r.alias ? r.alias->aliasname : r.relname);
  if (r.alias && r.alias->n_colnames > 0) unsupported("column aliases in FROM");
  for (const auto& s : scope) {
    if (s.table == alias) invalid("table name '" + alias + "' is used twice");
  }
  const auto& columns = scan->table->columns();
  for (size_t c = 0; c < columns.size(); ++c) {
    const int id = new_id();
    scope.push_back({alias, lower(columns[c].name), id, columns[c].type, columns[c].unsupported});
    if (!columns[c].unsupported.empty()) continue;
    scan->fields.push_back({id, columns[c].type, columns[c].name});
    scan->table_columns.push_back(static_cast<int>(c));
  }
  auto group = make_plan(PlanKind::JoinGroup);
  group->fields = scan->fields;
  group->children.push_back(std::move(scan));
  return group;
}

// Absorbs the relations and predicates of one join group into another.
void merge_groups(LogicalPlan& into, PlanPtr from) {
  into.fields.insert(into.fields.end(), from->fields.begin(), from->fields.end());
  for (auto& c : from->children) into.children.push_back(std::move(c));
  into.predicates.insert(into.predicates.end(), from->predicates.begin(), from->predicates.end());
}

PlanPtr Binder::join_item(const PgQuery__JoinExpr& j, Scope& scope) {
  if (j.is_natural || j.n_using_clause > 0) unsupported("NATURAL JOIN and USING");
  if (j.alias) unsupported("an alias for a join");
  const bool right = j.jointype == PG_QUERY__JOIN_TYPE__JOIN_RIGHT;
  if (j.jointype != PG_QUERY__JOIN_TYPE__JOIN_INNER && j.jointype != PG_QUERY__JOIN_TYPE__JOIN_LEFT && !right) {
    unsupported("FULL JOIN");
  }
  // Names of enclosing FROM items are visible only to check for duplicates.
  Scope inner;
  auto l = from_item(j.larg, inner);
  auto r = from_item(j.rarg, inner);
  for (const auto& s : inner) {
    for (const auto& o : scope) {
      if (s.table == o.table) invalid("table name '" + s.table + "' is used twice");
    }
  }
  scope.insert(scope.end(), inner.begin(), inner.end());
  std::vector<const Node*> on;
  conjuncts(j.quals, on);
  std::vector<ExprPtr> predicates;
  for (const Node* n : on) predicates.push_back(make_logic(ExprKind::And, {expr(n, inner, nullptr)})->args[0]);

  if (j.jointype == PG_QUERY__JOIN_TYPE__JOIN_INNER) {
    merge_groups(*l, std::move(r));
    l->predicates.insert(l->predicates.end(), predicates.begin(), predicates.end());
    return l;
  }
  if (right) std::swap(l, r);
  auto join = make_plan(PlanKind::Join);
  join->join = JoinKind::Left;
  for (const auto& p : predicates) {
    if (p->kind == ExprKind::Compare && p->compare == CompareOp::Eq) {
      const auto &a = p->args[0], &b = p->args[1];
      const bool straight = covers(*l, *a) && covers(*r, *b), swapped = covers(*l, *b) && covers(*r, *a);
      if (straight != swapped) {
        join->left_keys.push_back(straight ? a : b);
        join->right_keys.push_back(straight ? b : a);
        continue;
      }
    }
    if (!covers(*r, *p)) unsupported("an outer join condition other than equality or a filter on the optional side");
    r->predicates.push_back(p);
  }
  join->fields = l->fields;
  join->fields.insert(join->fields.end(), r->fields.begin(), r->fields.end());
  join->children.push_back(std::move(l));
  join->children.push_back(std::move(r));
  auto group = make_plan(PlanKind::JoinGroup);
  group->fields = join->fields;
  group->children.push_back(std::move(join));
  return group;
}

PlanPtr Binder::semi_join(PlanPtr plan, const PgQuery__SubLink& link, const Scope& scope) {
  if (link.sub_link_type != PG_QUERY__SUB_LINK_TYPE__ANY_SUBLINK || link.n_oper_name > 0 ||
      !is(link.subselect, PG_QUERY__NODE__NODE_SELECT_STMT)) {
    unsupported("a subquery other than 'column IN (SELECT ...)'");
  }
  auto key = expr(link.testexpr, scope, nullptr);
  auto sub = select(*link.subselect->select_stmt);
  if (sub->fields.size() != 1) invalid("the subquery of IN must return one column");
  const Field f = sub->fields[0];
  const auto equal = make_compare(CompareOp::Eq, key, make_column(f.id, f.type, f.name));
  auto join = make_plan(PlanKind::Join);
  join->join = JoinKind::Semi;
  join->fields = plan->fields;
  join->left_keys = {equal->args[0]};
  join->right_keys = {equal->args[1]};
  join->children.push_back(std::move(plan));
  join->children.push_back(std::move(sub));
  return join;
}

ExprPtr Binder::over_groups(const ExprPtr& e, const Aggregation& agg) {
  for (size_t i = 0; i < agg.groups.size(); ++i) {
    if (agg.groups[i]->equals(*e)) return make_column(agg.group_fields[i].id, e->type, agg.group_fields[i].name);
  }
  if (e->kind == ExprKind::Column) {
    for (const auto& f : agg.call_fields) {
      if (f.id == e->column) return e;
    }
    invalid("column '" + e->name + "' must appear in GROUP BY or inside an aggregate");
  }
  auto copy = std::make_shared<Expr>(*e);
  for (auto& a : copy->args) a = over_groups(a, agg);
  return copy;
}

uint64_t row_count(const Node* n, const char* clause) {
  if (!is(n, PG_QUERY__NODE__NODE_A_CONST)) unsupported(std::string("a computed ") + clause);
  const auto& c = *n->a_const;
  int64_t v = -1;
  if (c.val_case == PG_QUERY__A__CONST__VAL_IVAL) v = c.ival->ival;
  else if (c.val_case == PG_QUERY__A__CONST__VAL_FVAL) {
    const std::string s = c.fval->fval;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || end != s.data() + s.size()) v = -1;
  }
  if (v < 0) invalid(std::string(clause) + " must be a non-negative integer");
  return static_cast<uint64_t>(v);
}

// 1-based position in the select list, or 0.
size_t ordinal(const Node* n, size_t items, const char* clause) {
  if (!is(n, PG_QUERY__NODE__NODE_A_CONST) || n->a_const->val_case != PG_QUERY__A__CONST__VAL_IVAL) return 0;
  const int k = n->a_const->ival->ival;
  if (k < 1 || static_cast<size_t>(k) > items) invalid(std::string(clause) + " position is out of range");
  return static_cast<size_t>(k);
}

PlanPtr project(PlanPtr child, std::vector<ExprPtr> exprs, std::vector<Field> fields) {
  auto p = make_plan(PlanKind::Project);
  p->children.push_back(std::move(child));
  p->exprs = std::move(exprs);
  p->fields = std::move(fields);
  return p;
}

PlanPtr Binder::select(const PgQuery__SelectStmt& s) {
  if (s.op != PG_QUERY__SET_OPERATION__SETOP_NONE || s.larg) unsupported("UNION, INTERSECT and EXCEPT");
  if (s.n_values_lists > 0) unsupported("VALUES");
  if (s.with_clause) unsupported("WITH");
  if (s.n_window_clause > 0) unsupported("WINDOW");
  if (s.n_locking_clause > 0 || s.into_clause) unsupported("this SELECT clause");
  if (s.limit_option == PG_QUERY__LIMIT_OPTION__LIMIT_OPTION_WITH_TIES) unsupported("FETCH ... WITH TIES");
  if (s.n_from_clause == 0) unsupported("SELECT without FROM");
  if (s.n_target_list == 0) invalid("SELECT needs at least one column");

  Scope scope;
  PlanPtr plan = from_item(s.from_clause[0], scope);
  for (size_t i = 1; i < s.n_from_clause; ++i) merge_groups(*plan, from_item(s.from_clause[i], scope));

  std::vector<const Node*> where;
  conjuncts(s.where_clause, where);
  std::vector<const PgQuery__SubLink*> subqueries;
  for (const Node* n : where) {
    if (is(n, PG_QUERY__NODE__NODE_SUB_LINK)) {
      subqueries.push_back(n->sub_link);
      continue;
    }
    const auto condition = make_logic(ExprKind::And, {expr(n, scope, nullptr)})->args[0];
    // Splits BETWEEN, so that each bound can be used on its own.
    if (condition->kind == ExprKind::And) {
      plan->predicates.insert(plan->predicates.end(), condition->args.begin(), condition->args.end());
    } else {
      plan->predicates.push_back(condition);
    }
  }
  for (const auto* link : subqueries) plan = semi_join(std::move(plan), *link, scope);

  // Select list.
  struct Item {
    std::string name;
    const Node* node = nullptr;
    ExprPtr bound;
  };
  std::vector<Item> items;
  Aggregation agg;
  for (size_t i = 0; i < s.n_target_list; ++i) {
    const auto& t = *s.target_list[i]->res_target;
    const Node* v = t.val;
    if (is(v, PG_QUERY__NODE__NODE_COLUMN_REF) &&
        is(v->column_ref->fields[v->column_ref->n_fields - 1], PG_QUERY__NODE__NODE_A_STAR)) {
      const std::string table = v->column_ref->n_fields == 2 ? lower(string_of(v->column_ref->fields[0])) : "";
      const size_t before = items.size();
      for (const auto& c : scope) {
        if (!table.empty() && c.table != table) continue;
        if (!c.unsupported_type.empty()) unsupported("column '" + c.name + "' (" + c.unsupported_type + ")");
        items.push_back({c.name, nullptr, make_column(c.id, c.type, c.name)});
      }
      if (items.size() == before) invalid("unknown table '" + table + "'");
      continue;
    }
    Item item{t.name ? t.name : "", v, expr(v, scope, &agg)};
    if (item.name.empty()) item.name = item.bound->to_string();
    items.push_back(std::move(item));
  }

  // GROUP BY: a position, an input column, a select alias or an expression.
  auto alias_of = [&](const Node* n) -> const Item* {
    if (!is(n, PG_QUERY__NODE__NODE_COLUMN_REF) || n->column_ref->n_fields != 1 ||
        !is(n->column_ref->fields[0], PG_QUERY__NODE__NODE_STRING)) {
      return nullptr;
    }
    const std::string name = lower(string_of(n->column_ref->fields[0]));
    for (const auto& item : items) {
      if (lower(item.name) == name) return &item;
    }
    return nullptr;
  };
  for (size_t i = 0; i < s.n_group_clause; ++i) {
    const Node* n = s.group_clause[i];
    if (is(n, PG_QUERY__NODE__NODE_GROUPING_SET)) unsupported("GROUPING SETS");
    ExprPtr e;
    if (const size_t k = ordinal(n, items.size(), "GROUP BY")) {
      e = items[k - 1].bound;
    } else {
      bool in_scope = false;
      if (is(n, PG_QUERY__NODE__NODE_COLUMN_REF)) {
        const std::string name = lower(string_of(n->column_ref->fields[n->column_ref->n_fields - 1]));
        for (const auto& c : scope) in_scope |= c.name == name;
      }
      const Item* alias = in_scope ? nullptr : alias_of(n);
      e = alias ? alias->bound : expr(n, scope, nullptr);
    }
    for_each_column(*e, [&](int id) {
      for (const auto& f : agg.call_fields) {
        if (f.id == id) invalid("aggregates are not allowed in GROUP BY");
      }
    });
    const bool seen = std::any_of(agg.groups.begin(), agg.groups.end(), [&](auto& g) { return g->equals(*e); });
    if (seen) continue;
    const bool plain = e->kind == ExprKind::Column;
    agg.group_fields.push_back({plain ? e->column : new_id(), e->type, plain ? e->name : e->to_string()});
    agg.groups.push_back(e);
  }

  ExprPtr having;
  if (s.having_clause) having = make_logic(ExprKind::And, {expr(s.having_clause, scope, &agg)})->args[0];

  // ORDER BY: a position, a select alias or an expression over the input.
  struct Order {
    ExprPtr bound;        // or:
    size_t item = 0;      // 1-based
    SortKey key{};
  };
  std::vector<Order> order;
  for (size_t i = 0; i < s.n_sort_clause; ++i) {
    const auto& by = *s.sort_clause[i]->sort_by;
    if (by.n_use_op > 0) unsupported("ORDER BY ... USING");
    Order o;
    o.key.descending = by.sortby_dir == PG_QUERY__SORT_BY_DIR__SORTBY_DESC;
    o.key.nulls_first = by.sortby_nulls == PG_QUERY__SORT_BY_NULLS__SORTBY_NULLS_FIRST;
    if (const size_t k = ordinal(by.node, items.size(), "ORDER BY")) o.item = k;
    else if (const Item* alias = alias_of(by.node)) o.item = static_cast<size_t>(alias - items.data()) + 1;
    else o.bound = expr(by.node, scope, &agg);
    order.push_back(std::move(o));
  }

  const bool grouped = !agg.groups.empty() || !agg.calls.empty() || having;
  if (grouped) {
    // Compute group and argument expressions first, so that the aggregation
    // itself only sees plain columns.
    std::vector<ExprPtr> inputs = agg.groups;
    std::vector<Field> fields = agg.group_fields;
    bool computed = false;
    for (const auto& g : agg.groups) computed |= g->kind != ExprKind::Column;
    for (size_t i = 0; i < agg.calls.size(); ++i) {
      if (!agg.args[i]) continue;
      const auto& a = agg.args[i];
      const auto same = std::find_if(inputs.begin(), inputs.end(), [&](auto& x) { return x->equals(*a); });
      if (same != inputs.end()) {
        agg.calls[i].arg = fields[static_cast<size_t>(same - inputs.begin())].id;
        continue;
      }
      const bool plain = a->kind == ExprKind::Column;
      computed |= !plain;
      agg.calls[i].arg = plain ? a->column : new_id();
      inputs.push_back(a);
      fields.push_back({agg.calls[i].arg, a->type, a->to_string()});
    }
    if (computed) plan = project(std::move(plan), std::move(inputs), std::move(fields));
    auto a = make_plan(PlanKind::Aggregate);
    a->children.push_back(std::move(plan));
    a->fields = agg.group_fields;
    a->fields.insert(a->fields.end(), agg.call_fields.begin(), agg.call_fields.end());
    for (const auto& f : agg.group_fields) a->groups.push_back(f.id);
    a->aggregates = agg.calls;
    plan = std::move(a);
    if (having) plan = make_filter(std::move(plan), {over_groups(having, agg)});
    for (auto& item : items) item.bound = over_groups(item.bound, agg);
    for (auto& o : order) {
      if (o.bound) o.bound = over_groups(o.bound, agg);
    }
  }

  std::vector<ExprPtr> outputs;
  std::vector<Field> fields;
  for (const auto& item : items) {
    outputs.push_back(item.bound);
    fields.push_back({new_id(), item.bound->type, item.name});
  }
  const size_t visible = fields.size();
  for (auto& o : order) {
    if (o.bound) {
      for (size_t i = 0; i < outputs.size() && o.item == 0; ++i) {
        if (outputs[i]->equals(*o.bound)) o.item = i + 1;
      }
      if (o.item == 0) {
        outputs.push_back(o.bound);
        fields.push_back({new_id(), o.bound->type, o.bound->to_string()});
        o.item = outputs.size();
      }
    }
    o.key.id = fields[o.item - 1].id;
  }
  plan = project(std::move(plan), std::move(outputs), fields);

  if (s.n_distinct_clause > 0) {
    if (s.distinct_clause[0]->node_case != PG_QUERY__NODE__NODE__NOT_SET) unsupported("DISTINCT ON");
    if (fields.size() > visible) invalid("with DISTINCT, ORDER BY expressions must appear in the select list");
    auto a = make_plan(PlanKind::Aggregate);
    a->children.push_back(std::move(plan));
    a->fields = fields;
    for (const auto& f : fields) a->groups.push_back(f.id);
    plan = std::move(a);
  }

  if (!order.empty() || s.limit_count || s.limit_offset) {
    auto sort = make_plan(PlanKind::Sort);
    sort->fields = plan->fields;
    sort->children.push_back(std::move(plan));
    for (const auto& o : order) sort->sort_keys.push_back(o.key);
    const bool no_limit = !s.limit_count || (is(s.limit_count, PG_QUERY__NODE__NODE_A_CONST) && s.limit_count->a_const->isnull);
    if (!no_limit) sort->limit = row_count(s.limit_count, "LIMIT");
    if (s.limit_offset) sort->offset = row_count(s.limit_offset, "OFFSET");
    plan = std::move(sort);
  }
  if (fields.size() > visible) {
    fields.resize(visible);
    std::vector<ExprPtr> kept;
    for (auto& f : fields) {
      kept.push_back(make_column(f.id, f.type, f.name));
      f.id = new_id();
    }
    plan = project(std::move(plan), std::move(kept), std::move(fields));
  }
  return plan;
}

struct ParseResult {
  explicit ParseResult(const std::string& sql) : raw(pg_query_parse_protobuf(sql.c_str())) {
    if (raw.error) return;
    tree = pg_query__parse_result__unpack(nullptr, raw.parse_tree.len, reinterpret_cast<const uint8_t*>(raw.parse_tree.data));
  }
  ~ParseResult() {
    if (tree) pg_query__parse_result__free_unpacked(tree, nullptr);
    pg_query_free_protobuf_parse_result(raw);
  }
  ParseResult(const ParseResult&) = delete;
  ParseResult& operator=(const ParseResult&) = delete;
  PgQueryProtobufParseResult raw;
  PgQuery__ParseResult* tree = nullptr;
};

}  // namespace

BoundStatement bind_sql(const std::string& sql, const TableLookup& tables) {
  const ParseResult parsed(sql);
  if (parsed.raw.error) {
    invalid(std::string(parsed.raw.error->message) + " (at character " + std::to_string(parsed.raw.error->cursorpos) + ")");
  }
  if (!parsed.tree) throw Error(ErrorKind::Internal, "cannot decode the syntax tree");
  if (parsed.tree->n_stmts != 1) invalid("expected exactly one statement");
  const Node* n = parsed.tree->stmts[0]->stmt;
  BoundStatement out;
  if (is(n, PG_QUERY__NODE__NODE_EXPLAIN_STMT)) {
    out.explain = true;
    for (size_t i = 0; i < n->explain_stmt->n_options; ++i) {
      const auto* option = n->explain_stmt->options[i]->def_elem;
      if (std::string_view(option->defname) != "analyze" || option->arg != nullptr) unsupported("this EXPLAIN option");
      out.analyze = true;
    }
    n = n->explain_stmt->query;
  }
  if (!is(n, PG_QUERY__NODE__NODE_SELECT_STMT)) unsupported("a statement other than SELECT");
  out.plan = Binder(tables).select(*n->select_stmt);
  return out;
}

}  // namespace cq
