// Vectorized hashing of key columns. Fixed constants: the same data takes the
// same path in every run.
#pragma once
#include <cstring>

#include "common/vector.h"

namespace cq {

inline uint64_t mix(uint64_t a, uint64_t b) {
  const uint128 m = static_cast<uint128>(a) * b;
  return static_cast<uint64_t>(m) ^ static_cast<uint64_t>(m >> 64);
}

inline constexpr uint64_t kHashSeed = 0x9E3779B97F4A7C15ull;
inline constexpr uint64_t kHashMul = 0xD6E8FEB86659FD93ull;
inline constexpr uint64_t kHashNull = 0xA0761D6478BD642Full;

inline uint64_t hash_value(string_view v) {
  uint64_t h = kHashSeed ^ v.size();
  const char* p = v.data();
  size_t n = v.size();
  uint64_t w;
  for (; n >= 8; p += 8, n -= 8) {
    std::memcpy(&w, p, 8);
    h = mix(h ^ w, kHashMul);
  }
  if (n > 0) {
    w = 0;
    std::memcpy(&w, p, n);
    h = mix(h ^ w, kHashMul);
  }
  return h;
}
inline uint64_t hash_value(double v) {
  if (v == 0) v = 0;  // -0.0 = 0.0
  uint64_t w = 0x7ff8000000000000ull;
  if (v == v) std::memcpy(&w, &v, 8);  // all NaNs are equal
  return mix(w ^ kHashSeed, kHashMul);
}
inline uint64_t hash_value(int128 v) {
  return mix(static_cast<uint64_t>(v) ^ kHashSeed, static_cast<uint64_t>(v >> 64) ^ kHashMul);
}
template <class T>
  requires(std::is_integral_v<T> && sizeof(T) <= 8)
inline uint64_t hash_value(T v) {
  return mix(static_cast<uint64_t>(static_cast<int64_t>(v)) ^ kHashSeed, kHashMul);
}

// hashes[k] receives the combined hash of the selected row k. With no key
// columns every row hashes alike.
inline void hash_rows(const Vector* keys, size_t num_keys, const uint32_t* sel, uint32_t n, uint64_t* hashes) {
  for (uint32_t k = 0; k < n; ++k) hashes[k] = kHashSeed;
  for (size_t c = 0; c < num_keys; ++c) {
    const Vector& key = keys[c];
    dispatch(phys(key.type), [&](auto tag) {
      using T = decltype(tag);
      const T* data = key.as<T>();
      for (uint32_t k = 0; k < n; ++k) {
        const uint32_t row = key.constant ? 0 : (sel ? sel[k] : k);
        const uint64_t h = key.is_valid(row) ? hash_value(data[row]) : kHashNull;
        hashes[k] = mix(hashes[k] ^ h, kHashMul);
      }
    });
  }
}

}  // namespace cq
