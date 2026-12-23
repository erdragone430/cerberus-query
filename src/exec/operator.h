// Push-based execution. A pipeline is a chain of operators op[0..n]: op[0]
// produces batches, the last one keeps its input. Each operator is shared by
// all threads; what a thread needs for itself lives in a LocalState.
//
// A pipeline runs in stages, one per operator, in order:
//   flush(local)     every thread: this one will push no more into the operator
//   prepare_drain()  one thread: how many tasks of held-back work are there?
//   drain(task)      any thread, tasks in parallel, output pushed downstream
//   finish()         one thread: release what is no longer needed
// For a source, the tasks are its morsels. For a join, they are the partitions
// that went to disk. For a sink, they are the work of finalizing its result.
#pragma once
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "common/vector.h"
#include "memory/memory_manager.h"
#include "memory/spill_file.h"

namespace cq {

// What a finished pipeline left in memory for one that has not started yet.
// Nobody uses it meanwhile, so it can go to disk to make room.
class IdleState {
 public:
  virtual size_t bytes() const = 0;
  virtual void shrink() = 0;  // moves a part to disk

 protected:
  ~IdleState() = default;
};

struct QueryContext {
  explicit QueryContext(MemoryManager& m, uint32_t batch = 2048, std::string spill_directory = {}, FaultInjection faults = {},
                        uint32_t threads = 1);

  MemoryManager& memory;
  uint32_t batch_size;
  uint32_t threads;
  const uint32_t fail_thread;  // see FaultInjection
  size_t minimum_memory = 0;  // set by run_pipelines
  size_t chunk_size;  // largest regular row chunk, also the unit of spill I/O
  SpillFile spill;
  std::atomic<bool> cancelled{false};
  bool measure_time = false;  // per operator
  // Memory can outlive the operator that reserved it (a sink's result), so the
  // counters it reports to live as long as the query.
  std::deque<OperatorStats> stats;

  // For an operator that was refused memory, before it spills its own: takes
  // some from the largest idle state, provided that holds more than the
  // operator does. So a hash table kept for later cannot starve what runs now,
  // and is not given up for the last few bytes of something larger either.
  bool reclaim_idle(const OperatorStats& running);
  void set_idle(IdleState& state, bool idle);

  OperatorStats& add_stats(std::string name) {
    stats.emplace_back().name = std::move(name);
    return stats.back();
  }

 private:
  std::mutex idle_mutex_;
  std::vector<IdleState*> idle_;
};

struct LocalState {
  virtual ~LocalState() = default;
};

class Operator;

// Receives the batches an operator produces.
class Next {
 public:
  virtual void push(Batch& batch) = 0;

 protected:
  ~Next() = default;
};

class Operator {
 public:
  Operator(QueryContext& context, std::string name) : stats(context.add_stats(std::move(name))) {}
  virtual ~Operator() = default;

  // Allocates everything a thread needs regardless of the data.
  virtual std::unique_ptr<LocalState> make_local(MemoryClient& client) = 0;
  // Memory beyond make_local that one thread needs to be sure to make progress.
  virtual size_t dynamic_minimum() const { return 0; }

  // One thread, before the pipeline runs.
  virtual void start() {}
  virtual void push(Batch&, LocalState&, Next&) {}
  virtual void flush(LocalState&) {}
  virtual size_t prepare_drain() { return 0; }
  virtual void drain(size_t, LocalState&, Next&) {}
  virtual void finish() {}

  OperatorStats& stats;
};

using OperatorPtr = std::unique_ptr<Operator>;

struct Pipeline {
  std::vector<OperatorPtr> operators;
};

// Runs the pipelines in order. State that one pipeline leaves for a later one
// (hash tables, groups, sorted runs) holds no guarantee, but what the pipelines
// need to make progress is guaranteed from the start, so that state can never
// starve them. Reduces batch size and threads if that need is large for the limit.
void run_pipelines(std::vector<Pipeline>& pipelines, QueryContext& context);

}  // namespace cq
