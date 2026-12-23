// Hash aggregation: 16 hash partitions, each a table of pointers into a
// RowStore. A row holds the group's keys followed by its aggregate states.
#pragma once
#include <array>
#include <mutex>

#include "exec/operator.h"
#include "exec/row_store.h"
#include "exec/spill.h"

namespace cq {

enum class AggFn : uint8_t { CountStar, Count, Sum, Avg, Min, Max };

struct AggSpec {
  AggFn fn;
  Type arg;        // unused for CountStar
  int column = -1; // input position of the argument, -1 for CountStar

  Type result() const;
};
// Throws InvalidSql when fn does not accept the type.
void check_aggregate(AggFn fn, Type arg);
const char* to_string(AggFn fn);

// Keys and aggregate states as one row layout, plus the kernels on them.
class GroupLayout {
 public:
  GroupLayout(std::vector<Type> keys, std::vector<AggSpec> aggregates);

  const RowLayout& rows() const { return rows_; }
  size_t num_keys() const { return num_keys_; }
  const std::vector<AggSpec>& aggregates() const { return aggregates_; }
  size_t state_column(size_t agg) const { return state_[agg]; }
  bool has_string_state() const { return has_string_state_; }

  void init_states(char* const* groups, uint32_t n) const;
  // groups[k] absorbs input row rows[k].
  void update(size_t agg, const Vector* arg, const uint32_t* rows, char* const* groups, uint32_t n) const;
  // to[k] absorbs the partial state from[k].
  void combine(size_t agg, const char* const* from, char* const* to, uint32_t n) const;
  // Writes the final values; returns whether any is NULL.
  bool finalize(size_t agg, const char* const* groups, uint32_t n, const VectorBuffer& out) const;

 private:
  size_t num_keys_;
  std::vector<AggSpec> aggregates_;
  std::vector<size_t> state_;
  bool has_string_state_ = false;
  RowLayout rows_;
};

// One hash partition of the groups. Part of it may be on disk: rows with
// partial states, among which a group can appear many times.
struct GroupPartition {
  RowStore rows;
  SpillStream spilled;
  Buffer slots;       // open addressing: 48-bit pointer | 16-bit tag, 0 = empty
  size_t groups = 0;  // live rows
  size_t bytes() const { return rows.bytes() + slots.size(); }
  void clear();  // of what is in memory
};

// The aggregation of one thread (or of one partition during the final merge).
class GroupTable {
 public:
  GroupTable(const GroupLayout& layout, QueryContext& context, MemoryClient& client, OperatorStats& stats);
  // Selects the hash bits that partition the groups. Only while empty.
  void set_depth(int depth) { depth_ = depth; }

  // Aggregates the selected rows of a batch.
  void add(const Batch& batch, const std::vector<int>& key_columns);
  // Allocates what merge() needs.
  void prepare_merge();
  // Merges rows with partial states, at most batch_size of them.
  void merge(const char* const* rows, uint32_t n);

  std::array<GroupPartition, kPartitions>& partitions() { return partitions_; }
  void spill_partition(GroupPartition& p);

 private:
  // The rows of the current call that have a group, and that group.
  struct Resolved {
    uint32_t* index;  // position in the call's row list
    uint32_t* rows;   // rows[index]
    char** groups;
    uint32_t n;
  };
  template <class Candidate, class Apply>
  void process(uint32_t n, Candidate candidate, Apply apply);
  void resolve();
  char* insert(uint32_t i);
  bool grow(GroupPartition& p);
  template <class Candidate>
  bool make_room(size_t agg, uint32_t k, Candidate& candidate);
  bool evict(bool all);

  const GroupLayout& layout_;
  QueryContext& context_;
  MemoryClient& client_;
  OperatorStats& stats_;
  int depth_ = 0;
  std::array<GroupPartition, kPartitions> partitions_;

  std::vector<Vector> keys_;             // of the current call
  std::vector<VectorBuffer> key_buffers_;  // merge(): keys read back from rows
  Buffer scratch_;
  uint64_t* hashes_;
  char** groups_;     // per row index; nullptr: no group yet
  char** packed_;     // groups of the resolved rows, dense
  uint32_t* rows_;    // batch row per row index
  uint32_t* sizes_;
  uint32_t* todo_;    // row indexes still to be resolved
  uint32_t* index_;
  uint32_t* misses_;
  uint32_t* packed_rows_;
  uint32_t* round_;           // row indexes of the current round
  const char** merge_from_;
  uint32_t num_todo_ = 0;
};

// Turns the groups of a RowStore into batches.
class GroupEmitter {
 public:
  GroupEmitter(const GroupLayout& layout, MemoryClient& client, uint32_t capacity);
  void emit(RowStore& rows, Next& next);  // frees them
  void emit_empty_group(Next& next);  // aggregates over no input

 private:
  void emit_batch(uint32_t n, Next& next);
  const GroupLayout& layout_;
  uint32_t capacity_;
  std::vector<VectorBuffer> out_;
  Buffer ptrs_;
  Batch batch_;
};

// Shared by the sink that fills it and the source that reads it.
struct AggregateState {
  AggregateState(std::vector<Type> keys, std::vector<int> key_columns, std::vector<AggSpec> aggregates)
      : layout(std::move(keys), std::move(aggregates)), key_columns(std::move(key_columns)) {}
  GroupLayout layout;
  std::vector<int> key_columns;
  std::unique_ptr<MemoryClient> client;  // owns the groups between the two pipelines
  std::array<std::vector<RowStore>, kPartitions> partitions;
  std::array<std::vector<SpillStream>, kPartitions> spilled;
};

class AggregateSink final : public Operator {
 public:
  AggregateSink(QueryContext& context, std::shared_ptr<AggregateState> state)
      : Operator(context, "Aggregate"), context_(context), state_(std::move(state)) {
    state_->client = std::make_unique<MemoryClient>(context.memory, &stats);
  }
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override { return 4 * context_.chunk_size; }
  void push(Batch& batch, LocalState& local, Next& next) override;
  void flush(LocalState& local) override;

 private:
  QueryContext& context_;
  std::shared_ptr<AggregateState> state_;
  std::mutex mutex_;
};

class AggregateSource final : public Operator {
 public:
  AggregateSource(QueryContext& context, std::shared_ptr<AggregateState> state)
      : Operator(context, "Groups"), context_(context), state_(std::move(state)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override { return 6 * context_.chunk_size; }
  size_t prepare_drain() override;
  void drain(size_t task, LocalState& local, Next& next) override;

 private:
  QueryContext& context_;
  std::shared_ptr<AggregateState> state_;
  std::vector<size_t> order_;  // of the partitions
  bool no_input_ = false;
};

}  // namespace cq
