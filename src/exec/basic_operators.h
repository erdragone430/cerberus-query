// Filter, projection and the sink that hands rows to the caller.
#pragma once
#include <functional>
#include <mutex>

#include "exec/expression.h"
#include "exec/operator.h"

namespace cq {

class FilterOperator final : public Operator {
 public:
  FilterOperator(QueryContext& context, ExprPtr predicate)
      : Operator(context, "Filter"), context_(context), predicate_(std::move(predicate)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  void push(Batch& batch, LocalState& local, Next& next) override;

 private:
  QueryContext& context_;
  ExprPtr predicate_;
};

class ProjectOperator final : public Operator {
 public:
  ProjectOperator(QueryContext& context, std::vector<ExprPtr> exprs)
      : Operator(context, "Project"), context_(context), exprs_(std::move(exprs)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  void push(Batch& batch, LocalState& local, Next& next) override;

 private:
  QueryContext& context_;
  std::vector<ExprPtr> exprs_;
};

using RowCallback = std::function<void(const std::vector<Value>&)>;

// Ends the plan. Results belong to the caller and are not part of the budget.
class ResultOperator final : public Operator {
 public:
  ResultOperator(QueryContext& context, RowCallback callback) : Operator(context, "Result"), callback_(std::move(callback)) {}
  std::unique_ptr<LocalState> make_local(MemoryClient&) override { return std::make_unique<LocalState>(); }
  void push(Batch& batch, LocalState& local, Next& next) override;

 private:
  std::mutex mutex_;
  RowCallback callback_;
};

}  // namespace cq
