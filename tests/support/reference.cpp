#include "support/reference.h"

#include <duckdb.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "common/vector.h"

namespace cq::ref {

struct DuckDb::Handles {
  duckdb_database db = nullptr;
  duckdb_connection connection = nullptr;
};

DuckDb::DuckDb(const std::string& path) : handles_(std::make_unique<Handles>()) {
  duckdb_config config = nullptr;
  duckdb_create_config(&config);
#ifdef __SANITIZE_THREAD__
  duckdb_set_config(config, "threads", "1");  // TSan cannot follow its own threads
#endif
  const auto opened = duckdb_open_ext(path.empty() ? nullptr : path.c_str(), &handles_->db, config, nullptr);
  duckdb_destroy_config(&config);
  if (opened != DuckDBSuccess ||
      duckdb_connect(handles_->db, &handles_->connection) != DuckDBSuccess) {
    throw std::runtime_error("cannot open DuckDB");
  }
}

DuckDb::~DuckDb() {
  duckdb_disconnect(&handles_->connection);
  duckdb_close(&handles_->db);
}

namespace {

int128 to_int128(duckdb_hugeint h) { return static_cast<int128>(h.upper) << 64 | h.lower; }

struct Column {
  duckdb_type type;
  duckdb_type internal;
  uint8_t precision = 0;
  uint8_t scale = 0;
};

Value read(const Column& c, const void* data, uint64_t row) {
  auto at = [&](auto tag) { return static_cast<const decltype(tag)*>(data)[row]; };
  switch (c.type) {
    case DUCKDB_TYPE_BOOLEAN: return Value::integer({TypeId::Bool}, at(bool{}));
    case DUCKDB_TYPE_TINYINT: return Value::integer({TypeId::Int32}, at(int8_t{}));
    case DUCKDB_TYPE_SMALLINT: return Value::integer({TypeId::Int32}, at(int16_t{}));
    case DUCKDB_TYPE_INTEGER: return Value::integer({TypeId::Int32}, at(int32_t{}));
    case DUCKDB_TYPE_BIGINT: return Value::integer({TypeId::Int64}, at(int64_t{}));
    case DUCKDB_TYPE_HUGEINT: return Value::integer(Type::decimal(38, 0), to_int128(at(duckdb_hugeint{})));
    case DUCKDB_TYPE_DATE: return Value::integer({TypeId::Date}, at(duckdb_date{}).days);
    case DUCKDB_TYPE_DOUBLE: return Value::real(at(double{}));
    case DUCKDB_TYPE_VARCHAR: {
      duckdb_string_t s = static_cast<const duckdb_string_t*>(data)[row];
      return Value::varchar({duckdb_string_t_data(&s), duckdb_string_t_length(s)});
    }
    case DUCKDB_TYPE_DECIMAL: {
      const Type t = Type::decimal(c.precision, c.scale);
      switch (c.internal) {
        case DUCKDB_TYPE_SMALLINT: return Value::integer(t, at(int16_t{}));
        case DUCKDB_TYPE_INTEGER: return Value::integer(t, at(int32_t{}));
        case DUCKDB_TYPE_BIGINT: return Value::integer(t, at(int64_t{}));
        default: return Value::integer(t, to_int128(at(duckdb_hugeint{})));
      }
    }
    default: throw std::runtime_error("reference: unhandled DuckDB type " + std::to_string(c.type));
  }
}

}  // namespace

Rows DuckDb::query(const std::string& sql) {
  duckdb_result result;
  if (duckdb_query(handles_->connection, sql.c_str(), &result) != DuckDBSuccess) {
    const char* message = duckdb_result_error(&result);
    std::string error = message ? message : "unknown DuckDB error";
    duckdb_destroy_result(&result);
    throw std::runtime_error(error);
  }
  std::unique_ptr<duckdb_result, void (*)(duckdb_result*)> guard(&result, duckdb_destroy_result);
  std::vector<Column> columns(duckdb_column_count(&result));
  for (size_t c = 0; c < columns.size(); ++c) {
    columns[c].type = duckdb_column_type(&result, c);
    duckdb_logical_type t = duckdb_column_logical_type(&result, c);
    if (columns[c].type == DUCKDB_TYPE_DECIMAL) {
      columns[c].internal = duckdb_decimal_internal_type(t);
      columns[c].precision = duckdb_decimal_width(t);
      columns[c].scale = duckdb_decimal_scale(t);
    }
    duckdb_destroy_logical_type(&t);
  }
  Rows rows;
  while (duckdb_data_chunk chunk = duckdb_fetch_chunk(result)) {
    std::unique_ptr<duckdb_data_chunk, void (*)(duckdb_data_chunk*)> chunk_guard(&chunk, duckdb_destroy_data_chunk);
    const uint64_t n = duckdb_data_chunk_get_size(chunk);
    if (n == 0) break;
    const size_t first = rows.size();
    rows.resize(first + n, std::vector<Value>(columns.size()));
    for (size_t c = 0; c < columns.size(); ++c) {
      duckdb_vector v = duckdb_data_chunk_get_vector(chunk, c);
      const uint64_t* valid = duckdb_vector_get_validity(v);
      const void* data = duckdb_vector_get_data(v);
      for (uint64_t r = 0; r < n; ++r) {
        if (valid == nullptr || duckdb_validity_row_is_valid(const_cast<uint64_t*>(valid), r)) {
          rows[first + r][c] = read(columns[c], data, r);
        }
      }
    }
  }
  return rows;
}

void DuckDb::append(const std::string& table, const Rows& rows) {
  duckdb_appender a;
  const auto check = [&](duckdb_state state) {
    if (state == DuckDBSuccess) return;
    const char* message = duckdb_appender_error(a);
    const std::string error = message ? message : "append failed";
    duckdb_appender_destroy(&a);
    throw std::runtime_error(error);
  };
  check(duckdb_appender_create(handles_->connection, nullptr, table.c_str(), &a));
  for (const auto& row : rows) {
    for (const Value& v : row) {
      if (v.null) {
        check(duckdb_append_null(a));
        continue;
      }
      switch (v.type.id) {
        case TypeId::Bool: check(duckdb_append_bool(a, v.i != 0)); break;
        case TypeId::Int32: check(duckdb_append_int32(a, static_cast<int32_t>(v.i))); break;
        case TypeId::Int64: check(duckdb_append_int64(a, static_cast<int64_t>(v.i))); break;
        case TypeId::Date: check(duckdb_append_date(a, {static_cast<int32_t>(v.i)})); break;
        case TypeId::Double: check(duckdb_append_double(a, v.d)); break;
        case TypeId::Decimal:
        case TypeId::Varchar: {  // decimals are cast from their exact text
          const std::string text = v.to_string();
          check(duckdb_append_varchar_length(a, text.data(), text.size()));
        }
      }
    }
    check(duckdb_appender_end_row(a));
  }
  check(duckdb_appender_close(a));
  duckdb_appender_destroy(&a);
}

namespace {

int scale_of(const Value& v) { return v.type.id == TypeId::Decimal ? v.type.scale : 0; }

// Order on everything but doubles, which all compare equal here.
int compare_exact(const Value& a, const Value& b) {
  if (a.null || b.null) return static_cast<int>(a.null) - static_cast<int>(b.null);
  if (a.type.id == TypeId::Double || b.type.id == TypeId::Double) return 0;
  if (a.type.id == TypeId::Varchar) return a.s.compare(b.s) < 0 ? -1 : a.s != b.s;
  return a.i < b.i ? -1 : a.i > b.i;
}

int compare_exact(const std::vector<Value>& a, const std::vector<Value>& b) {
  for (size_t c = 0; c < a.size(); ++c) {
    if (int d = compare_exact(a[c], b[c])) return d;
  }
  return 0;
}

bool close(double a, double b) {
  if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
  if (a == b) return true;
  if (std::isinf(a) || std::isinf(b)) return false;
  return std::fabs(a - b) <= 1e-9 * std::max({1.0, std::fabs(a), std::fabs(b)});
}

bool doubles_close(const std::vector<Value>& a, const std::vector<Value>& b) {
  for (size_t c = 0; c < a.size(); ++c) {
    if (!a[c].null && a[c].type.id == TypeId::Double && !close(a[c].d, b[c].d)) return false;
  }
  return true;
}

std::string show(const std::vector<Value>& row) {
  std::string s = "(";
  for (size_t c = 0; c < row.size(); ++c) s += (c ? ", " : "") + row[c].to_string();
  return s + ")";
}

std::vector<const std::vector<Value>*> sorted(const Rows& rows) {
  std::vector<const std::vector<Value>*> out;
  for (const auto& r : rows) out.push_back(&r);
  std::sort(out.begin(), out.end(), [](auto* a, auto* b) {
    if (int d = compare_exact(*a, *b)) return d < 0;
    for (size_t c = 0; c < a->size(); ++c) {
      if ((*a)[c].null || (*a)[c].type.id != TypeId::Double) continue;
      if (int d = compare_double((*a)[c].d, (*b)[c].d)) return d < 0;
    }
    return false;
  });
  return out;
}

}  // namespace

std::string compare(const Rows& ours, const Rows& expected, const std::vector<OrderKey>& order) {
  if (ours.size() != expected.size()) {
    std::string s = std::to_string(ours.size()) + " rows, expected " + std::to_string(expected.size());
    if (!ours.empty()) s += "; our first row " + show(ours[0]);
    if (!expected.empty()) s += "; expected first row " + show(expected[0]);
    return s;
  }
  if (ours.empty()) return "";
  if (ours[0].size() != expected[0].size()) return "different number of columns";
  for (size_t c = 0; c < ours[0].size(); ++c) {
    const Value &a = ours[0][c], &b = expected[0][c];
    const auto kind = [](const Value& v) {
      return v.type.is_integer() || v.type.id == TypeId::Decimal ? TypeId::Decimal : v.type.id;
    };
    // A NULL from the reference carries no type.
    if (!a.null && !b.null && (kind(a) != kind(b) || scale_of(a) != scale_of(b))) {
      return "column " + std::to_string(c) + " has type " + a.type.to_string() + ", expected " + b.type.to_string();
    }
  }
  for (size_t r = 1; r < ours.size(); ++r) {
    for (const OrderKey& k : order) {
      const Value &a = ours[r - 1][k.column], &b = ours[r][k.column];
      int d = compare_exact(a, b);
      if (d == 0 && !a.null && a.type.id == TypeId::Double) d = compare_double(a.d, b.d);
      if (k.descending && !a.null && !b.null) d = -d;
      if (d < 0) break;
      if (d > 0) return "rows " + std::to_string(r - 1) + " and " + std::to_string(r) + " are out of order: " + show(ours[r - 1]) + ", " + show(ours[r]);
    }
  }
  const auto a = sorted(ours);
  const auto b = sorted(expected);
  for (size_t from = 0; from < a.size();) {
    // Rows that agree on all exact columns form a block. Within it, doubles
    // that differ in the last bits may have sorted differently, so match greedily.
    size_t to = from;
    while (to < b.size() && compare_exact(*b[from], *b[to]) == 0) ++to;
    std::vector<bool> taken(to - from);
    for (size_t r = from; r < to; ++r) {
      if (compare_exact(*a[r], *b[r]) != 0) return "row " + show(*a[r]) + ", expected " + show(*b[r]);
      size_t m = r;
      if (taken[r - from] || !doubles_close(*a[r], *b[r])) {
        for (m = from; m < to && (taken[m - from] || !doubles_close(*a[r], *b[m])); ++m) {
        }
      }
      if (m == to) return "row " + show(*a[r]) + ", expected " + show(*b[r]);
      taken[m - from] = true;
    }
    from = to;
  }
  return "";
}

}  // namespace cq::ref
