// Hash join. The build side is split into 16 hash partitions, each with its
// own bucket array over chained rows.
//
// When memory runs out, whole partitions of the build side go to disk, and the
// probe rows that belong to them follow. Each such pair is joined afterwards:
// in memory if its build side fits, else split again by the next hash bits,
// and if that does not help because too many rows share one key, in several
// passes over the probe side, each with a part of the build side in memory.
#pragma once
#include <array>
#include <mutex>

#include "exec/operator.h"
#include "exec/row_store.h"
#include "exec/spill.h"
#include "plan/logical.h"

namespace cq {

struct JoinSpec {
  JoinKind kind = JoinKind::Inner;
  std::vector<int> probe_keys;  // batch positions; key types agree pairwise
  std::vector<int> build_keys;
  std::vector<Type> probe_types;
  std::vector<Type> build_types;
  struct Output {
    bool from_probe;
    int column;
  };
  std::vector<Output> output;
};

// Buckets of one partition: 48-bit pointer to the first row of the chain and a
// 16-bit filter of the hashes in it.
struct JoinTable {
  Buffer slots;
  uint64_t mask = 0;
};

struct JoinState final : IdleState {
  explicit JoinState(JoinSpec s);
  size_t keys() const { return spec.probe_keys.size(); }
  char* next_of(const char* r) const { return row::load<char*>(r + build_rows.extra_offset()); }

  void spill_partition(size_t p);
  size_t bytes() const override { return client->used(); }
  void shrink() override;

  JoinSpec spec;
  RowLayout build_rows;             // keys, then the other output columns, then the chain pointer
  std::vector<int> build_columns;   // batch position of each column of build_rows
  RowLayout probe_rows;             // all probe columns, for the partitions on disk
  std::vector<int> output_column;   // per spec.output: probe position or column of build_rows

  // Set by JoinBuild:
  QueryContext* context = nullptr;
  std::unique_ptr<MemoryClient> client;  // owns the build side between pipelines
  std::array<std::vector<RowStore>, kPartitions> partitions;
  std::array<JoinTable, kPartitions> tables;
  std::atomic<uint32_t> spilled{0};  // bit set of partitions on disk
  std::array<std::vector<SpillStream>, kPartitions> build_streams;
  std::array<std::vector<SpillStream>, kPartitions> probe_streams;
};

class JoinBuild final : public Operator {
 public:
  JoinBuild(QueryContext& context, std::shared_ptr<JoinState> state)
      : Operator(context, "Join build"), context_(context), state_(std::move(state)) {
    state_->context = &context;
    state_->client = std::make_unique<MemoryClient>(context.memory, &stats);
  }
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  void push(Batch& batch, LocalState& local, Next& next) override;
  void flush(LocalState& local) override;
  size_t dynamic_minimum() const override { return 4 * context_.chunk_size; }
  size_t prepare_drain() override { return kPartitions; }
  void drain(size_t task, LocalState& local, Next& next) override;
  void finish() override { context_.set_idle(*state_, true); }

 private:
  QueryContext& context_;
  std::shared_ptr<JoinState> state_;
  std::mutex mutex_;
};

class JoinProbe final : public Operator {
 public:
  JoinProbe(QueryContext& context, std::shared_ptr<JoinState> state)
      : Operator(context, "Join probe"), context_(context), state_(std::move(state)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override;
  void start() override { context_.set_idle(*state_, false); }
  void push(Batch& batch, LocalState& local, Next& next) override;
  void flush(LocalState& local) override;
  size_t prepare_drain() override;
  void drain(size_t task, LocalState& local, Next& next) override;

 private:
  QueryContext& context_;
  std::shared_ptr<JoinState> state_;
  std::mutex mutex_;
  std::vector<size_t> on_disk_;  // partitions
};

}  // namespace cq
