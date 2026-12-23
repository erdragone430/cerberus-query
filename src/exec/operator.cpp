#include "exec/operator.h"

namespace cq {
namespace {

struct Instance {
  Instance(Operator& op, MemoryManager& memory) : client(memory, &op.stats), local(op.make_local(client)) {}
  MemoryClient client;
  std::unique_ptr<LocalState> local;
};

// Below the last operator, which keeps its input.
class End final : public Next {
 public:
  void push(Batch&) override { throw Error(ErrorKind::Internal, "the last operator of a pipeline produced output"); }
};

// The part of a pipeline below operator `index`, as seen by one thread.
class Chain final : public Next {
 public:
  Chain(Pipeline& p, std::vector<std::unique_ptr<Instance>>& instances, size_t index, QueryContext& context)
      : op_(*p.operators[index]), local_(*instances[index]->local), context_(context) {
    if (index + 1 < p.operators.size()) below_ = std::make_unique<Chain>(p, instances, index + 1, context);
  }

  void push(Batch& batch) override {
    if (batch.active == 0) return;
    if (context_.cancelled.load(std::memory_order_relaxed)) throw Error(ErrorKind::Internal, "cancelled");
    op_.push(batch, local_, next());
  }

  Next& next() { return below_ ? static_cast<Next&>(*below_) : end_; }
  Chain* below() { return below_.get(); }

 private:
  Operator& op_;
  LocalState& local_;
  QueryContext& context_;
  std::unique_ptr<Chain> below_;
  End end_;
};

}  // namespace

void run_pipeline(Pipeline& pipeline, QueryContext& context) {
  std::vector<std::unique_ptr<Instance>> instances;
  for (auto& op : pipeline.operators) instances.push_back(std::make_unique<Instance>(*op, context.memory));
  Chain head(pipeline, instances, 0, context);
  Chain* chain = &head;
  for (size_t i = 0; chain != nullptr; ++i, chain = chain->below()) {
    Operator& op = *pipeline.operators[i];
    LocalState& local = *instances[i]->local;
    op.flush(local);
    const size_t tasks = op.prepare_drain();
    for (size_t t = 0; t < tasks; ++t) op.drain(t, local, chain->next());
    op.finish();
  }
}

}  // namespace cq
