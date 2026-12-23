#include "case.h"

#include <sstream>
#include <algorithm>
#include <limits>

namespace cq::fuzz {
namespace {

std::string literal(const Value& v) {
  if (v.null) return "NULL";
  switch (v.type.id) {
    case TypeId::Varchar: return "'" + v.s + "'";  // generated strings hold no quotes
    case TypeId::Date: return "DATE '" + v.to_string() + "'";
    case TypeId::Double: return v.to_string() + "::DOUBLE";
    default: return v.to_string();
  }
}

class Generator {
 public:
  explicit Generator(uint64_t seed) : r_(seed) {}

  Case run() {
    const size_t num_tables = 1 + r_.below(3);
    for (size_t t = 0; t < num_tables; ++t) c_.tables.push_back(table(t));
    query();
    const size_t num_configs = 3;
    for (size_t k = 0; k < num_configs; ++k) {
      c_.configs.push_back(config());
      // Mostly just above the minimum, where everything has to spill.
      c_.headroom.push_back(r_.chance(25) ? 0 : 1 + r_.unit() * (r_.chance(60) ? 0.3 : 3));
    }
    return std::move(c_);
  }

 private:
  // --- data ---

  Type type() {
    static const std::vector<Type> types = {
        {TypeId::Int64},       {TypeId::Int64},        {TypeId::Int64},        {TypeId::Int32},       {TypeId::Int32},
        {TypeId::Varchar},     {TypeId::Varchar},      {TypeId::Varchar},      {TypeId::Date},        {TypeId::Bool},
        {TypeId::Double},      Type::decimal(4, 1),    Type::decimal(9, 2),    Type::decimal(15, 2),  Type::decimal(18, 6),
        Type::decimal(25, 3),  Type::decimal(38, 4)};
    return r_.pick(types);
  }

  // One value out of `distinct`, favouring small k when skewed.
  Value value(Type t, uint64_t k, bool extremes) {
    const auto n = static_cast<int64_t>(k);
    const int64_t sign = k % 2 ? -1 : 1;
    if (extremes && r_.chance(20)) {
      switch (t.id) {
        case TypeId::Int64: return Value::integer(t, r_.chance(50) ? std::numeric_limits<int64_t>::max() : std::numeric_limits<int64_t>::min() + 1);
        case TypeId::Int32: return Value::integer(t, r_.chance(50) ? std::numeric_limits<int32_t>::max() : std::numeric_limits<int32_t>::min() + 1);
        case TypeId::Varchar: return Value::varchar(r_.chance(50) ? "" : std::string(1 + r_.below(600), 'z'));
        case TypeId::Decimal: {
          int128 top = 1;
          for (int i = 0; i < t.precision; ++i) top *= 10;
          return Value::integer(t, r_.chance(50) ? top - 1 : 1 - top);
        }
        default: break;
      }
    }
    switch (t.id) {
      case TypeId::Bool: return Value::integer(t, n % 2);
      case TypeId::Int32:
      case TypeId::Int64: return Value::integer(t, sign * n);
      case TypeId::Date: return Value::integer(t, 9000 + n);
      case TypeId::Decimal: return Value::integer(t, sign * (n * 37 % 9999));
      case TypeId::Double: return Value::real(static_cast<double>(sign * n) / 8);  // sums stay exact
      case TypeId::Varchar: break;
    }
    std::string s = "s" + std::to_string(n);
    if (n % 5 == 0) s += std::string(static_cast<size_t>(n % 40), 'x');
    return Value::varchar(s);
  }

