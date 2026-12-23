#include "plan/expr.h"

#include <algorithm>

namespace cq {
namespace {

[[noreturn]] void type_error(const std::string& message) { throw Error(ErrorKind::InvalidSql, message); }

int digits(int128 v) {
  int n = 0;
  for (; v != 0; v /= 10) ++n;
  return std::max(n, 1);
}

// Integers behave as decimals of scale 0. A literal is only as wide as its
// digits, which keeps intermediate results narrow.
Type as_decimal(const Expr& e) {
  if (e.type.id == TypeId::Decimal) return e.type;
  if (e.kind == ExprKind::Literal && !e.literal.null) return Type::decimal(digits(e.literal.i), 0);
  return Type::decimal(e.type.id == TypeId::Int32 ? 10 : 19, 0);
}

Type wider_decimal(Type a, Type b, int extra) {
  const int scale = std::max(a.scale, b.scale);
  const int whole = std::max(a.precision - a.scale, b.precision - b.scale) + extra;
  return Type::decimal(std::min(whole + scale, 38), scale);
}

std::shared_ptr<Expr> node(ExprKind kind, Type type, std::vector<ExprPtr> args = {}) {
  auto e = std::make_shared<Expr>();
  e->kind = kind;
  e->type = type;
  e->args = std::move(args);
  return e;
}

int128 power10(int n) {
  int128 p = 1;
  while (n-- > 0) p *= 10;
  return p;
}

// Literals are cast when the query is planned. Returns nullptr when the cast
// has to stay in the plan (it would lose digits or overflow).
ExprPtr fold_cast(const Expr& e, Type to) {
  const Value& v = e.literal;
  if (v.null) return make_literal(Value::null_of(to));
  const int from_scale = v.type.id == TypeId::Decimal ? v.type.scale : 0;
  switch (to.id) {
    case TypeId::Double:
      if (v.type.id == TypeId::Double) return make_literal(v);
      // Parsing the text gives the correctly rounded double.
      return make_literal(Value::real(std::stod(v.to_string())));
    case TypeId::Date:
      if (v.type.id == TypeId::Varchar) return make_literal(Value::integer(to, parse_date(v.s)));
      return nullptr;
    case TypeId::Int32:
    case TypeId::Int64:
      if (!v.type.is_integer()) return nullptr;
      if (to.id == TypeId::Int32 && v.i != static_cast<int32_t>(v.i)) return nullptr;
      return make_literal(Value::integer(to, v.i));
    case TypeId::Decimal: {
      if (!v.type.is_integer() && v.type.id != TypeId::Decimal) return nullptr;
      if (to.scale < from_scale || digits(v.i) + to.scale - from_scale > to.precision) return nullptr;
      return make_literal(Value::integer(to, v.i * power10(to.scale - from_scale)));
    }
    default: return nullptr;
  }
}

}  // namespace

ExprPtr make_column(int id, Type type, std::string name) {
  auto e = node(ExprKind::Column, type);
  e->column = id;
  e->name = std::move(name);
  return e;
}

ExprPtr make_literal(Value v) {
  auto e = node(ExprKind::Literal, v.type);
  e->literal = std::move(v);
  return e;
}

ExprPtr make_cast(ExprPtr e, Type to) {
  if (e->type == to) return e;
  if (e->kind == ExprKind::Literal) {
    if (ExprPtr folded = fold_cast(*e, to)) return folded;
  }
  const bool numeric = e->type.is_numeric() && to.is_numeric() && !(e->type.id == TypeId::Double);
  const bool narrowing = to.is_integer() && !(e->type.id == TypeId::Int32 && to.id == TypeId::Int64);
  const bool loses_scale = to.id == TypeId::Decimal && e->type.id == TypeId::Decimal && to.scale < e->type.scale;
  if (!numeric || narrowing || loses_scale) {
    throw Error(ErrorKind::Unsupported, "cast from " + e->type.to_string() + " to " + to.to_string() + " is not supported");
  }
  return node(ExprKind::Cast, to, {std::move(e)});
}

ExprPtr make_arith(ArithOp op, ExprPtr l, ExprPtr r) {
  if (!l->type.is_numeric() || !r->type.is_numeric()) {
    type_error("arithmetic needs numbers, got " + l->type.to_string() + " and " + r->type.to_string());
  }
  Type type;
  if (op == ArithOp::Div || l->type.id == TypeId::Double || r->type.id == TypeId::Double) {
    type = {TypeId::Double};
    l = make_cast(l, type);
    r = make_cast(r, type);
  } else if (l->type.is_integer() && r->type.is_integer()) {
    type = {TypeId::Int64};
    l = make_cast(l, type);
    r = make_cast(r, type);
  } else {
    const Type a = as_decimal(*l);
    const Type b = as_decimal(*r);
    if (op == ArithOp::Mul) {
      if (a.scale + b.scale > 38) type_error("decimal product needs more than 38 fractional digits");
      type = Type::decimal(std::min(a.precision + b.precision, 38), a.scale + b.scale);
      l = make_cast(l, a);
      r = make_cast(r, b);
    } else {
      type = wider_decimal(a, b, 1);
      l = make_cast(l, type);
      r = make_cast(r, type);
    }
  }
  auto e = node(ExprKind::Arith, type, {std::move(l), std::move(r)});
  e->arith = op;
  return e;
}

Type common_type(const Expr& l, const Expr& r) {
  const Type a = l.type;
  const Type b = r.type;
  if (a == b) return a;
  if (a.is_numeric() && b.is_numeric()) {
    if (a.id == TypeId::Double || b.id == TypeId::Double) return {TypeId::Double};
    if (a.is_integer() && b.is_integer()) return {TypeId::Int64};
    // DECIMAL(19,0) is 128 bits wide; a literal that fits keeps the column narrow.
    return wider_decimal(as_decimal(l), as_decimal(r), 0);
  }
  auto is_text = [](const Expr& e) { return e.type.id == TypeId::Varchar && e.kind == ExprKind::Literal; };
  if (a.id == TypeId::Date && (is_text(r) || (r.kind == ExprKind::Literal && r.literal.null))) return a;
  if (b.id == TypeId::Date && (is_text(l) || (l.kind == ExprKind::Literal && l.literal.null))) return b;
  if (r.kind == ExprKind::Literal && r.literal.null) return a;
  if (l.kind == ExprKind::Literal && l.literal.null) return b;
  type_error("cannot compare " + a.to_string() + " with " + b.to_string());
}

ExprPtr make_compare(CompareOp op, ExprPtr l, ExprPtr r) {
  Type t = common_type(*l, *r);
  // An integer literal that fits in 32 bits is compared with an INTEGER column
  // without widening the column.
  for (auto [column, literal] : {std::pair{&l, &r}, std::pair{&r, &l}}) {
    if ((*column)->type.id == TypeId::Int32 && (*literal)->kind == ExprKind::Literal && !(*literal)->literal.null &&
        (*literal)->type.is_integer() && (*literal)->literal.i == static_cast<int32_t>((*literal)->literal.i)) {
      t = {TypeId::Int32};
    }
  }
  l = make_cast(std::move(l), t);
  r = make_cast(std::move(r), t);
  auto e = node(ExprKind::Compare, {TypeId::Bool}, {std::move(l), std::move(r)});
  e->compare = op;
  return e;
}

ExprPtr make_logic(ExprKind kind, std::vector<ExprPtr> args) {
  for (auto& a : args) {
    if (a->kind == ExprKind::Literal && a->literal.null) a = make_literal(Value::null_of({TypeId::Bool}));
    if (a->type.id != TypeId::Bool) type_error("expected a condition, got " + a->type.to_string());
  }
  return node(kind, {TypeId::Bool}, std::move(args));
}

ExprPtr make_is_null(ExprPtr e) { return node(ExprKind::IsNull, {TypeId::Bool}, {std::move(e)}); }

CompareOp flip(CompareOp op) {
  switch (op) {
    case CompareOp::Lt: return CompareOp::Gt;
    case CompareOp::Le: return CompareOp::Ge;
    case CompareOp::Gt: return CompareOp::Lt;
    case CompareOp::Ge: return CompareOp::Le;
    default: return op;
  }
}

const char* to_symbol(CompareOp op) {
  static const char* symbols[] = {"=", "<>", "<", "<=", ">", ">="};
  return symbols[static_cast<int>(op)];
}

bool Expr::equals(const Expr& o) const {
  if (kind != o.kind || type != o.type || column != o.column || arith != o.arith || compare != o.compare ||
      !(literal == o.literal) || args.size() != o.args.size()) {
    return false;
  }
  return std::equal(args.begin(), args.end(), o.args.begin(), [](auto& a, auto& b) { return a->equals(*b); });
}

std::string Expr::to_string() const {
  auto join = [&](const char* sep) {
    std::string s = "(";
    for (size_t i = 0; i < args.size(); ++i) s += (i ? sep : "") + args[i]->to_string();
    return s + ")";
  };
  switch (kind) {
    case ExprKind::Column: return name.empty() ? "#" + std::to_string(column) : name;
    case ExprKind::Literal: {
      const bool quoted = !literal.null && (type.id == TypeId::Varchar || type.id == TypeId::Date);
      return quoted ? "'" + literal.to_string() + "'" : literal.to_string();
    }
    case ExprKind::Cast: return args[0]->to_string();  // implicit casts only: noise in EXPLAIN
    case ExprKind::Arith: {
      static const char* symbols[] = {" + ", " - ", " * ", " / "};
      return join(symbols[static_cast<int>(arith)]);
    }
    case ExprKind::Compare: return args[0]->to_string() + " " + to_symbol(compare) + " " + args[1]->to_string();
    case ExprKind::And: return join(" AND ");
    case ExprKind::Or: return join(" OR ");
    case ExprKind::Not: return "NOT " + join("");
    case ExprKind::IsNull: return args[0]->to_string() + " IS NULL";
  }
  return "?";
}

}  // namespace cq
