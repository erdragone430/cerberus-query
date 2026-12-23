#include <doctest.h>

#include <limits>
#include <numeric>
#include <optional>

#include "exec/expression.h"

using namespace cq;

namespace {

const Type kInt{TypeId::Int64};
const Type kBool{TypeId::Bool};

// Owns the columns of a hand-written batch.
struct Input {
  MemoryManager memory;
  MemoryClient client{memory};
  std::vector<VectorBuffer> buffers;
  Batch batch;

  template <class T>
  void add(Type type, const std::vector<std::optional<T>>& values) {
    const auto n = static_cast<uint32_t>(values.size());
    VectorBuffer b(client, type, n);
    for (uint32_t i = 0; i < n; ++i) {
      if (values[i]) {
        b.as<T>()[i] = *values[i];
        set_bit(b.valid(), i);
      } else {
        // Garbage under NULL must never matter.
        if constexpr (std::is_same_v<T, string_view>) b.as<T>()[i] = string_view(reinterpret_cast<char*>(8), 1u << 30);
        else b.as<T>()[i] = std::numeric_limits<T>::max();
        clear_bit(b.valid(), i);
      }
    }
    batch.columns.push_back(b.view(true));
    batch.rows = batch.active = n;
    buffers.push_back(std::move(b));
  }

  std::vector<std::string> eval(const ExprPtr& e, std::vector<uint32_t> sel = {}) {
    ExprEval x(e, client, batch.rows);
    const bool all = sel.empty();
    if (all) {
      sel.resize(batch.rows);
      std::iota(sel.begin(), sel.end(), 0u);
    }
    const Vector v = x.eval(batch, all ? nullptr : sel.data(), static_cast<uint32_t>(sel.size()));
    CHECK(v.type == e->type);
    std::vector<std::string> out;
    for (uint32_t i : sel) out.push_back(v.value(i).to_string());
    return out;
  }

  std::vector<uint32_t> select(const ExprPtr& e, std::vector<uint32_t> sel = {}) {
    ExprEval x(e, client, batch.rows);
    std::vector<uint32_t> out(batch.rows);
    const bool all = sel.empty();
    out.resize(x.select(batch, all ? nullptr : sel.data(), all ? batch.rows : static_cast<uint32_t>(sel.size()), out.data()));
    return out;
  }
};

using Strings = std::vector<std::string>;
using Rows = std::vector<uint32_t>;
ExprPtr lit(int64_t v) { return make_literal(Value::integer(kInt, v)); }
ExprPtr dec(int64_t v, int p, int s) { return make_literal(Value::integer(Type::decimal(p, s), v)); }

}  // namespace

TEST_CASE("expr: three-valued logic") {
  Input in;
  in.add<int8_t>(kBool, {1, 1, 1, 0, 0, 0, {}, {}, {}});
  in.add<int8_t>(kBool, {1, 0, {}, 1, 0, {}, 1, 0, {}});
  auto a = make_column(0, kBool), b = make_column(1, kBool);
  auto land = make_logic(ExprKind::And, {a, b});
  auto lor = make_logic(ExprKind::Or, {a, b});
  auto lnot = make_logic(ExprKind::Not, {a});
  const std::string T = "true", F = "false", N = "NULL";
  CHECK(in.eval(land) == Strings{T, F, N, F, F, F, N, F, N});
  CHECK(in.eval(lor) == Strings{T, T, T, T, F, N, T, N, N});
  CHECK(in.eval(lnot) == Strings{F, F, F, T, T, T, N, N, N});
  CHECK(in.eval(make_is_null(a)) == Strings{F, F, F, F, F, F, T, T, T});
  CHECK(in.select(land) == Rows{0});
  CHECK(in.select(lor) == Rows{0, 1, 2, 3, 6});
  CHECK(in.select(make_logic(ExprKind::Not, {lor})) == Rows{4});
  CHECK(in.select(make_is_null(b), {2, 3, 5}) == Rows{2, 5});
}

TEST_CASE("expr: comparison") {
  Input in;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  in.add<int64_t>(kInt, {1, 2, 3, {}});
  in.add<string_view>({TypeId::Varchar}, {"a", "b", {}, "c"});
  in.add<double>({TypeId::Double}, {nan, 0.5, -0.0, {}});
  auto i = make_column(0, kInt);
  CHECK(in.select(make_compare(CompareOp::Lt, i, lit(3))) == Rows{0, 1});
  CHECK(in.select(make_compare(CompareOp::Lt, lit(1), i)) == Rows{1, 2});
  CHECK(in.select(make_compare(CompareOp::Ne, i, lit(2))) == Rows{0, 2});
  CHECK(in.eval(make_compare(CompareOp::Ge, i, lit(2))) == Strings{"false", "true", "true", "NULL"});
  auto s = make_column(1, {TypeId::Varchar});
  CHECK(in.select(make_compare(CompareOp::Ge, s, make_literal(Value::varchar("b")))) == Rows{1, 3});
  CHECK(in.eval(make_compare(CompareOp::Eq, s, s)) == Strings{"true", "true", "NULL", "true"});
  auto d = make_column(2, {TypeId::Double});
  CHECK(in.select(make_compare(CompareOp::Gt, d, make_literal(Value::real(1e300)))) == Rows{0});
  CHECK(in.select(make_compare(CompareOp::Eq, d, make_literal(Value::real(0)))) == Rows{2});
  auto null = make_literal(Value::null_of(kInt));
  CHECK(in.select(make_compare(CompareOp::Eq, i, null)).empty());
  CHECK(in.select(make_compare(CompareOp::Eq, lit(1), lit(1))) == Rows{0, 1, 2, 3});
  CHECK(in.select(make_compare(CompareOp::Eq, lit(1), lit(2))).empty());
  CHECK_THROWS_AS(make_compare(CompareOp::Eq, i, s), Error);
}