  Table table(size_t index) {
    Table t;
    t.name = "t" + std::to_string(index);
    const size_t columns = 2 + r_.below(5);
    static const std::vector<uint64_t> sizes = {0, 1, 5, 60, 60, 400, 400, 1500, 4000, 15000};
    const uint64_t size = r_.pick(sizes);
    const uint64_t rows = size == 0 ? 0 : 1 + r_.below(size);
    t.rows.assign(rows, {});
    const bool v2 = r_.chance(30);
    for (size_t c = 0; c < columns; ++c) {
      Column col{"c" + std::to_string(c), c == 0 ? Type{TypeId::Int64} : type()};
      static const std::vector<uint64_t> distincts = {1, 3, 10, 50, 300, 5000};
      const uint64_t distinct = r_.pick(distincts);
      const int nulls = r_.chance(40) ? 0 : r_.chance(5) ? 100 : static_cast<int>(r_.below(40));
      const bool skewed = r_.chance(40), sorted = r_.chance(20);
      // DuckDB's v2 writer packs INTEGER deltas in up to 33 bits, which Arrow
      // rejects as malformed, so extreme values there would only test that.
      const bool extremes = r_.chance(8) && !(v2 && col.type.id == TypeId::Int32);
      for (uint64_t i = 0; i < rows; ++i) {
        double u = r_.unit();
        if (skewed) u = u * u * u * u;
        uint64_t k = static_cast<uint64_t>(u * static_cast<double>(distinct));
        if (sorted) k = i * distinct / rows;  // clustered: lets min/max statistics prune
        t.rows[i].push_back(r_.chance(nulls) ? Value::null_of(col.type) : value(col.type, k, extremes));
      }
      t.columns.push_back(std::move(col));
    }
    static const std::vector<std::string> groups = {"2048", "2048", "4096", "100000"};
    static const std::vector<std::string> compressions = {"snappy", "zstd", "uncompressed"};
    t.copy_options = "ROW_GROUP_SIZE " + r_.pick(groups) + ", COMPRESSION " + r_.pick(compressions) +
                     (v2 ? ", PARQUET_VERSION v2" : "");
    return t;
  }

  // --- expressions ---

  static Expression column(const std::string& alias, const Column& c) { return {alias + "." + c.name, c.type, {}}; }

  std::vector<Expression> columns_where(bool (*accept)(Type)) const {
    std::vector<Expression> out;
    for (const auto& e : scope_) {
      if (accept(e.type)) out.push_back(e);
    }
    return out;
  }

  // A literal near the values that occur in columns of this type.
  Expression constant(Type t) {
    const auto k = static_cast<uint64_t>(r_.unit() * r_.unit() * 300);
    return {literal(value(t, k, false)), t, {}};
  }

  Expression number(int depth) {
    const auto numbers = columns_where([](Type t) { return t.is_numeric(); });
    if (depth <= 0 || numbers.empty() || r_.chance(50)) {
      if (!numbers.empty() && r_.chance(80)) return r_.pick(numbers);
      return {std::to_string(r_.between(-20, 20)), {TypeId::Int64}, {}};
    }
    Expression a = number(depth - 1), b = number(depth - 1);
    static const std::vector<std::string> ops = {"+", "-", "*"};
    const std::string op = r_.pick(ops);
    // Only the class matters here: does the result stay a decimal?
    const bool real = a.type.id == TypeId::Double || b.type.id == TypeId::Double;
    const bool decimal = a.type.id == TypeId::Decimal || b.type.id == TypeId::Decimal;
    int scale = 0;
    if (decimal) {
      const int sa = a.type.id == TypeId::Decimal ? a.type.scale : 0, sb = b.type.id == TypeId::Decimal ? b.type.scale : 0;
      scale = op == "*" ? sa + sb : std::max(sa, sb);
    }
    const Type t = real ? Type{TypeId::Double} : decimal ? Type::decimal(38, scale) : Type{TypeId::Int64};
    Expression e{"($0 " + op + " $1)", t, {std::move(a), std::move(b)}};
    e.inexact = real;
    return e;
  }

  // DuckDB rounds when two decimals have no exact common type of 38 digits
  // (DECIMAL(38,4) = DECIMAL(18,6)); the engine compares them exactly.
  static bool comparable(Type a, Type b) {
    const auto whole = [](Type t) { return t.id == TypeId::Decimal ? t.precision - t.scale : 19; };
    const bool decimal = a.id == TypeId::Decimal || b.id == TypeId::Decimal;
    return !decimal || std::max(whole(a), whole(b)) + std::max(a.scale, b.scale) <= 38;
  }

