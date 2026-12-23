#include "exec/spill.h"

#include <algorithm>
#include <utility>

namespace cq {

void spill(RowChunk& chunk, SpillStream& stream, QueryContext& context, OperatorStats& stats) {
  std::memcpy(chunk.memory.data(), &stream.first, sizeof stream.first);
  const SpillLink link{context.spill.allocate(chunk.used), chunk.used};
  context.spill.write(link.offset, chunk.memory.data(), chunk.used);
  stats.spilled_bytes.fetch_add(chunk.used, std::memory_order_relaxed);
  chunk.for_each([&](char*) { ++stream.rows; });
  stream.first = link;
  stream.bytes += chunk.used;
  stream.largest = std::max<uint64_t>(stream.largest, chunk.used);
}

void spill(RowStore& store, SpillStream& stream, QueryContext& context, OperatorStats& stats) {
  for (RowChunk& c : store.chunks()) spill(c, stream, context, stats);
  store.clear();
}

void SpillReader::read(char* to) {
  const SpillLink at = last_ = next_;
  context_.spill.read(at.offset, to, at.bytes);
  std::memcpy(&next_, to, sizeof next_);
  if (discard_) context_.spill.discard(at.offset, at.bytes);
}

void SpillReader::write_back(const char* from, OperatorStats& stats) {
  context_.spill.write(last_.offset, from, last_.bytes);
  stats.spilled_bytes.fetch_add(last_.bytes, std::memory_order_relaxed);
}

OrderedSpillWriter::OrderedSpillWriter(QueryContext& context, MemoryClient& client, OperatorStats& stats)
    : context_(context), client_(client), stats_(stats) {
  filling_.memory = Buffer(client, context.chunk_size);
  waiting_.memory = Buffer(client, context.chunk_size);
}

void OrderedSpillWriter::add(const char* r) {
  const uint32_t size = row::size(r);
  if (filling_.used + size > filling_.memory.size()) {
    if (filling_.used > RowChunk::kHeader) close_chunk();
    if (RowChunk::kHeader + size > filling_.memory.size()) {
      filling_.memory = Buffer();
      filling_.memory = Buffer(client_, RowChunk::kHeader + size);  // one very long row
    }
  }
  std::memcpy(filling_.memory.data() + filling_.used, r, size);
  filling_.used += size;
  ++stream_.rows;
}

void OrderedSpillWriter::close_chunk() {
  const SpillLink link{context_.spill.allocate(filling_.used), filling_.used};
  if (waiting_link_.bytes == 0) {
    stream_.first = link;
  } else {
    std::memcpy(waiting_.memory.data(), &link, sizeof link);
    context_.spill.write(waiting_link_.offset, waiting_.memory.data(), waiting_.used);
  }
  stream_.bytes += link.bytes;
  stream_.largest = std::max(stream_.largest, link.bytes);
  stats_.spilled_bytes.fetch_add(link.bytes, std::memory_order_relaxed);
  waiting_link_ = link;
  std::swap(filling_, waiting_);
  filling_.used = RowChunk::kHeader;
}

SpillStream OrderedSpillWriter::finish() {
  if (filling_.used > RowChunk::kHeader) close_chunk();
  if (waiting_link_.bytes != 0) {
    const SpillLink end;
    std::memcpy(waiting_.memory.data(), &end, sizeof end);
    context_.spill.write(waiting_link_.offset, waiting_.memory.data(), waiting_.used);
  }
  waiting_link_ = {};
  return std::exchange(stream_, {});
}

PartitionedRows::PartitionedRows(const RowLayout& layout, QueryContext& context, MemoryClient& client, OperatorStats& stats)
    : layout_(layout), context_(context), stats_(stats), scratch_(client, size_t{context.batch_size} * (8 + 4)) {
  for (auto& s : stores_) s = RowStore(client, context.chunk_size);
  ptrs_ = scratch_.as<char*>();
  sizes_ = reinterpret_cast<uint32_t*>(ptrs_ + context.batch_size);
}

void PartitionedRows::make_room(std::atomic<uint32_t>& spilled) {
  if (context_.reclaim_idle(stats_)) return;
  const uint32_t mask = spilled.load(std::memory_order_relaxed);
  size_t best = kPartitions;
  size_t best_bytes = 0;
  bool best_known = false;
  for (size_t p = 0; p < kPartitions; ++p) {
    const size_t bytes = stores_[p].bytes();
    if (bytes == 0) continue;
    // Tiny remainders of spilled partitions are not worth a write.
    const bool known = (mask >> p & 1) != 0 && bytes >= context_.chunk_size / 2;
    if (best == kPartitions || std::pair(known, bytes) > std::pair(best_known, best_bytes)) {
      best = p;
      best_bytes = bytes;
      best_known = known;
    }
  }
  if (best == kPartitions) {
    throw Error(ErrorKind::OutOfMemory,
                "out of memory: " + stats_.name + " cannot hold a single row in " + format_bytes(context_.memory.limit()));
  }
  spilled.fetch_or(1u << best, std::memory_order_relaxed);
  spill_partition(best);
}

void PartitionedRows::append(const Vector* columns, size_t num_columns, const uint32_t* rows, const uint64_t* hashes, uint32_t n,
                             int depth, std::atomic<uint32_t>& spilled) {
  layout_.sizes(columns, num_columns, rows, n, sizes_);
  for (uint32_t from = 0; from < n;) {
    uint32_t k = from;
    for (; k < n; ++k) {
      ptrs_[k] = stores_[partition_of(hashes[k], depth)].try_append(sizes_[k]);
      if (ptrs_[k] == nullptr) break;
    }
    // Complete the rows that got a place before anything is written to disk.
    layout_.scatter(columns, num_columns, rows + from, hashes + from, sizes_ + from, ptrs_ + from, k - from);
    from = k;
    if (k < n) make_room(spilled);
  }
}

void PartitionedRows::append_row(const char* r, int depth, std::atomic<uint32_t>& spilled) {
  const uint32_t size = row::size(r);
  RowStore& store = stores_[partition_of(row::hash(r), depth)];
  char* to;
  while ((to = store.try_append(size)) == nullptr) make_room(spilled);
  std::memcpy(to, r, size);
}

}  // namespace cq
