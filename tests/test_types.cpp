#include <doctest.h>

#include "common/vector.h"

using namespace cq;

TEST_CASE("types: decimal text") {
  CHECK(decimal_to_string(12345, 2) == "123.45");
  CHECK(decimal_to_string(-5, 2) == "-0.05");
  CHECK(decimal_to_string(0, 3) == "0.000");
  CHECK(decimal_to_string(7, 0) == "7");
  int128 max = 1;
  for (int i = 0; i < 38; ++i) max *= 10;
  CHECK(decimal_to_string(max - 1, 38) == "0." + std::string(38, '9'));
  CHECK(decimal_to_string(-(max - 1), 0) == "-" + std::string(38, '9'));
  const int128 lowest = static_cast<int128>(uint128{1} << 127);
  CHECK(int128_to_string(lowest) == "-170141183460469231731687303715884105728");
}

TEST_CASE("types: dates") {
  CHECK(date_to_string(0) == "1970-01-01");
  CHECK(parse_date("1970-01-01") == 0);
  CHECK(parse_date("1998-09-02") == 10471);
  CHECK(date_to_string(parse_date("2000-02-29")) == "2000-02-29");
  CHECK(date_to_string(parse_date("0001-01-01")) == "0001-01-01");
  CHECK(date_to_string(parse_date("9999-12-31")) == "9999-12-31");
  for (const char* bad : {"", "1998", "1998-09", "1998-13-01", "2001-02-29", "1998-09-02x", "x", "1998/09/02", "1998-0-1"}) {
    CHECK_THROWS_AS(parse_date(bad), Error);
  }
}

TEST_CASE("types: value text") {
  CHECK(Value::null_of({TypeId::Date}).to_string() == "NULL");
  CHECK(Value::real(0.1).to_string() == "0.1");
  CHECK(Value::integer({TypeId::Bool}, 1).to_string() == "true");
  CHECK(Type::decimal(15, 2).to_string() == "DECIMAL(15,2)");
}

TEST_CASE("vector: bitmap") {
  for (size_t n : {1, 63, 64, 65, 130}) {
    CHECK(bitmap_words(n) == (n + 63) / 64);
    std::vector<uint64_t> bits(bitmap_words(n));
    set_all(bits.data(), n);
    CHECK(get_bit(bits.data(), n - 1));
    clear_bit(bits.data(), n - 1);
    CHECK_FALSE(get_bit(bits.data(), n - 1));
    if (n > 1) CHECK(get_bit(bits.data(), n - 2));
    clear_all(bits.data(), n);
    set_bit(bits.data(), n - 1);
    CHECK(get_bit(bits.data(), n - 1));
    CHECK_FALSE(get_bit(bits.data(), 0) == (n > 1));
  }
}

TEST_CASE("vector: double order") {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  CHECK(compare_double(nan, nan) == 0);
  CHECK(compare_double(nan, 1e308) > 0);
  CHECK(compare_double(-1, nan) < 0);
  CHECK(compare_double(-0.0, 0.0) == 0);
}

TEST_CASE("vector: short strings") {
  const std::string text = "\xff" "a\0\x80" "bcdefghij";
  const std::string all(text.data(), 13);
  for (size_t n = 0; n <= 8; ++n) {
    uint64_t expected = 0;
    std::memcpy(&expected, all.data(), n);
    CHECK(load_short(all.data(), n) == expected);
  }
  for (size_t n = 0; n <= 12; ++n) {
    CHECK(values_equal(std::string_view(all).substr(0, n), std::string_view(std::string(all, 0, n))));
    CHECK_FALSE(values_equal(std::string_view(all).substr(0, n), std::string_view(all).substr(0, n + 1)));
    for (size_t i = 0; i < n; ++i) {
      std::string other(all, 0, n);
      other[i] ^= 1;
      CHECK_FALSE(values_equal(std::string_view(all).substr(0, n), std::string_view(other)));
    }
  }
}
