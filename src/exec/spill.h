// Rows on disk: lists of row chunks, linked through their headers, so that a
// list costs a few bytes of memory however long it is.
#pragma once
#include <array>
#include <atomic>
#include <utility>

#include "exec/operator.h"
#include "exec/row_store.h"
#include "memory/spill_file.h"

namespace cq {

inline constexpr int kPartitionBits = 4;
inline constexpr size_t kPartitions = size_t{1} << kPartitionBits;
// Each level of recursive partitioning consumes the next hash bits from the top.
inline constexpr int kMaxDepth = 64 / kPartitionBits - 1;
inline size_t partition_of(uint64_t hash, int depth) {
  return (hash >> (64 - kPartitionBits * (depth + 1))) & (kPartitions - 1);
}

struct SpillLink {
  uint64_t offset = 0;
  uint64_t bytes = 0;  // 0: end of the list
};
static_assert(sizeof(SpillLink) == RowChunk::kHeader);

struct SpillStream {
  SpillLink first;
  uint64_t rows = 0;   // live rows
  uint64_t bytes = 0;  // sum of the chunk sizes
  uint64_t largest = 0;
  bool empty() const { return first.bytes == 0; }
};

// Writes all chunks of a store in front of the stream and empties the store.
// Needs no memory.
void spill(RowStore& store, SpillStream& stream, QueryContext& context, OperatorStats& stats);
void spill(RowChunk& chunk, SpillStream& stream, QueryContext& context, OperatorStats& stats);

// Reads a stream chunk by chunk.
class SpillReader {
 public:
  // `discard`: free the disk space of each chunk once it was read.
  SpillReader(const SpillStream& stream, QueryContext& context, bool discard)
      : context_(context), next_(stream.first), discard_(discard) {}
  uint64_t next_bytes() const { return next_.bytes; }  // 0: no more chunks
  // Reads the next chunk to `to`, which has room for next_bytes().
  void read(char* to);
  // Puts the chunk read last back in its place, after its rows were flagged.
  void write_back(const char* from, OperatorStats& stats);

 private:
  QueryContext& context_;
  SpillLink next_;
  SpillLink last_;
  bool discard_;
};

// Writes rows so that they are read back in the same order. All its memory is
// allocated up front, because it is needed when no more can be had.
class OrderedSpillWriter {
 public:
  OrderedSpillWriter(QueryContext& context, MemoryClient& client, OperatorStats& stats);
  void add(const char* row);
  SpillStream finish();  // ready for the next stream afterwards

 private:
  void close_chunk();

  QueryContext& context_;
  MemoryClient& client_;
  OperatorStats& stats_;
  // A chunk is written once the place of its successor is known.
  RowChunk filling_;
  RowChunk waiting_;
  SpillLink waiting_link_;
  SpillStream stream_;
};

// Rows split by hash into partitions that go to disk whole when memory runs out.
class PartitionedRows {
 public:
  PartitionedRows(const RowLayout& layout, QueryContext& context, MemoryClient& client, OperatorStats& stats);

  // `spilled` is a bit set of partitions shared by all threads: once one of
  // them has a partition on disk, the others spill the same one first.
  void append(const Vector* columns, size_t num_columns, const uint32_t* rows, const uint64_t* hashes, uint32_t n, int depth,
              std::atomic<uint32_t>& spilled);
  void append_row(const char* row, int depth, std::atomic<uint32_t>& spilled);
  void spill_partition(size_t p) { spill(stores_[p], streams_[p], context_, stats_); }

  RowStore& store(size_t p) { return stores_[p]; }
  // Hands over what is on disk and starts a new stream.
  SpillStream take_stream(size_t p) { return std::exchange(streams_[p], {}); }

 private:
  // Frees memory, or throws OutOfMemory if there is nothing left to spill.
  void make_room(std::atomic<uint32_t>& spilled);

  const RowLayout& layout_;
  QueryContext& context_;
  OperatorStats& stats_;
  std::array<RowStore, kPartitions> stores_;
  std::array<SpillStream, kPartitions> streams_;
  Buffer scratch_;
  char** ptrs_;
  uint32_t* sizes_;
};

}  // namespace cq
