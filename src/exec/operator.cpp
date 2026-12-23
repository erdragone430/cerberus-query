#include "exec/operator.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace cq {
namespace {

constexpr uint32_t kGoodBatch = 512;     // below this, fewer threads are the better way to save memory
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

// Blocks until all threads have arrived; the last one runs `then` first. Unlike
// std::barrier it does not spin, which costs whole time slices on a busy machine.
class Barrier {
 public:
  explicit Barrier(size_t threads) : threads_(threads) {}
  template <class F>
  void arrive(F&& then) {
    std::unique_lock lock(mutex_);
    if (++arrived_ < threads_) {
      const uint64_t round = round_;
      all_here_.wait(lock, [&] { return round_ != round; });
      return;
    }
    then();
    arrived_ = 0;
    ++round_;
    all_here_.notify_all();
  }
  // Threads that will never arrive. The caller still has to.
  void leave(size_t threads) {
    std::lock_guard lock(mutex_);
    threads_ -= threads;
  }

 private:
  size_t threads_;
  size_t arrived_ = 0;
  uint64_t round_ = 0;
  std::mutex mutex_;
  std::condition_variable all_here_;
};

// Runs one pipeline on context.threads threads that move from stage to stage
// together. The first error stops all of them and is rethrown.
class PipelineRun {
 public:
  // `later` holds what the following pipelines will need, as far as this one
  // does not hold as much itself.
  PipelineRun(Pipeline& pipeline, QueryContext& context, const std::vector<size_t>& needs, size_t needed_later, MemoryClient& later)
      : p_(pipeline), context_(context), needs_(needs), needed_later_(needed_later), later_(later),
        barrier_(context.threads), instances_(context.threads) {}

  void run() {
    for (auto& op : p_.operators) op->start();
    hold_for_later(0);
    for (auto& mine : instances_) {
      for (size_t i = 0; i < needs_.size(); ++i) {
        mine.push_back(std::make_unique<Instance>(*p_.operators[i], context_.memory));
        guarantee(mine.back()->client, needs_[i]);
      }
    }
    {
      std::vector<std::jthread> others;
      const size_t wanted = instances_.size() - 1;
      guarded([&] {
        try {
          while (others.size() < wanted) {
            const size_t t = others.size() + 1;
            if (t == context_.fail_thread) throw std::system_error(EAGAIN, std::generic_category());
            others.emplace_back([this, t] { work(t); });
          }
        } catch (const std::system_error& e) {
          throw Error(ErrorKind::Execution, "cannot start " + std::to_string(wanted + 1) + " threads: " + e.what());
        }
      });
      barrier_.leave(wanted - others.size());
      work(0);
    }
    if (error_) std::rethrow_exception(error_);
  }

 private:
  void hold_for_later(size_t first_operator) {
    guarantee(later_, needed_later_ - std::min(needed_later_, context_.threads * sum(needs_, first_operator)));
  }

  // Does nothing once any thread has failed.
  template <class F>
  void guarded(F&& f) {
    if (context_.cancelled.load(std::memory_order_relaxed)) return;
    try {
      f();
    } catch (...) {
      std::lock_guard lock(error_mutex_);
      if (!error_) error_ = std::current_exception();  // before the others can fail with "cancelled"
      context_.cancelled = true;
    }
  }

  void work(size_t thread) {
    auto& mine = instances_[thread];
    Stopwatch watch(context_.measure_time);
    std::unique_ptr<Chain> head;
    guarded([&] {
      for (size_t i = 0; i < mine.size(); ++i) mine[i]->local = p_.operators[i]->make_local(mine[i]->client);
      head = std::make_unique<Chain>(p_, mine, 0, context_, watch);
    });
    Chain* chain = head.get();
    for (size_t i = 0; i < mine.size(); ++i) {
      Operator& op = *p_.operators[i];
      // This thread has pushed all it ever will into the operator.
      watch.switch_to(&op.stats);
      guarded([&] { op.flush(*mine[i]->local); });
      barrier_.arrive([&] {
        // So have the others: the operator above is done, this one can drain.
        tasks_ = next_task_ = 0;
        if (i > 0) release(i - 1);
        guarded([&] { tasks_ = op.prepare_drain(); });
      });
      guarded([&] {
        for (size_t t; !context_.cancelled.load(std::memory_order_relaxed) && (t = next_task_.fetch_add(1)) < tasks_;) {
          op.drain(t, *mine[i]->local, chain->next());
        }
      });
      watch.switch_to(nullptr);
      mine[i]->local.reset();
      if (chain != nullptr) chain = chain->below();
    }
    barrier_.arrive([&] { release(mine.size() - 1); });
  }