  Expression comparison() {
    static const std::vector<std::string> ops = {"=", "=", "<>", "<", "<=", ">", ">="};
    if (r_.chance(20)) {
      Expression a = number(1), b = number(1);
      // Equality on computed doubles is as good as random; keep it out.
      if (!a.any_inexact() && !b.any_inexact() && comparable(a.type, b.type)) return {"$0 " + r_.pick(ops) + " $1", {TypeId::Bool}, {a, b}};
    }
    const Expression c = r_.pick(scope_);
    if (r_.chance(15)) return {r_.chance(50) ? "$0 IS NULL" : "$0 IS NOT NULL", {TypeId::Bool}, {c}};
    if (r_.chance(15)) return {std::string("$0 ") + (r_.chance(30) ? "NOT " : "") + "BETWEEN $1 AND $2", {TypeId::Bool}, {c, constant(c.type), constant(c.type)}};
    if (r_.chance(15)) return {std::string("$0 ") + (r_.chance(30) ? "NOT " : "") + "IN ($1, $2, $3)", {TypeId::Bool}, {c, constant(c.type), constant(c.type), constant(c.type)}};
    std::vector<Expression> same;
    for (const auto& e : scope_) {
      if (e.type == c.type) same.push_back(e);
    }
    return {"$0 " + r_.pick(ops) + " $1", {TypeId::Bool}, {c, r_.chance(25) ? r_.pick(same) : constant(c.type)}};
  }

  Expression condition(int depth) {
    if (depth <= 0 || r_.chance(60)) return comparison();
    if (r_.chance(25)) return {"(NOT $0)", {TypeId::Bool}, {condition(depth - 1)}};
    return {r_.chance(40) ? "($0 AND $1)" : "($0 OR $1)", {TypeId::Bool}, {condition(depth - 1), condition(depth - 1)}};
  }

  Expression item() {
    if (r_.chance(65)) return r_.pick(scope_);
    if (r_.chance(20)) return condition(1);
    if (r_.chance(20)) {
      Expression e{"$0 / $1", {TypeId::Double}, {number(0), number(0)}};
      e.inexact = true;
      return e;
    }
    return number(2);
  }

  Expression aggregate() {
    if (r_.chance(25)) return {"count(*)", {TypeId::Int64}, {}};
    Expression arg = r_.chance(75) ? r_.pick(scope_) : number(1);
    static const std::vector<std::string> any = {"count", "min", "max"};
    static const std::vector<std::string> numeric = {"count", "min", "max", "sum", "sum", "avg"};
    const std::string fn = r_.pick(arg.type.is_numeric() ? numeric : any);
    Type t = arg.type;
    if (fn == "count") t = {TypeId::Int64};
    if (fn == "avg") t = {TypeId::Double};
    if (fn == "sum" && t.id != TypeId::Double) t = Type::decimal(38, t.id == TypeId::Decimal ? t.scale : 0);
    Expression e{fn + "($0)", t, {arg}};
    e.inexact = fn == "avg" || (fn == "sum" && t.id == TypeId::Double);
    return e;
  }

  // --- query ---

  static bool joinable(Type a, Type b) {
    if (a.id == b.id && a.id != TypeId::Double) return comparable(a, b);
    return a.is_integer() && b.is_integer();
  }

  void add_source(size_t table, Source::Kind kind) {
    Query& q = c_.query;
    Source s{table, "a" + std::to_string(q.from.size()), kind, {}};
    std::vector<Expression> mine;
    for (const auto& c : c_.tables[table].columns) mine.push_back(column(s.alias, c));
    if (!q.from.empty()) {
      const size_t keys = r_.chance(5) && kind != Source::Left ? 0 : r_.chance(80) ? 1 : 2;
      std::vector<Expression>& target = kind == Source::Comma ? q.where : s.on;
      for (size_t k = 0; k < keys; ++k) {
        for (int attempt = 0; attempt < 20; ++attempt) {
          const Expression &l = r_.pick(scope_), &r = r_.pick(mine);
          if (!joinable(l.type, r.type) || (l.type.id == TypeId::Bool && attempt < 19)) continue;
          target.push_back(r_.chance(50) ? Expression{"$0 = $1", {TypeId::Bool}, {l, r}} : Expression{"$0 = $1", {TypeId::Bool}, {r, l}});
          break;
        }
      }
      if (s.on.empty() && kind != Source::Comma) s.kind = Source::Comma;
      if (s.kind != Source::Comma && r_.chance(25)) {
        // A filter on the new table is valid in ON for both kinds of join.
        const Expression c = r_.pick(mine);
        s.on.push_back({"$0 >= $1", {TypeId::Bool}, {c, constant(c.type)}});
      }
    }
    q.from.push_back(std::move(s));
    scope_.insert(scope_.end(), mine.begin(), mine.end());
  }

