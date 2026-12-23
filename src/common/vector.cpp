#include "common/vector.h"

namespace cq {

Value Vector::value(size_t row) const {
  if (!is_valid(row)) return Value::null_of(type);
  if (constant) row = 0;
  return dispatch(phys(type), [&](auto tag) -> Value {
    using T = decltype(tag);
    const T& v = as<T>()[row];
    if constexpr (std::is_same_v<T, string_view>) return {type, false, 0, 0, std::string(v)};
    else if constexpr (std::is_same_v<T, double>) return {type, false, 0, v, {}};
    else return {type, false, v, 0, {}};
  });
}

}  // namespace cq