  // Lets the operators below, and pipelines to come, use the operator's memory.
  void release(size_t i) {
    for (auto& mine : instances_) mine[i].reset();
    guarded([&] {
      p_.operators[i]->finish();
      hold_for_later(i + 1);
    });
  }

  Pipeline& p_;
  QueryContext& context_;
  const std::vector<size_t>& needs_;
  const size_t needed_later_;
  MemoryClient& later_;
  Barrier barrier_;
  std::vector<std::vector<std::unique_ptr<Instance>>> instances_;  // per thread and operator
  size_t tasks_ = 0;
  std::atomic<size_t> next_task_{0};
  std::mutex error_mutex_;
  std::exception_ptr error_;
};

}  // namespace

QueryContext::QueryContext(MemoryManager& m, uint32_t batch, std::string spill_directory, FaultInjection faults, uint32_t num_threads)
    : memory(m),
      batch_size(batch),
      threads(num_threads),
      fail_thread(faults.fail_thread),
      chunk_size(std::clamp<size_t>(std::bit_floor(m.limit() / num_threads / 256), kSmallestChunk, 64 * 1024)),
      spill(spill_directory.empty() ? std::filesystem::temp_directory_path().string() : std::move(spill_directory), faults) {}

bool QueryContext::reclaim_idle(const OperatorStats& running) {
  std::lock_guard lock(idle_mutex_);
  const auto largest = std::max_element(idle_.begin(), idle_.end(), [](auto* a, auto* b) { return a->bytes() < b->bytes(); });
  if (largest == idle_.end()) return false;
  const size_t before = (*largest)->bytes();
  if (static_cast<int64_t>(before) <= running.memory.load(std::memory_order_relaxed)) return false;
  (*largest)->shrink();
  return (*largest)->bytes() < before;
}

void QueryContext::set_idle(IdleState& state, bool idle) {
  std::lock_guard lock(idle_mutex_);
  if (idle) idle_.push_back(&state);
  else std::erase(idle_, &state);
}

void run_pipelines(std::vector<Pipeline>& pipelines, QueryContext& context) {
  std::vector<std::vector<size_t>> needs(pipelines.size());
  const auto measure = [&] {
    size_t most = 0;
    for (size_t i = 0; i < pipelines.size(); ++i) {
      needs[i] = workspace(pipelines[i]);
      most = std::max(most, context.threads * sum(needs[i]));
    }
    return most;
  };
  const uint32_t batch_size = std::exchange(context.batch_size, std::min(context.batch_size, kSmallestBatch));
  const size_t chunk_size = std::exchange(context.chunk_size, kSmallestChunk);
  const uint32_t threads = std::exchange(context.threads, 1);
  context.minimum_memory = measure();
  context.threads = threads;
  context.batch_size = batch_size;
  context.chunk_size = chunk_size;
  size_t most;
  for (;;) {
    most = measure();
    if (most <= context.memory.limit() / 2) break;
    if (context.batch_size > (context.threads > 1 ? kGoodBatch : kSmallestBatch)) {
      context.batch_size = std::max(context.batch_size / 2, kSmallestBatch);
    } else if (context.threads > 1) {
      context.threads /= 2;
    } else if (context.chunk_size > kSmallestChunk) {
      context.chunk_size /= 2;
    } else {
      break;
    }
  }
  if (most > context.memory.limit()) {
    throw Error(ErrorKind::OutOfMemory, "out of memory: this query needs at least " + format_bytes(most) + ", the limit is " +
                                            format_bytes(context.memory.limit()));
  }
  MemoryClient later(context.memory);
  guarantee(later, most);
  for (size_t i = 0; i < pipelines.size(); ++i) {
    size_t needed_later = 0;
    for (size_t j = i + 1; j < pipelines.size(); ++j) needed_later = std::max(needed_later, context.threads * sum(needs[j]));
    // Between two pipelines nothing runs, so moving the guarantee is safe.
    PipelineRun(pipelines[i], context, needs[i], needed_later, later).run();
    pipelines[i].operators.clear();
  }
}

}  // namespace cq