TEST_CASE("expr: overflow") {
  const int64_t max = std::numeric_limits<int64_t>::max();
  Input in;
  in.add<int64_t>(kInt, {max, 1, {}, 5});  // the NULL hides INT64_MAX
  auto plus = make_arith(ArithOp::Add, make_column(0, kInt), lit(1));
  CHECK_THROWS_AS(in.eval(plus), Error);
  CHECK(in.eval(plus, {1, 2, 3}) == Strings{"2", "NULL", "6"});
  CHECK(in.eval(make_arith(ArithOp::Sub, make_column(0, kInt), lit(1))) ==
        Strings{std::to_string(max - 1), "0", "NULL", "4"});
  CHECK_THROWS_AS(in.eval(make_arith(ArithOp::Mul, make_column(0, kInt), lit(2))), Error);
  CHECK_THROWS_AS(in.eval(make_arith(ArithOp::Sub, lit(-2), lit(max))), Error);

  Input wide;
  int128 big = 1;
  for (int k = 0; k < 37; ++k) big *= 10;
  wide.add<int128>(Type::decimal(38, 0), {big, -big, 1, {}});
  auto c = make_column(0, Type::decimal(38, 0));
  CHECK_THROWS_AS(wide.eval(make_arith(ArithOp::Mul, c, lit(99))), Error);
  CHECK(wide.eval(make_arith(ArithOp::Mul, c, lit(99)), {2, 3}) == Strings{"99", "NULL"});
}

TEST_CASE("expr: decimal") {
  Input in;
  const Type price = Type::decimal(15, 2);
  in.add<int64_t>(price, {12345, -1, 999999999999999, {}});
  auto p = make_column(0, price);
  auto one_minus = make_arith(ArithOp::Sub, lit(1), p);
  CHECK(one_minus->type == Type::decimal(16, 2));
  CHECK(in.eval(one_minus) == Strings{"-122.45", "1.01", "-9999999999998.99", "NULL"});
  auto product = make_arith(ArithOp::Mul, p, one_minus);
  CHECK(product->type == Type::decimal(31, 4));
  CHECK(in.eval(product) == Strings{"-15116.4525", "-0.0101", "-99999999999989800000000000.0101", "NULL"});
  auto mixed = make_arith(ArithOp::Add, p, dec(5, 4, 3));
  CHECK(mixed->type == Type::decimal(17, 3));
  CHECK(in.eval(mixed)[0] == "123.455");
  CHECK(in.eval(make_arith(ArithOp::Div, p, lit(5)))[0] == "24.69");
  CHECK(in.select(make_compare(CompareOp::Gt, p, dec(1234, 4, 1))) == Rows{0, 2});
  auto wide = make_cast(p, Type::decimal(38, 20));
  CHECK(in.eval(wide)[1] == "-0.01000000000000000000");
  CHECK_THROWS_AS(make_arith(ArithOp::Mul, wide, wide), Error);
  // INTEGER arithmetic is done in 64 bits.
  Input ints;
  ints.add<int32_t>({TypeId::Int32}, {std::numeric_limits<int32_t>::max()});
  CHECK(ints.eval(make_arith(ArithOp::Add, make_column(0, {TypeId::Int32}), lit(1))) == Strings{"2147483648"});
}

TEST_CASE("expr: division and doubles") {
  Input in;
  in.add<int64_t>(kInt, {7, 0, -7});
  auto i = make_column(0, kInt);
  CHECK(in.eval(make_arith(ArithOp::Div, i, lit(2))) == Strings{"3.5", "0", "-3.5"});
  CHECK(in.eval(make_arith(ArithOp::Div, i, lit(0))) == Strings{"inf", "nan", "-inf"});
}

TEST_CASE("expr: selection") {
  // Constant, dense and selected inputs agree for every operator.
  Input in;
  std::vector<std::optional<int64_t>> a, b;
  for (int64_t k = 0; k < 200; ++k) {
    a.push_back(k % 7 == 0 ? std::nullopt : std::optional(k - 100));
    b.push_back(k % 11 == 0 ? std::nullopt : std::optional(int64_t{42}));
  }
  in.add<int64_t>(kInt, a);
  in.add<int64_t>(kInt, b);
  Rows odd;
  for (uint32_t k = 1; k < 200; k += 2) odd.push_back(k);
  auto x = make_column(0, kInt), y = make_column(1, kInt);
  for (auto op : {ArithOp::Add, ArithOp::Sub, ArithOp::Mul, ArithOp::Div}) {
    const auto dense = in.eval(make_arith(op, x, y));
    const auto selected = in.eval(make_arith(op, x, y), odd);
    const auto constant = in.eval(make_arith(op, x, lit(42)));
    for (uint32_t k = 0; k < odd.size(); ++k) CHECK(selected[k] == dense[odd[k]]);
    for (uint32_t k = 0; k < 200; ++k) CHECK(dense[k] == (b[k] ? constant[k] : "NULL"));
  }
  for (int op = 0; op < 6; ++op) {
    auto e = make_compare(static_cast<CompareOp>(op), x, y);
    const auto dense = in.eval(e);
    Rows expected;
    for (uint32_t k : odd) {
      if (dense[k] == "true") expected.push_back(k);
    }
    CHECK(in.select(e, odd) == expected);
  }
}
