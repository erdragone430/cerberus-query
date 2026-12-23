#include "exec/expression.h"

#include <algorithm>
#include <functional>

namespace cq {
namespace {

constexpr uint64_t kNoRows = 0;

int128 power10(int n) {
  int128 p = 1;
  while (n-- > 0) p *= 10;
  return p;
}

// Runs f(row, a, b) over the selected rows with constants held in registers.
template <class A, class B, class F>
inline void binary_loop(const Vector& a, const Vector& b, const uint32_t* sel, uint32_t n, F&& f) {
  const A* x = a.as<A>();
  const B* y = b.as<B>();
  if (a.constant && b.constant) {
    const A c = x[0];
    const B d = y[0];
    for_rows(sel, n, [&](uint32_t i) { f(i, c, d); });
  } else if (b.constant) {
    const B d = y[0];
    for_rows(sel, n, [&](uint32_t i) { f(i, x[i], d); });
  } else if (a.constant) {
    const A c = x[0];
    for_rows(sel, n, [&](uint32_t i) { f(i, c, y[i]); });
  } else {
    for_rows(sel, n, [&](uint32_t i) { f(i, x[i], y[i]); });
  }
}

template <class F>
decltype(auto) dispatch_compare(CompareOp op, F&& f) {
  switch (op) {
    case CompareOp::Eq: return f([](const auto& a, const auto& b) { return values_equal(a, b); });
    case CompareOp::Ne: return f([](const auto& a, const auto& b) { return !values_equal(a, b); });
    case CompareOp::Lt: return f([](const auto& a, const auto& b) { return value_less(a, b); });
    case CompareOp::Le: return f([](const auto& a, const auto& b) { return !value_less(b, a); });
    case CompareOp::Gt: return f([](const auto& a, const auto& b) { return value_less(b, a); });
    case CompareOp::Ge: break;
  }
  return f([](const auto& a, const auto& b) { return !value_less(a, b); });
}

[[noreturn]] void overflow() { throw Error(ErrorKind::Execution, "numeric overflow"); }

// op(a, b, &out) returns true on overflow. The common case pays one OR per
// row; only when some row overflowed do we look at which rows count.
template <class A, class B, class R, class Op>
void checked_loop(const Vector& a, const Vector& b, const uint32_t* sel, uint32_t n, R* out, const uint64_t* valid,
                  Op op) {
  bool any = false;
  binary_loop<A, B>(a, b, sel, n, [&](uint32_t i, A x, B y) { any |= op(x, y, &out[i]); });
  if (!any) return;
  if (valid == nullptr) overflow();
  binary_loop<A, B>(a, b, sel, n, [&](uint32_t i, A x, B y) {
    R ignored;
    if (op(x, y, &ignored) && get_bit(valid, i)) overflow();
  });
}

template <class F>
void dispatch_integer(Phys p, F&& f) {
  if (p == Phys::I32) f(int32_t{});
  else if (p == Phys::I64) f(int64_t{});
  else f(int128{});
}

}  // namespace

ExprEval::ExprEval(const ExprPtr& expr, MemoryClient& client, uint32_t capacity) : expr_(expr) {
  for (const auto& a : expr->args) args_.emplace_back(a, client, capacity);
  if (expr->kind == ExprKind::Literal) {
    const Value& v = expr->literal;
    if (v.null) return;
    dispatch(phys(v.type), [&](auto tag) {
      using T = decltype(tag);
      T c;
      if constexpr (std::is_same_v<T, string_view>) c = expr_->literal.s;  // expr_ keeps the text alive
      else if constexpr (std::is_same_v<T, double>) c = v.d;
      else c = static_cast<T>(v.i);
      std::memcpy(constant_, &c, sizeof c);
    });
  } else if (expr->kind != ExprKind::Column) {
    out_ = VectorBuffer(client, expr->type, capacity);
  }
}

Vector ExprEval::null_result() const { return {expr_->type, constant_, &kNoRows, true}; }

const uint64_t* ExprEval::merge_valid(const Vector& a, const Vector& b, uint32_t rows) const {
  const uint64_t* x = a.constant ? nullptr : a.valid;
  const uint64_t* y = b.constant ? nullptr : b.valid;
  if (x == nullptr) return y;
  if (y == nullptr) return x;
  uint64_t* out = out_.valid();
  for (size_t w = 0; w < bitmap_words(rows); ++w) out[w] = x[w] & y[w];
  return out;
}

Vector ExprEval::eval(const Batch& batch, const uint32_t* sel, uint32_t n) {
  switch (expr_->kind) {
    case ExprKind::Column: return batch.columns[static_cast<size_t>(expr_->column)];
    case ExprKind::Literal: return expr_->literal.null ? null_result() : Vector{expr_->type, constant_, nullptr, true};
    case ExprKind::And:
    case ExprKind::Or:
    case ExprKind::Not: return eval_logic(batch, sel, n);
    default: break;
  }

  const Vector a = args_[0].eval(batch, sel, n);
  if (n == 0) return {expr_->type, out_.as<char>(), nullptr, false};

  if (expr_->kind == ExprKind::IsNull) {
    int8_t* out = out_.as<int8_t>();
    if (a.valid == nullptr || a.constant) {
      out[0] = !a.is_valid(0);
      return {expr_->type, out, nullptr, true};
    }
    for_rows(sel, n, [&](uint32_t i) { out[i] = !get_bit(a.valid, i); });
    return out_.view(false);
  }

  const bool a_null = a.constant && !a.is_valid(0);
  if (expr_->kind == ExprKind::Cast) {
    if (a_null) return null_result();
    if (a.constant) sel = nullptr, n = 1;
    Vector r = eval_cast(a, sel, n);
    r.constant = a.constant;
    return r;
  }

  const Vector b = args_[1].eval(batch, sel, n);
  if (a_null || (b.constant && !b.is_valid(0))) return null_result();
  const bool constant = a.constant && b.constant;
  if (constant) sel = nullptr, n = 1;

  Vector r;
  if (expr_->kind == ExprKind::Arith) {
    r = eval_arith(a, b, sel, n);
  } else {
    int8_t* out = out_.as<int8_t>();
    dispatch(phys(a.type), [&](auto tag) {
      using T = decltype(tag);
      dispatch_compare(expr_->compare, [&](auto cmp) {
        // Garbage under NULL is never read as a string: its pointer may dangle.
        const uint64_t* valid = std::is_same_v<T, string_view> ? merge_valid(a, b, batch.rows) : nullptr;
        binary_loop<T, T>(a, b, sel, n, [&](uint32_t i, const T& x, const T& y) {
          out[i] = (valid == nullptr || get_bit(valid, i)) && cmp(x, y);
        });
      });
    });
    r = {expr_->type, out, merge_valid(a, b, batch.rows), false};
  }
  r.constant = constant;
  return r;
}

Vector ExprEval::eval_arith(const Vector& a, const Vector& b, const uint32_t* sel, uint32_t n) {
  const uint32_t rows = n == 0 ? 0 : (sel ? sel[n - 1] + 1 : n);
  const uint64_t* valid = merge_valid(a, b, rows);
  const Vector result{expr_->type, out_.as<char>(), valid, false};
  const ArithOp op = expr_->arith;

  if (expr_->type.id == TypeId::Double) {
    double* out = out_.as<double>();
    auto loop = [&](auto f) {
      binary_loop<double, double>(a, b, sel, n, [&](uint32_t i, double x, double y) { out[i] = f(x, y); });
    };
    switch (op) {
      case ArithOp::Add: loop([](double x, double y) { return x + y; }); break;
      case ArithOp::Sub: loop([](double x, double y) { return x - y; }); break;
      case ArithOp::Mul: loop([](double x, double y) { return x * y; }); break;
      case ArithOp::Div: loop([](double x, double y) { return x / y; }); break;
    }
    return result;
  }

  // Integers and decimals are exact: a result that does not fit is an error.
  dispatch_integer(phys(expr_->type), [&](auto r) {
    using R = decltype(r);
    R* out = out_.as<R>();
    dispatch_integer(phys(a.type), [&](auto x) {
      using A = decltype(x);
      dispatch_integer(phys(b.type), [&](auto y) {
        using B = decltype(y);
        if constexpr (sizeof(A) > sizeof(R) || sizeof(B) > sizeof(R)) {
          throw Error(ErrorKind::Internal, "arithmetic operand wider than its result");
        } else if constexpr (sizeof(R) == 16 && sizeof(A) <= 8 && sizeof(B) <= 8) {
          // 64-bit inputs cannot overflow 128 bits.
          auto loop = [&](auto f) {
            binary_loop<A, B>(a, b, sel, n, [&](uint32_t i, A p, B q) { out[i] = f(int128{p}, int128{q}); });
          };
          if (op == ArithOp::Mul) loop([](int128 p, int128 q) { return p * q; });
          else if (op == ArithOp::Add) loop([](int128 p, int128 q) { return p + q; });
          else loop([](int128 p, int128 q) { return p - q; });
        } else {
          if (op == ArithOp::Mul) {
            checked_loop<A, B>(a, b, sel, n, out, valid,
                               [](A p, B q, R* o) { return __builtin_mul_overflow(R{p}, R{q}, o); });
          } else if (op == ArithOp::Add) {
            checked_loop<A, B>(a, b, sel, n, out, valid,
                               [](A p, B q, R* o) { return __builtin_add_overflow(R{p}, R{q}, o); });
          } else {
            checked_loop<A, B>(a, b, sel, n, out, valid,
                               [](A p, B q, R* o) { return __builtin_sub_overflow(R{p}, R{q}, o); });
          }
        }
      });
    });
  });
  return result;
}

Vector ExprEval::eval_cast(const Vector& a, const uint32_t* sel, uint32_t n) {
  const Type from = a.type;
  const Type to = expr_->type;
  const int from_scale = from.id == TypeId::Decimal ? from.scale : 0;
  const uint64_t* valid = a.constant ? nullptr : a.valid;
  if (to.id != TypeId::Double && phys(from) == phys(to) && from_scale == to.scale) {
    return {to, a.data, valid, false};  // same bits, new label
  }
  const Vector one{{TypeId::Bool}, constant_, nullptr, true};  // unused second operand
  if (to.id == TypeId::Double) {
    const auto divisor = static_cast<double>(power10(from_scale));
    double* out = out_.as<double>();
    dispatch_integer(phys(from), [&](auto tag) {
      using T = decltype(tag);
      binary_loop<T, int8_t>(a, one, sel, n,
                             [&](uint32_t i, T x, int8_t) { out[i] = static_cast<double>(x) / divisor; });
    });
  } else {
    const int128 factor = power10(to.scale - from_scale);
    dispatch_integer(phys(to), [&](auto r) {
      using R = decltype(r);
      dispatch_integer(phys(from), [&](auto tag) {
        using T = decltype(tag);
        checked_loop<T, int8_t>(a, one, sel, n, out_.as<R>(), valid, [factor](T x, int8_t, R* o) {
          return __builtin_mul_overflow(int128{x}, factor, o);
        });
      });
    });
  }
  return {to, out_.as<char>(), valid, false};
}

// Three-valued logic on the ordering FALSE(0) < NULL(1) < TRUE(2):
// AND is the minimum, OR the maximum and NOT the reflection.
Vector ExprEval::eval_logic(const Batch& batch, const uint32_t* sel, uint32_t n) {
  int8_t* out = out_.as<int8_t>();
  for (size_t k = 0; k < args_.size(); ++k) {
    const Vector v = args_[k].eval(batch, sel, n);
    const int8_t* data = v.as<int8_t>();
    auto state = [&](uint32_t i) -> int8_t {
      if (!v.is_valid(i)) return 1;
      return data[v.constant ? 0 : i] ? 2 : 0;
    };
    if (expr_->kind == ExprKind::Not) for_rows(sel, n, [&](uint32_t i) { out[i] = static_cast<int8_t>(2 - state(i)); });
    else if (k == 0) for_rows(sel, n, [&](uint32_t i) { out[i] = state(i); });
    else if (expr_->kind == ExprKind::And) for_rows(sel, n, [&](uint32_t i) { out[i] = std::min(out[i], state(i)); });
    else for_rows(sel, n, [&](uint32_t i) { out[i] = std::max(out[i], state(i)); });
  }
  uint64_t* valid = out_.valid();
  for_rows(sel, n, [&](uint32_t i) {
    if (out[i] == 1) clear_bit(valid, i);
    else set_bit(valid, i);
    out[i] = out[i] == 2;
  });
  return out_.view(true);
}

uint32_t ExprEval::select(const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out) {
  if (n == 0) return 0;
  uint32_t count = 0;
  if (expr_->kind == ExprKind::And) {
    for (auto& a : args_) {
      n = a.select(batch, sel, n, out);
      sel = out;
    }
    return n;
  }
  if (expr_->kind == ExprKind::Compare) {
    const Vector a = args_[0].eval(batch, sel, n);
    const Vector b = args_[1].eval(batch, sel, n);
    if (!(a.constant && b.constant)) {
      if ((a.constant && !a.is_valid(0)) || (b.constant && !b.is_valid(0))) return 0;
      const uint64_t* valid = merge_valid(a, b, batch.rows);
      dispatch(phys(a.type), [&](auto tag) {
        using T = decltype(tag);
        dispatch_compare(expr_->compare, [&](auto cmp) {
          if (valid == nullptr) {
            binary_loop<T, T>(a, b, sel, n, [&](uint32_t i, const T& x, const T& y) {
              out[count] = i;
              count += cmp(x, y);
            });
          } else {
            binary_loop<T, T>(a, b, sel, n, [&](uint32_t i, const T& x, const T& y) {
              out[count] = i;
              count += get_bit(valid, i) && cmp(x, y);
            });
          }
        });
      });
      return count;
    }
  }
  const Vector v = eval(batch, sel, n);
  const int8_t* data = v.as<int8_t>();
  for_rows(sel, n, [&](uint32_t i) {
    out[count] = i;
    count += v.is_valid(i) && data[v.constant ? 0 : i];
  });
  return count;
}

}  // namespace cq
