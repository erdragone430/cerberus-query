// Sort and top-N. The order is total: ties on the sort keys are broken by all
// remaining columns, so the result does not depend on threads, batch size or
// memory, not even under LIMIT. When memory runs out, what is there is sorted
// and written to disk as a run; the runs are merged at the end, in several
// passes if there are too many to have a chunk of each in memory.
#pragma once
#include <mutex>
#include <optional>

#include "exec/operator.h"
#include "exec/row_store.h"
#include "exec/spill.h"

namespace cq {

struct SortColumn {
  size_t column;
  bool descending = false;
  bool nulls_first = false;
};

class RowComparator {
 public:
  RowComparator() = default;
  // `keys` first, then every other column ascending.
  RowComparator(const RowLayout& layout, std::vector<SortColumn> keys);
  int compare(const char* a, const char* b) const;
  // Order-preserving 64-bit summary of the first key: prefix(a) < prefix(b)
  // implies a < b. Equal prefixes decide nothing.
  void prefixes(const Vector* columns, const uint32_t* rows, uint32_t n, uint64_t* out) const;

 private:
  const RowLayout* layout_ = nullptr;
  std::vector<SortColumn> keys_;
};

struct SortEntry {
  uint64_t prefix;
  char* row;
};

// Rows and their order. For top-N, a max-heap of the best N rows so far.
struct SortRun {
  RowStore rows;
  Buffer entries;  // SortEntry[]
  size_t count = 0;
};

struct SortState {
  SortState(std::vector<Type> types, std::vector<SortColumn> keys, std::optional<uint64_t> limit, uint64_t offset)
      : layout(std::move(types)), comparator(layout, std::move(keys)), limit(limit), offset(offset) {}
  SortState(const SortState&) = delete;
  SortState& operator=(const SortState&) = delete;

  // Rows worth keeping: limit + offset, or no bound.
  uint64_t keep() const;
  bool less(const SortEntry& a, const SortEntry& b) const {
    if (a.prefix != b.prefix) return a.prefix < b.prefix;
    return comparator.compare(a.row, b.row) < 0;
  }

  RowLayout layout;
  RowComparator comparator;
  std::optional<uint64_t> limit;
  uint64_t offset;
  std::unique_ptr<MemoryClient> client;  // owns the runs between pipelines
  std::vector<SortRun> runs;             // each sorted
  std::vector<SpillStream> spilled;      // the same on disk
};

class SortSink final : public Operator {
 public:
  SortSink(QueryContext& context, std::shared_ptr<SortState> state);
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override { return 4 * context_.chunk_size; }
  void push(Batch& batch, LocalState& local, Next& next) override;
  void flush(LocalState& local) override;

 private:
  QueryContext& context_;
  std::shared_ptr<SortState> state_;
  const uint64_t keep_;
  std::mutex mutex_;
};

class SortSource final : public Operator {
 public:
  SortSource(QueryContext& context, std::shared_ptr<SortState> state)
      : Operator(context, "Merge"), context_(context), state_(std::move(state)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override { return 6 * context_.chunk_size; }
  size_t prepare_drain() override { return 1; }
  void drain(size_t task, LocalState& local, Next& next) override;
  void finish() override { state_->runs.clear(); }

 private:
  QueryContext& context_;
  std::shared_ptr<SortState> state_;
};

}  // namespace cq
