#include "cerberus/value.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>

namespace cq {

std::string Type::to_string() const {
  switch (id) {
    case TypeId::Bool: return "BOOLEAN";
    case TypeId::Int32: return "INTEGER";
    case TypeId::Int64: return "BIGINT";
    case TypeId::Date: return "DATE";
    case TypeId::Decimal: return "DECIMAL(" + std::to_string(precision) + "," + std::to_string(scale) + ")";
    case TypeId::Double: return "DOUBLE";
    case TypeId::Varchar: return "VARCHAR";
  }
  return "?";
}

std::string int128_to_string(int128 v) {
  uint128 u = v < 0 ? -static_cast<uint128>(v) : static_cast<uint128>(v);
  std::string s;
  do {
    s += static_cast<char>('0' + static_cast<int>(u % 10));
    u /= 10;
  } while (u != 0);
  if (v < 0) s += '-';
  std::reverse(s.begin(), s.end());
  return s;
}

std::string decimal_to_string(int128 v, int scale) {
  std::string s = int128_to_string(v);
  if (scale == 0) return s;
  const size_t sign = v < 0 ? 1 : 0;
  const size_t digits = s.size() - sign;
  const auto width = static_cast<size_t>(scale) + 1;
  if (digits < width) s.insert(sign, width - digits, '0');
  s.insert(s.size() - static_cast<size_t>(scale), 1, '.');
  return s;
}

int32_t date_from_civil(int year, int month, int day) {
  using namespace std::chrono;
  const year_month_day ymd{std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
                           std::chrono::day(static_cast<unsigned>(day))};
  if (!ymd.ok()) throw Error(ErrorKind::InvalidSql, "invalid date");
  return static_cast<int32_t>(sys_days(ymd).time_since_epoch().count());
}

void civil_from_date(int32_t days, int& year, int& month, int& day) {
  using namespace std::chrono;
  const year_month_day ymd{sys_days(std::chrono::days(days))};
  year = static_cast<int>(ymd.year());
  month = static_cast<int>(static_cast<unsigned>(ymd.month()));
  day = static_cast<int>(static_cast<unsigned>(ymd.day()));
}

std::string date_to_string(int32_t days) {
  int y, m, d;
  civil_from_date(days, y, m, d);
  char buf[48];
  std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", y, m, d);
  return buf;
}

int32_t parse_date(std::string_view text) {
  int part[3];
  const char* p = text.data();
  const char* end = p + text.size();
  for (int k = 0; k < 3; ++k) {
    auto [next, ec] = std::from_chars(p, end, part[k]);
    const bool separator_ok = k == 2 ? next == end : next != end && *next == '-';
    if (ec != std::errc() || part[k] < 0 || !separator_ok) {
      throw Error(ErrorKind::InvalidSql, "invalid date '" + std::string(text) + "'");
    }
    p = next + 1;
  }
  if (part[0] > 9999 || part[1] > 12 || part[2] > 31) {
    throw Error(ErrorKind::InvalidSql, "invalid date '" + std::string(text) + "'");
  }
  return date_from_civil(part[0], part[1], part[2]);
}

std::string Value::to_string() const {
  if (null) return "NULL";
  switch (type.id) {
    case TypeId::Bool: return i != 0 ? "true" : "false";
    case TypeId::Int32:
    case TypeId::Int64: return int128_to_string(i);
    case TypeId::Date: return date_to_string(static_cast<int32_t>(i));
    case TypeId::Decimal: return decimal_to_string(i, type.scale);
    case TypeId::Double: {
      if (d != d) return "nan";
      char buf[32];
      auto [end, ec] = std::to_chars(buf, buf + sizeof buf, d);
      return {buf, end};
    }
    case TypeId::Varchar: return s;
  }
  return "?";
}

}  // namespace cq