  void query() {
    Query& q = c_.query;
    add_source(r_.below(c_.tables.size()), Source::Comma);
    const size_t joins = r_.chance(35) ? 0 : 1 + r_.below(3);
    for (size_t j = 0; j < joins; ++j) {
      const uint64_t k = r_.below(10);
      add_source(r_.below(c_.tables.size()), k < 4 ? Source::Comma : k < 7 ? Source::Inner : Source::Left);
    }
    // Comma binds weaker than JOIN, so ON may only see its own join tree:
    // list the comma items first. ON conditions of moved items stay valid only
    // if they refer to items before them.
    std::stable_partition(q.from.begin(), q.from.end(), [](const Source& s) { return s.kind == Source::Comma; });
    size_t commas = 0;
    for (const auto& s : q.from) commas += s.kind == Source::Comma;
    if (commas > 1 && commas < q.from.size()) {
      // Written as CROSS-free INNER JOINs with the conditions left in WHERE is
      // not possible; turn explicit joins into a single tree instead.
      for (auto& s : q.from) {
        if (s.kind == Source::Inner) {
          for (auto& e : s.on) q.where.push_back(e);
          s.on.clear();
          s.kind = Source::Comma;
        }
      }
      std::erase_if(q.from, [&](const Source& s) {
        if (s.kind != Source::Left) return false;
        drop_alias(s.alias);
        return true;
      });
    }
    for (uint64_t k = r_.below(3); k > 0; --k) q.where.push_back(condition(2));
    if (r_.chance(15)) {
      const Expression v = r_.pick(scope_);
      const size_t t = r_.below(c_.tables.size());
      for (const auto& col : c_.tables[t].columns) {
        if (!joinable(v.type, col.type)) continue;
        Query::InSubquery in{v, t, col.name, {}};
        if (r_.chance(50)) in.where.push_back({"$0 <= $1", {TypeId::Bool}, {{col.name, col.type, {}}, constant(col.type)}});
        q.in = std::move(in);
        break;
      }
    }

    q.grouped = r_.chance(50);
    if (q.grouped) {
      q.groups = r_.below(4);
      for (size_t g = 0; g < q.groups; ++g) {
        Expression e = r_.chance(80) ? r_.pick(scope_) : item();
        if (e.any_inexact()) e = r_.pick(scope_);
        q.select.push_back(std::move(e));
      }
      for (size_t a = q.groups == 0 ? 1 + r_.below(4) : r_.below(5); a > 0; --a) q.select.push_back(aggregate());
      if (q.select.empty()) q.select.push_back(aggregate());
      if (r_.chance(25)) {
        Expression a = aggregate();
        if (!a.any_inexact()) q.having.push_back({"$0 >= $1", {TypeId::Bool}, {a, constant(a.type)}});
      }
    } else {
      for (size_t k = 1 + r_.below(5); k > 0; --k) q.select.push_back(item());
      q.distinct = r_.chance(15) && std::none_of(q.select.begin(), q.select.end(), [](auto& e) { return e.any_inexact(); });
    }

    if (r_.chance(50)) {
      std::vector<size_t> items;
      for (size_t i = 0; i < q.select.size(); ++i) items.insert(items.begin() + static_cast<std::ptrdiff_t>(r_.below(items.size() + 1)), i);
      const bool exact = std::none_of(q.select.begin(), q.select.end(), [](auto& e) { return e.any_inexact(); });
      const bool limit = exact && r_.chance(50);
      // LIMIT needs an order without ties: all columns, so tied rows are equal.
      const size_t keys = limit ? items.size() : 1 + r_.below(items.size());
      for (size_t k = 0; k < keys; ++k) q.order.push_back({items[k], r_.chance(40), r_.chance(20)});
      if (limit) {
        static const std::vector<uint64_t> limits = {0, 1, 3, 10, 100, 5000};
        q.limit = r_.pick(limits);
        if (r_.chance(25)) q.offset = r_.below(30);
      }
    }
  }

