// Hash join. The build side is split into 16 hash partitions, each with its
// own bucket array over chained rows.
#pragma once
#include <array>
#include <mutex>

#include "exec/aggregate.h"
#include "exec/operator.h"
#include "exec/row_store.h"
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

struct JoinState {
  explicit JoinState(JoinSpec s);
  char* next_of(const char* r) const { return row::load<char*>(r + build_rows.extra_offset()); }

  JoinSpec spec;
  RowLayout build_rows;             // keys, then the other output columns, then the chain pointer
  std::vector<int> build_columns;   // batch position of each column of build_rows
  std::vector<int> output_column;   // per spec.output: probe position or column of build_rows

  std::unique_ptr<MemoryClient> client;  // owns the build side between pipelines
  std::array<std::vector<RowStore>, kPartitions> partitions;
  std::array<JoinTable, kPartitions> tables;
};

class JoinBuild final : public Operator {
 public:
  JoinBuild(QueryContext& context, std::shared_ptr<JoinState> state)
      : Operator(context, "Join build"), context_(context), state_(std::move(state)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  void push(Batch& batch, LocalState& local, Next& next) override;
  void flush(LocalState& local) override;
  size_t prepare_drain() override { return kPartitions; }
  void drain(size_t task, LocalState& local, Next& next) override;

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
  void push(Batch& batch, LocalState& local, Next& next) override;
  void finish() override;

 private:
  QueryContext& context_;
  std::shared_ptr<JoinState> state_;
};

}  // namespace cq
