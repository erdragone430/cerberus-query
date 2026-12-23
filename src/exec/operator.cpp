#include "exec/operator.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <filesystem>
#include <utility>

namespace cq {
namespace {

constexpr uint32_t kSmallestBatch = 64;  // batches are not reduced below this
constexpr size_t kSmallestChunk = 4096;

struct Instance {
  Instance(Operator& op, MemoryManager& memory) : client(memory, &op.stats) {}
  MemoryClient client;
  std::unique_ptr<LocalState> local;
};

// Below the last operator, which keeps its input.
class End final : public Next {
 public:
  void push(Batch&) override { throw Error(ErrorKind::Internal, "the last operator of a pipeline produced output"); }
};

// Splits a thread's time between operators: one that pushes a batch
// downstream stops being charged until the call returns.
class Stopwatch {
 public:
  explicit Stopwatch(bool on) : on_(on) {}
  // Charges the time since the last switch and starts charging `to`.
  OperatorStats* switch_to(OperatorStats* to) {
    if (!on_) return nullptr;
    const auto now = std::chrono::steady_clock::now();
    if (running_ != nullptr) {
      running_->time_ns.fetch_add(static_cast<uint64_t>(std::chrono::nanoseconds(now - since_).count()), std::memory_order_relaxed);
    }
    since_ = now;
    return std::exchange(running_, to);
  }

 private:
  const bool on_;
  OperatorStats* running_ = nullptr;
  std::chrono::steady_clock::time_point since_;
};

// The part of a pipeline below operator `index`, as seen by one thread.
class Chain final : public Next {
 public:
  Chain(Pipeline& p, std::vector<std::unique_ptr<Instance>>& instances, size_t index, QueryContext& context, Stopwatch& watch)
      : op_(*p.operators[index]), producer_(index == 0 ? nullptr : &p.operators[index - 1]->stats),
        local_(*instances[index]->local), context_(context), watch_(watch) {
    if (index + 1 < p.operators.size()) below_ = std::make_unique<Chain>(p, instances, index + 1, context, watch);
  }

  void push(Batch& batch) override {
    if (batch.active == 0) return;
    if (context_.cancelled.load(std::memory_order_relaxed)) throw Error(ErrorKind::Internal, "cancelled");
    producer_->rows.fetch_add(batch.active, std::memory_order_relaxed);
    OperatorStats* const caller = watch_.switch_to(&op_.stats);
    op_.push(batch, local_, next());
    watch_.switch_to(caller);
  }

  Next& next() { return below_ ? static_cast<Next&>(*below_) : end_; }
  Chain* below() { return below_.get(); }

 private:
  Operator& op_;
  OperatorStats* producer_;
  LocalState& local_;
  QueryContext& context_;
  Stopwatch& watch_;
  std::unique_ptr<Chain> below_;
  End end_;
};

// What each operator of a pipeline needs per thread to be sure to progress.
std::vector<size_t> workspace(Pipeline& p) {
  std::vector<size_t> bytes;
  for (auto& op : p.operators) {
    MemoryManager unlimited;
    MemoryClient client(unlimited);
    const auto local = op->make_local(client);
    bytes.push_back(client.used() + op->dynamic_minimum());
  }
  return bytes;
}

size_t sum(const std::vector<size_t>& v, size_t from = 0) {
  size_t s = 0;
  for (size_t i = from; i < v.size(); ++i) s += v[i];
  return s;
}

void guarantee(MemoryClient& client, size_t bytes) {
  if (!client.try_set_guarantee(bytes)) throw Error(ErrorKind::Internal, "memory guarantee broken");
}

// `later` holds what the following pipelines will need, as far as this one
// does not hold as much itself.
void run_pipeline(Pipeline& pipeline, QueryContext& context, const std::vector<size_t>& needs, size_t needed_later,
                  MemoryClient& later) {
  const auto rest = [&](size_t held) { return needed_later - std::min(needed_later, held); };
  std::vector<std::unique_ptr<Instance>> instances;
  guarantee(later, rest(sum(needs)));
  for (size_t i = 0; i < needs.size(); ++i) {
    instances.push_back(std::make_unique<Instance>(*pipeline.operators[i], context.memory));
    guarantee(instances.back()->client, needs[i]);
  }
  for (size_t i = 0; i < needs.size(); ++i) instances[i]->local = pipeline.operators[i]->make_local(instances[i]->client);

  Stopwatch watch(context.measure_time);
  Chain head(pipeline, instances, 0, context, watch);
  Chain* chain = &head;
  for (size_t i = 0; chain != nullptr; ++i, chain = chain->below()) {
    Operator& op = *pipeline.operators[i];
    LocalState& local = *instances[i]->local;
    watch.switch_to(&op.stats);
    op.flush(local);
    const size_t tasks = op.prepare_drain();
    for (size_t t = 0; t < tasks; ++t) op.drain(t, local, chain->next());
    op.finish();
    watch.switch_to(nullptr);
    // The operators below may use the memory of the finished one.
    instances[i].reset();
    guarantee(later, rest(sum(needs, i + 1)));
  }
}

}  // namespace

QueryContext::QueryContext(MemoryManager& m, uint32_t batch, std::string spill_directory, FaultInjection faults)
    : memory(m),
      batch_size(batch),
      chunk_size(std::clamp<size_t>(std::bit_floor(m.limit() / 256), kSmallestChunk, 64 * 1024)),
      spill(spill_directory.empty() ? std::filesystem::temp_directory_path().string() : std::move(spill_directory), faults) {}

void run_pipelines(std::vector<Pipeline>& pipelines, QueryContext& context) {
  std::vector<std::vector<size_t>> needs(pipelines.size());
  const auto measure = [&] {
    size_t most = 0;
    for (size_t i = 0; i < pipelines.size(); ++i) {
      needs[i] = workspace(pipelines[i]);
      most = std::max(most, sum(needs[i]));
    }
    return most;
  };
  const uint32_t batch_size = std::exchange(context.batch_size, std::min(context.batch_size, kSmallestBatch));
  const size_t chunk_size = std::exchange(context.chunk_size, kSmallestChunk);
  context.minimum_memory = measure();
  context.batch_size = batch_size;
  context.chunk_size = chunk_size;
  size_t most;
  for (;;) {
    most = measure();
    if (most <= context.memory.limit() / 2 || context.batch_size <= kSmallestBatch) break;
    context.batch_size = std::max(context.batch_size / 2, kSmallestBatch);
  }
  if (most > context.memory.limit()) {
    throw Error(ErrorKind::OutOfMemory, "out of memory: this query needs at least " + format_bytes(most) + ", the limit is " +
                                            format_bytes(context.memory.limit()));
  }
  MemoryClient later(context.memory);
  guarantee(later, most);
  for (size_t i = 0; i < pipelines.size(); ++i) {
    size_t needed_later = 0;
    for (size_t j = i + 1; j < pipelines.size(); ++j) needed_later = std::max(needed_later, sum(needs[j]));
    // Between two pipelines nothing runs, so moving the guarantee is safe.
    run_pipeline(pipelines[i], context, needs[i], needed_later, later);
    pipelines[i].operators.clear();
  }
}

}  // namespace cq
