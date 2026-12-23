// Temporary storage for data that does not fit in memory: one unlinked file
// per query. The operating system removes it however the query, or the process,
// ends, so nothing can be left behind.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "cerberus/engine.h"

namespace cq {

class SpillFile {
 public:
  explicit SpillFile(std::string directory, FaultInjection faults = {}) : directory_(std::move(directory)), faults_(faults) {}
  ~SpillFile();
  SpillFile(const SpillFile&) = delete;
  SpillFile& operator=(const SpillFile&) = delete;

  // Assigns space without writing to it. Any thread.
  uint64_t allocate(size_t bytes);
  // Both throw Io. The file is created by the first write.
  void write(uint64_t offset, const char* data, size_t bytes);
  void read(uint64_t offset, char* data, size_t bytes) const;
  // Gives the space back to the file system where it supports that.
  void discard(uint64_t offset, size_t bytes);

  uint64_t bytes_written() const { return written_.load(std::memory_order_relaxed); }

 private:
  void open();

  std::string directory_;
  FaultInjection faults_;
  std::once_flag opened_;
  int fd_ = -1;
  std::atomic<uint64_t> end_{0};
  std::atomic<uint64_t> written_{0};
};

}  // namespace cq