  void drop_alias(const std::string& alias) {
    std::erase_if(scope_, [&](const Expression& e) { return e.mentions(alias); });
    std::erase_if(c_.query.where, [&](const Expression& e) { return e.mentions(alias); });
  }

  QueryConfig config() {
    QueryConfig q;
    static const std::vector<uint32_t> sizes = {1, 7, 2048, 0};
    q.batch_size = r_.pick(sizes);
    if (q.batch_size == 0) q.batch_size = static_cast<uint32_t>(1 + r_.below(5000));
    q.threads = static_cast<uint32_t>(r_.chance(40) ? 1 : 2 + r_.below(7));
    if (r_.chance(60)) {
      const bool off = r_.chance(40);  // all off, or a random subset
      q.rules = {!off && r_.chance(50), !off && r_.chance(50), !off && r_.chance(50), !off && r_.chance(50)};
    }
    if (r_.chance(8)) {
      q.faults.spill_fail_after = r_.below(uint64_t{1} << r_.below(21));
      q.faults.disk_full = r_.chance(50);
    }
    if (r_.chance(8)) q.faults.refuse_reservation = 1 + r_.below(uint64_t{1} << r_.below(11));
    return q;
  }

  Random r_;
  Case c_;
  std::vector<Expression> scope_;
};

// "expression = column of another FROM item", which is all a hash join can use.
bool is_join_key(const Expression& e) {
  if (e.text != "$0 = $1" || !e.args[1].args.empty() || e.args[1].text.front() != 'a') return false;
  return !e.args[0].mentions(e.args[1].text.substr(0, e.args[1].text.find('.')));
}

std::string conjunction(const std::vector<Expression>& all) {
  std::string s;
  for (const auto& e : all) s += (s.empty() ? "" : " AND ") + e.sql();
  return s;
}

}  // namespace

std::string Expression::sql() const {
  std::string s;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '$') s += args[static_cast<size_t>(text[++i] - '0')].sql();
    else s += text[i];
  }
  return s;
}

bool Expression::mentions(const std::string& alias) const {
  if (args.empty()) return text.starts_with(alias + ".");
  return std::any_of(args.begin(), args.end(), [&](auto& a) { return a.mentions(alias); });
}

bool Expression::any_inexact() const {
  return inexact || std::any_of(args.begin(), args.end(), [](auto& a) { return a.any_inexact(); });
}

std::string Case::from(size_t sources, bool keys_only) const {
  std::string s = " FROM ";
  for (size_t i = 0; i < sources; ++i) {
    const Source& f = query.from[i];
    static const char* separators[] = {", ", " JOIN ", " LEFT JOIN "};
    if (i > 0) s += separators[f.kind];
    s += tables[f.table].name + " " + f.alias;
    if (i == 0 || f.kind == Source::Comma) continue;
    std::vector<Expression> on;
    std::copy_if(f.on.begin(), f.on.end(), std::back_inserter(on), [&](auto& e) { return !keys_only || is_join_key(e); });
    s += " ON " + (on.empty() ? "true" : conjunction(on));
  }
  return s;
}

uint64_t Case::cross_product() const {
  uint64_t rows = 1;
  for (const auto& source : query.from) rows *= std::max<size_t>(tables[source.table].rows.size(), 1);
  return rows;
}

std::string Case::join_prefix(size_t sources) const {
  std::vector<Expression> equalities;
  for (const auto& e : query.where) {
    if (!is_join_key(e)) continue;
    bool later = false;
    for (size_t i = sources; i < query.from.size(); ++i) later |= e.mentions(query.from[i].alias);
    if (!later) equalities.push_back(e);
  }
  return from(sources, true) + (equalities.empty() ? "" : " WHERE " + conjunction(equalities));
}

std::string Case::from_where() const {
  std::string s = from(query.from.size());
  std::string where = conjunction(query.where);
  if (query.in) {
    where += (where.empty() ? "" : " AND ") + query.in->value.sql() + " IN (SELECT " + query.in->column + " FROM " +
             tables[query.in->table].name + (query.in->where.empty() ? "" : " WHERE " + conjunction(query.in->where)) + ")";
  }
  return s + (where.empty() ? "" : " WHERE " + where);
}

