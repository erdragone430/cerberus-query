// Bound, typed expressions. Column references name plan-wide column ids; the
// physical planner turns them into batch positions.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "cerberus/value.h"

namespace cq {

enum class ExprKind : uint8_t { Column, Literal, Cast, Arith, Compare, And, Or, Not, IsNull };
enum class ArithOp : uint8_t { Add, Sub, Mul, Div };
enum class CompareOp : uint8_t { Eq, Ne, Lt, Le, Gt, Ge };

struct Expr;
using ExprPtr = std::shared_ptr<const Expr>;

struct Expr {
  ExprKind kind;
  Type type;
  std::vector<ExprPtr> args;
  int column = -1;  // Column
  Value literal;    // Literal
  ArithOp arith{};
  CompareOp compare{};
  std::string name;  // Column: for EXPLAIN only

  bool equals(const Expr& other) const;
  std::string to_string() const;
};

// Builders. They apply the typing rules and insert casts, and throw
// InvalidSql when the operand types do not fit.
ExprPtr make_column(int id, Type type, std::string name = {});
ExprPtr make_literal(Value v);
ExprPtr make_cast(ExprPtr e, Type to);
ExprPtr make_arith(ArithOp op, ExprPtr l, ExprPtr r);
ExprPtr make_compare(CompareOp op, ExprPtr l, ExprPtr r);
ExprPtr make_logic(ExprKind kind, std::vector<ExprPtr> args);  // And, Or, Not
ExprPtr make_is_null(ExprPtr e);

// The type both sides of a comparison (or join key pair) are cast to.
Type common_type(const Expr& l, const Expr& r);

CompareOp flip(CompareOp op);  // a op b == b flip(op) a
const char* to_symbol(CompareOp op);

template <class F>
void for_each_column(const Expr& e, F&& f) {
  if (e.kind == ExprKind::Column) f(e.column);
  for (const auto& a : e.args) for_each_column(*a, f);
}

// Rebuilds e with every column id replaced by f(id).
template <class F>
ExprPtr map_columns(const ExprPtr& e, F&& f) {
  auto copy = std::make_shared<Expr>(*e);
  if (e->kind == ExprKind::Column) copy->column = f(e->column);
  for (auto& a : copy->args) a = map_columns(a, f);
  return copy;
}

}  // namespace cq
