#include <doctest.h>

#include "memory/memory_manager.h"

using namespace cq;

TEST_CASE("memory: tracking") {
  MemoryManager m;
  OperatorStats stats;
  MemoryClient a(m, &stats), b(m);
  {
    Buffer x(a, 100), y(b, 50);
    CHECK(m.used() == 150);
    CHECK(reinterpret_cast<uintptr_t>(x.data()) % 64 == 0);
    Buffer z = std::move(x);
    CHECK_FALSE(x);
    CHECK(a.used() == 100);
    z = Buffer(a, 10);
    CHECK(a.used() == 10);
    CHECK(z.try_transfer(b));
    CHECK(a.used() == 0);
    CHECK(b.used() == 60);
    CHECK(stats.memory == 0);
    CHECK(stats.peak_memory == 110);
    Buffer empty(a, 0);
    CHECK(empty);
  }
  CHECK(m.used() == 0);
  CHECK(m.peak() == 160);
}

TEST_CASE("memory: refusal") {
  MemoryManager m(1000);
  MemoryClient a(m);
  Buffer x(a, 900);
  CHECK_FALSE(a.try_reserve(101));
  CHECK_FALSE(a.try_reserve(SIZE_MAX));
  CHECK_FALSE(a.try_reserve(SIZE_MAX - 899));
  CHECK_FALSE(Buffer::try_allocate(a, 101));
  CHECK(m.used() == 900);
  CHECK(m.refusals() == 4);
  try {
    a.reserve(101);
    FAIL("expected a refusal");
  } catch (const Error& e) {
    CHECK(e.kind == ErrorKind::OutOfMemory);
  }
  CHECK(m.used() == 900);
  CHECK(Buffer::try_allocate(a, 100));
}

TEST_CASE("memory: guarantees") {
  MemoryManager m(1000);
  MemoryClient a(m), b(m);
  CHECK(a.try_set_guarantee(400));
  CHECK_FALSE(b.try_reserve(601));
  CHECK(b.try_reserve(600));
  CHECK_FALSE(b.try_reserve(1));
  CHECK(a.try_reserve(400));
  CHECK_FALSE(a.try_reserve(1));
  b.release(100);
  CHECK(a.try_reserve(100));       // beyond the guarantee: borrowed
  CHECK_FALSE(b.try_set_guarantee(501));
  CHECK_FALSE(a.try_transfer(b, 101));  // a would fall below its guarantee
  CHECK(a.try_transfer(b, 100));
  CHECK(a.try_set_guarantee(0));
  a.release(400);
  CHECK(b.try_reserve(400));
  b.release(1000);
}

TEST_CASE("memory: injected refusal") {
  MemoryManager m;
  MemoryClient a(m);
  m.refuse_nth_reservation(2);
  CHECK(a.try_reserve(1));
  CHECK_FALSE(a.try_reserve(1));
  CHECK(a.try_reserve(1));
  a.release(2);
}

TEST_CASE("memory: sizes as text") {
  CHECK(parse_bytes("4096") == 4096);
  CHECK(parse_bytes("64MB") == 64u << 20);
  CHECK(parse_bytes("1.5 GiB") == 3u << 29);
  CHECK(parse_bytes("10k") == 10240);
  for (const char* bad : {"", "x", "-1", "5 parsecs", "1e300"}) CHECK_THROWS_AS(parse_bytes(bad), Error);
  CHECK(format_bytes(1536) == "1.5 KiB");
}
