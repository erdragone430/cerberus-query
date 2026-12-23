// Columnar batches: typed arrays, a validity bitmap and a selection vector.
#pragma once
#include <cstring>
#include <string_view>
#include <type_traits>
#include <vector>

#include "cerberus/value.h"
#include "memory/memory_manager.h"

namespace cq {

using std::string_view;

// Physical representation of a logical type.
enum class Phys : uint8_t { I8, I32, I64, I128, F64, Str };

constexpr Phys phys(Type t) {
  switch (t.id) {
    case TypeId::Bool: return Phys::I8;
    case TypeId::Int32:
    case TypeId::Date: return Phys::I32;
    case TypeId::Int64: return Phys::I64;
    case TypeId::Decimal: return t.precision <= 18 ? Phys::I64 : Phys::I128;
    case TypeId::Double: return Phys::F64;
    case TypeId::Varchar: return Phys::Str;
  }
  return Phys::I64;
}

constexpr size_t width(Phys p) {
  switch (p) {
    case Phys::I8: return 1;
    case Phys::I32: return 4;
    case Phys::I64:
    case Phys::F64: return 8;
    case Phys::I128:
    case Phys::Str: return 16;
  }
  return 0;
}

// Calls f with a value-initialized object of the C++ type behind p, so that the
// type switch happens once per batch and the loop inside f is specialized.
template <class F>
decltype(auto) dispatch(Phys p, F&& f) {
  switch (p) {
    case Phys::I8: return f(int8_t{});
    case Phys::I32: return f(int32_t{});
    case Phys::I64: return f(int64_t{});
    case Phys::I128: return f(int128{});
    case Phys::F64: return f(double{});
    case Phys::Str: break;
  }
  return f(string_view{});
}

// Bitmaps: bit i set means row i is valid.
constexpr size_t bitmap_words(size_t rows) { return (rows + 63) / 64; }
inline bool get_bit(const uint64_t* bits, size_t i) { return (bits[i >> 6] >> (i & 63)) & 1; }
inline void set_bit(uint64_t* bits, size_t i) { bits[i >> 6] |= uint64_t{1} << (i & 63); }
inline void clear_bit(uint64_t* bits, size_t i) { bits[i >> 6] &= ~(uint64_t{1} << (i & 63)); }
inline void set_all(uint64_t* bits, size_t rows) { std::memset(bits, 0xff, bitmap_words(rows) * 8); }
inline void clear_all(uint64_t* bits, size_t rows) { std::memset(bits, 0, bitmap_words(rows) * 8); }

// A view of one column. The memory belongs to whoever produced the batch and
// stays valid until the consumer's push() returns.
struct Vector {
  Type type;
  const void* data = nullptr;
  const uint64_t* valid = nullptr;  // nullptr: no NULLs
  bool constant = false;            // every row has the value (and validity) of row 0

  template <class T>
  const T* as() const { return static_cast<const T*>(data); }
  bool is_valid(size_t row) const { return valid == nullptr || get_bit(valid, constant ? 0 : row); }
  Value value(size_t row) const;
};

struct Batch {
  std::vector<Vector> columns;
  uint32_t rows = 0;              // physical length of the columns
  const uint32_t* sel = nullptr;  // selected rows, ascending; nullptr: all
  uint32_t active = 0;            // number of selected rows

  uint32_t row(uint32_t k) const { return sel ? sel[k] : k; }
};

// Calls f(row) for each selected row.
template <class F>
inline void for_rows(const uint32_t* sel, uint32_t n, F&& f) {
  if (sel) {
    for (uint32_t k = 0; k < n; ++k) f(sel[k]);
  } else {
    for (uint32_t i = 0; i < n; ++i) f(i);
  }
}

// Owned, tracked storage for one output column.
class VectorBuffer {
 public:
  VectorBuffer() = default;
  VectorBuffer(MemoryClient& client, Type type, uint32_t capacity)
      : type_(type),
        data_(client, width(phys(type)) * capacity),
        valid_(client, bitmap_words(capacity) * 8) {}

  static size_t memory(Type type, uint32_t capacity) { return width(phys(type)) * capacity + bitmap_words(capacity) * 8; }

  Type type() const { return type_; }
  template <class T>
  T* as() const { return data_.as<T>(); }
  uint64_t* valid() const { return valid_.as<uint64_t>(); }
  Vector view(bool has_nulls) const { return {type_, data_.data(), has_nulls ? valid() : nullptr, false}; }

 private:
  Type type_;
  Buffer data_;
  Buffer valid_;
};

// Total order on doubles: NaN equals NaN and sorts above everything.
inline int compare_double(double a, double b) {
  if (a < b) return -1;
  if (a > b) return 1;
  if (a == b) return 0;
  return static_cast<int>(a != a) - static_cast<int>(b != b);
}

// The n <= 8 bytes at p, zero-extended. Keys are often short strings, and a
// memcpy or memcmp of variable length is a function call for each.
inline uint64_t load_short(const char* p, size_t n) {
  if (n >= 4) {
    uint32_t low, high;
    std::memcpy(&low, p, 4);
    std::memcpy(&high, p + n - 4, 4);
    return low | static_cast<uint64_t>(high) << (8 * (n - 4));
  }
  if (n == 0) return 0;
  const auto byte = [p](size_t i) { return static_cast<uint64_t>(static_cast<uint8_t>(p[i])) << (8 * i); };
  return byte(0) | byte(n / 2) | byte(n - 1);
}

template <class T>
inline bool values_equal(const T& a, const T& b) {
  if constexpr (std::is_same_v<T, string_view>) {
    if (a.size() != b.size()) return false;
    return a.size() <= 8 ? load_short(a.data(), a.size()) == load_short(b.data(), b.size()) : a == b;
  }
  if constexpr (std::is_same_v<T, double>) return compare_double(a, b) == 0;
  else return a == b;
}
template <class T>
inline bool value_less(const T& a, const T& b) {
  if constexpr (std::is_same_v<T, double>) return compare_double(a, b) < 0;
  else return a < b;
}

}  // namespace cq
