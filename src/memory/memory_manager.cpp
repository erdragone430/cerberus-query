#include "memory/memory_manager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <utility>

namespace cq {

MemoryClient::~MemoryClient() {
  std::lock_guard lock(manager_.mutex_);
  // A client outlives everything it paid for, so only the guarantee is left.
  manager_.committed_ -= std::max(used_, guarantee_);
  manager_.used_ -= used_;
}

void MemoryClient::account(int64_t delta) {
  if (stats_ == nullptr) return;
  const int64_t now = stats_->memory.fetch_add(delta, std::memory_order_relaxed) + delta;
  int64_t peak = stats_->peak_memory.load(std::memory_order_relaxed);
  while (now > peak && !stats_->peak_memory.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
  }
}

bool MemoryClient::try_reserve(size_t bytes) {
  std::lock_guard lock(manager_.mutex_);
  MemoryManager& m = manager_;
  ++m.reservations_;
  const size_t before = std::max(used_, guarantee_);
  const bool injected = m.refuse_at_ != 0 && m.reservations_ == m.refuse_at_;
  if (injected || bytes > m.limit_ || std::max(used_ + bytes, guarantee_) - before > m.limit_ - m.committed_) {
    ++m.refusals_;
    return false;
  }
  used_ += bytes;
  m.committed_ += std::max(used_, guarantee_) - before;
  m.used_ += bytes;
  m.peak_ = std::max(m.peak_, m.used_);
  account(static_cast<int64_t>(bytes));
  return true;
}

void MemoryClient::reserve(size_t bytes) {
  if (try_reserve(bytes)) return;
  throw Error(ErrorKind::OutOfMemory,
              "out of memory: " + (stats_ ? stats_->name : std::string("query")) + " needs " +
                  format_bytes(bytes) + " more, limit is " + format_bytes(manager_.limit()));
}

void MemoryClient::release(size_t bytes) {
  std::lock_guard lock(manager_.mutex_);
  const size_t before = std::max(used_, guarantee_);
  used_ -= bytes;
  manager_.committed_ -= before - std::max(used_, guarantee_);
  manager_.used_ -= bytes;
  account(-static_cast<int64_t>(bytes));
}

bool MemoryClient::try_transfer(MemoryClient& to, size_t bytes) {
  if (&to == this) return true;
  std::lock_guard lock(manager_.mutex_);
  const size_t freed = std::max(used_, guarantee_) - std::max(used_ - bytes, guarantee_);
  const size_t added = std::max(to.used_ + bytes, to.guarantee_) - std::max(to.used_, to.guarantee_);
  if (manager_.committed_ - freed + added > manager_.limit_) return false;
  manager_.committed_ = manager_.committed_ - freed + added;
  used_ -= bytes;
  to.used_ += bytes;
  if (stats_ != to.stats_) {
    account(-static_cast<int64_t>(bytes));
    to.account(static_cast<int64_t>(bytes));
  }
  return true;
}

bool MemoryClient::try_set_guarantee(size_t bytes) {
  std::lock_guard lock(manager_.mutex_);
  const size_t before = std::max(used_, guarantee_);
  const size_t after = std::max(used_, bytes);
  if (after > before && after - before > manager_.limit_ - manager_.committed_) return false;
  guarantee_ = bytes;
  manager_.committed_ = manager_.committed_ - before + after;
  return true;
}

size_t MemoryClient::used() const {
  std::lock_guard lock(manager_.mutex_);
  return used_;
}

size_t MemoryManager::used() const {
  std::lock_guard lock(mutex_);
  return used_;
}
size_t MemoryManager::peak() const {
  std::lock_guard lock(mutex_);
  return peak_;
}
uint64_t MemoryManager::refusals() const {
  std::lock_guard lock(mutex_);
  return refusals_;
}
uint64_t MemoryManager::reservations() const {
  std::lock_guard lock(mutex_);
  return reservations_;
}
void MemoryManager::refuse_nth_reservation(uint64_t n) {
  std::lock_guard lock(mutex_);
  refuse_at_ = n == 0 ? 0 : reservations_ + n;
}

void Buffer::allocate() {
  // aligned_alloc wants a multiple of the alignment; a zero-byte buffer is valid.
  data_ = static_cast<char*>(std::aligned_alloc(64, (std::max<size_t>(size_, 1) + 63) / 64 * 64));
  if (data_ == nullptr) {
    client_->release(size_);
    client_ = nullptr;
    throw Error(ErrorKind::OutOfMemory, "out of memory: the operating system refused an allocation");
  }
}

Buffer::Buffer(MemoryClient& client, size_t bytes) {
  client.reserve(bytes);
  client_ = &client;
  size_ = bytes;
  allocate();
}

std::optional<Buffer> Buffer::try_allocate(MemoryClient& client, size_t bytes) {
  if (!client.try_reserve(bytes)) return std::nullopt;
  Buffer b;
  b.client_ = &client;
  b.size_ = bytes;
  b.allocate();
  return b;
}

Buffer::~Buffer() {
  if (data_ == nullptr) return;
  std::free(data_);
  client_->release(size_);
}

void Buffer::swap(Buffer& other) noexcept {
  std::swap(client_, other.client_);
  std::swap(data_, other.data_);
  std::swap(size_, other.size_);
}

bool Buffer::try_transfer(MemoryClient& to) {
  if (data_ == nullptr) return true;
  if (!client_->try_transfer(to, size_)) return false;
  client_ = &to;
  return true;
}

size_t parse_bytes(const std::string& text) {
  char* end = nullptr;
  const double number = std::strtod(text.c_str(), &end);
  std::string unit(end);
  std::erase(unit, ' ');
  double factor = 1;
  if (!unit.empty()) {
    switch (unit[0] | 0x20) {
      case 'k': factor = 1024.0; break;
      case 'm': factor = 1024.0 * 1024; break;
      case 'g': factor = 1024.0 * 1024 * 1024; break;
      case 'b': break;
      default: factor = 0;
    }
  }
  if (end == text.c_str() || factor == 0 || !(number >= 0) || number * factor > 1e18) {
    throw Error(ErrorKind::InvalidSql, "invalid size '" + text + "'");
  }
  return static_cast<size_t>(number * factor);
}

std::string format_bytes(uint64_t bytes) {
  const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  auto v = static_cast<double>(bytes);
  int u = 0;
  while (v >= 1024 && u < 4) {
    v /= 1024;
    ++u;
  }
  char buf[32];
  std::snprintf(buf, sizeof buf, u == 0 ? "%.0f %s" : "%.1f %s", v, units[u]);
  return buf;
}

}  // namespace cq
