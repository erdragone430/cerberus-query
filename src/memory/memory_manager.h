// One memory budget per query.
//
// Every operator instance (operator x thread) is a MemoryClient. A client may
// hold a guarantee: memory nobody else can take, enough for that instance to
// make progress by spilling. Anything beyond the guarantee is first come,
// first served. The manager keeps the invariant
//
//     sum over clients of max(used, guarantee) <= limit
//
// so a reservation inside a guarantee never fails, and an operator that is
// refused can always fall back to what it was promised.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "cerberus/value.h"

namespace cq {

// Counters of one plan operator, shared by all its clients.
struct OperatorStats {
  std::string name;
  std::atomic<uint64_t> rows{0};
  std::atomic<uint64_t> time_ns{0};
  std::atomic<uint64_t> spilled_bytes{0};
  std::atomic<int64_t> memory{0};
  std::atomic<int64_t> peak_memory{0};
  uint64_t row_groups = 0;  // scans only
  uint64_t row_groups_read = 0;
};

class MemoryManager;

class MemoryClient {
 public:
  explicit MemoryClient(MemoryManager& manager, OperatorStats* stats = nullptr)
      : manager_(manager), stats_(stats) {}
  ~MemoryClient();
  MemoryClient(const MemoryClient&) = delete;
  MemoryClient& operator=(const MemoryClient&) = delete;

  [[nodiscard]] bool try_reserve(size_t bytes);
  void reserve(size_t bytes);  // throws OutOfMemory
  void release(size_t bytes);
  // Hands `bytes` already reserved here to another client, or refuses.
  [[nodiscard]] bool try_transfer(MemoryClient& to, size_t bytes);
  // Guarantees that cannot be met are refused; lowering one always succeeds.
  [[nodiscard]] bool try_set_guarantee(size_t bytes);

  size_t used() const;
  MemoryManager& manager() const { return manager_; }
  OperatorStats* stats() const { return stats_; }

 private:
  friend class MemoryManager;
  void account(int64_t delta);

  MemoryManager& manager_;
  OperatorStats* stats_;
  size_t used_ = 0;       // guarded by manager_.mutex_
  size_t guarantee_ = 0;  // guarded by manager_.mutex_
};

class MemoryManager {
 public:
  static constexpr size_t kUnlimited = std::numeric_limits<size_t>::max() / 2;

  explicit MemoryManager(size_t limit = kUnlimited) : limit_(limit) {}

  size_t limit() const { return limit_; }
  size_t used() const;
  size_t peak() const;
  uint64_t refusals() const;
  uint64_t reservations() const;
  // Test hook: the nth reservation from now (1 = next) is refused, once.
  void refuse_nth_reservation(uint64_t n);

 private:
  friend class MemoryClient;

  const size_t limit_;
  mutable std::mutex mutex_;
  size_t committed_ = 0;  // sum of max(used, guarantee)
  size_t used_ = 0;
  size_t peak_ = 0;
  uint64_t refusals_ = 0;
  uint64_t reservations_ = 0;
  uint64_t refuse_at_ = 0;
};

// Tracked, 64-byte aligned, uninitialized memory.
class Buffer {
 public:
  Buffer() = default;
  Buffer(MemoryClient& client, size_t bytes);  // throws OutOfMemory
  static std::optional<Buffer> try_allocate(MemoryClient& client, size_t bytes);
  Buffer(Buffer&& other) noexcept { swap(other); }
  Buffer& operator=(Buffer&& other) noexcept {
    Buffer(std::move(other)).swap(*this);
    return *this;
  }
  ~Buffer();

  char* data() const { return data_; }
  size_t size() const { return size_; }
  explicit operator bool() const { return data_ != nullptr; }
  template <class T>
  T* as() const { return reinterpret_cast<T*>(data_); }

  // Moves the accounting of this buffer to another client, or refuses.
  [[nodiscard]] bool try_transfer(MemoryClient& to);

 private:
  void swap(Buffer& other) noexcept;
  void allocate();

  MemoryClient* client_ = nullptr;
  char* data_ = nullptr;
  size_t size_ = 0;
};

// "64MB", "1.5GiB", "4096"; units are powers of 1024. Throws InvalidSql.
size_t parse_bytes(const std::string& text);
std::string format_bytes(uint64_t bytes);

}  // namespace cq
