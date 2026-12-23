// Logical types, single values and errors: the vocabulary of the public API.
#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace cq {

using int128 = __int128;
using uint128 = unsigned __int128;

enum class ErrorKind : uint8_t {
  InvalidSql,   // syntax, unknown names, type errors
  Unsupported,  // valid SQL or Parquet outside the engine's scope
  OutOfMemory,  // a reservation the query cannot do without was refused
  Io,           // reading data or writing spill files failed
  Execution,    // numeric overflow and the like
  Internal,
};

class Error : public std::runtime_error {
 public:
  Error(ErrorKind kind, const std::string& message) : std::runtime_error(message), kind(kind) {}
  ErrorKind kind;
};

enum class TypeId : uint8_t { Bool, Int32, Int64, Date, Decimal, Double, Varchar };

struct Type {
  TypeId id = TypeId::Int64;
  uint8_t precision = 0;  // decimals only
  uint8_t scale = 0;

  static Type decimal(int precision, int scale) {
    return {TypeId::Decimal, static_cast<uint8_t>(precision), static_cast<uint8_t>(scale)};
  }
  bool operator==(const Type&) const = default;
  bool is_integer() const { return id == TypeId::Int32 || id == TypeId::Int64; }
  bool is_numeric() const { return is_integer() || id == TypeId::Decimal || id == TypeId::Double; }
  std::string to_string() const;
};

// One value: a literal, a statistic or a result cell.
struct Value {
  Type type;
  bool null = true;
  int128 i = 0;    // Bool, integers, Date (days since 1970-01-01), Decimal (scaled)
  double d = 0;    // Double
  std::string s;   // Varchar

  static Value null_of(Type t) { return {t, true, 0, 0, {}}; }
  static Value integer(Type t, int128 v) { return {t, false, v, 0, {}}; }
  static Value real(double v) { return {{TypeId::Double}, false, 0, v, {}}; }
  static Value varchar(std::string v) { return {{TypeId::Varchar}, false, 0, 0, std::move(v)}; }
  bool operator==(const Value&) const = default;
  std::string to_string() const;
};

std::string int128_to_string(int128 v);
std::string decimal_to_string(int128 v, int scale);

// Proleptic Gregorian calendar, days since 1970-01-01.
int32_t date_from_civil(int year, int month, int day);
void civil_from_date(int32_t days, int& year, int& month, int& day);
std::string date_to_string(int32_t days);
int32_t parse_date(std::string_view text);  // throws InvalidSql

}  // namespace cq
