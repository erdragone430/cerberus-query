#include "memory/spill_file.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace cq {
namespace {

constexpr uint64_t kPage = 4096;

[[noreturn]] void fail(const std::string& what, int error) {
  throw Error(ErrorKind::Io, "spill file: " + what + ": " + std::strerror(error));
}

}  // namespace

SpillFile::~SpillFile() {
  if (fd_ >= 0) ::close(fd_);
}

void SpillFile::open() {
  fd_ = ::open(directory_.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
  if (fd_ >= 0) return;
  // Not every file system has O_TMPFILE.
  std::string name = directory_ + "/cerberus-spill-XXXXXX";
  fd_ = ::mkostemp(name.data(), O_CLOEXEC);
  if (fd_ < 0) fail("cannot create one in '" + directory_ + "'", errno);
  ::unlink(name.c_str());
}

uint64_t SpillFile::allocate(size_t bytes) {
  // Whole pages, so that discard() can free exactly this range.
  return end_.fetch_add((bytes + kPage - 1) / kPage * kPage, std::memory_order_relaxed);
}

void SpillFile::write(uint64_t offset, const char* data, size_t bytes) {
  std::call_once(opened_, [this] { open(); });
  const uint64_t total = written_.fetch_add(bytes, std::memory_order_relaxed) + bytes;
  if (total > faults_.spill_fail_after) fail("write failed", faults_.disk_full ? ENOSPC : EIO);
  while (bytes > 0) {
    const ssize_t n = ::pwrite(fd_, data, bytes, static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) continue;
      fail("write failed", errno);
    }
    if (n == 0) fail("write failed", ENOSPC);
    data += n;
    offset += static_cast<uint64_t>(n);
    bytes -= static_cast<size_t>(n);
  }
}

void SpillFile::read(uint64_t offset, char* data, size_t bytes) const {
  while (bytes > 0) {
    const ssize_t n = ::pread(fd_, data, bytes, static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) continue;
      fail("read failed", errno);
    }
    if (n == 0) fail("read failed", EIO);  // shorter than what was written
    data += n;
    offset += static_cast<uint64_t>(n);
    bytes -= static_cast<size_t>(n);
  }
}

void SpillFile::discard(uint64_t offset, size_t bytes) {
  // Best effort: without hole punching the space returns when the query ends.
  [[maybe_unused]] const int result = ::fallocate(fd_, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(offset),
                                                  static_cast<off_t>((bytes + kPage - 1) / kPage * kPage));
}

}  // namespace cq