std::string Case::sql() const {
  std::string s = query.distinct ? "SELECT DISTINCT " : "SELECT ";
  for (size_t i = 0; i < query.select.size(); ++i) s += (i ? ", " : "") + query.select[i].sql() + " AS r" + std::to_string(i);
  s += from_where();
  for (size_t g = 0; g < query.groups; ++g) s += (g ? ", " : " GROUP BY ") + std::to_string(g + 1);
  if (!query.having.empty()) s += " HAVING " + conjunction(query.having);
  for (size_t k = 0; k < query.order.size(); ++k) {
    const auto& o = query.order[k];
    s += (k ? ", r" : " ORDER BY r") + std::to_string(o.item) + (o.descending ? " DESC" : "") + (o.nulls_first ? " NULLS FIRST" : " NULLS LAST");
  }
  if (query.limit) s += " LIMIT " + std::to_string(*query.limit);
  if (query.offset) s += " OFFSET " + std::to_string(query.offset);
  return s;
}

std::string Case::create_sql() const {
  std::string s;
  for (const auto& t : tables) {
    s += "CREATE OR REPLACE TABLE " + t.name + " (";
    for (size_t c = 0; c < t.columns.size(); ++c) s += (c ? ", " : "") + t.columns[c].name + " " + t.columns[c].type.to_string();
    s += ");\n";
  }
  return s;
}

std::string Case::insert_sql() const {
  std::string s;
  for (const auto& t : tables) {
    for (size_t r = 0; r < t.rows.size(); ++r) {
      s += (r % 500 == 0 ? "INSERT INTO " + t.name + " VALUES (" : ", (");
      for (size_t c = 0; c < t.rows[r].size(); ++c) s += (c ? ", " : "") + literal(t.rows[r][c]);
      s += r % 500 == 499 || r + 1 == t.rows.size() ? ");\n" : ")";
    }
  }
  return s;
}

Case generate(uint64_t seed) { return Generator(seed).run(); }

std::string to_string(const QueryConfig& c) {
  std::string s = "--batch-size " + std::to_string(c.batch_size) + " --threads " + std::to_string(c.threads);
  if (!c.rules.filter_pushdown) s += " --without filter_pushdown";
  if (!c.rules.projection_pushdown) s += " --without projection_pushdown";
  if (!c.rules.row_group_skipping) s += " --without row_group_skipping";
  if (!c.rules.join_order) s += " --without join_order";
  if (c.memory_limit > 0) s += " --memory-limit " + std::to_string(c.memory_limit);
  if (c.faults.spill_fail_after != UINT64_MAX) s += " --spill-fail-after " + std::to_string(c.faults.spill_fail_after);
  if (c.faults.disk_full) s += " --disk-full yes";
  if (c.faults.refuse_reservation > 0) s += " --refuse-reservation " + std::to_string(c.faults.refuse_reservation);
  return s;
}

QueryConfig parse_config(const std::string& text) {
  QueryConfig c;
  c.threads = 1;
  std::istringstream in(text);
  for (std::string name, value; in >> name >> value;) {
    if (name == "--batch-size") c.batch_size = static_cast<uint32_t>(std::stoul(value));
    else if (name == "--threads") c.threads = static_cast<uint32_t>(std::stoul(value));
    else if (name == "--memory-limit") c.memory_limit = std::stoull(value);
    else if (name == "--spill-fail-after") c.faults.spill_fail_after = std::stoull(value);
    else if (name == "--disk-full") c.faults.disk_full = true;
    else if (name == "--refuse-reservation") c.faults.refuse_reservation = std::stoull(value);
    else if (value == "filter_pushdown") c.rules.filter_pushdown = false;
    else if (value == "projection_pushdown") c.rules.projection_pushdown = false;
    else if (value == "row_group_skipping") c.rules.row_group_skipping = false;
    else if (value == "join_order") c.rules.join_order = false;
    else throw std::runtime_error("unknown setting " + name);
  }
  return c;
}

}  // namespace cq::fuzz
