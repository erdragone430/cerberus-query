#include "exec/basic_operators.h"

namespace cq {
namespace {

struct FilterLocal final : LocalState {
  FilterLocal(MemoryClient& client, const ExprPtr& predicate, uint32_t capacity)
      : predicate(predicate, client, capacity), sel(client, capacity * sizeof(uint32_t)) {}
  ExprEval predicate;
  Buffer sel;
};

struct ProjectLocal final : LocalState {
  std::vector<ExprEval> exprs;
  Batch out;
};

}  // namespace

std::unique_ptr<LocalState> FilterOperator::make_local(MemoryClient& client) {
  return std::make_unique<FilterLocal>(client, predicate_, context_.batch_size);
}

void FilterOperator::push(Batch& batch, LocalState& local, Next& next) {
  auto& l = static_cast<FilterLocal&>(local);
  // The producer's view of the batch must survive, so restore what we change.
  const uint32_t* sel = batch.sel;
  const uint32_t active = batch.active;
  batch.active = l.predicate.select(batch, sel, active, l.sel.as<uint32_t>());
  if (batch.active != active) batch.sel = l.sel.as<uint32_t>();
  next.push(batch);
  batch.sel = sel;
  batch.active = active;
}

std::unique_ptr<LocalState> ProjectOperator::make_local(MemoryClient& client) {
  auto l = std::make_unique<ProjectLocal>();
  for (const auto& e : exprs_) l->exprs.emplace_back(e, client, context_.batch_size);
  l->out.columns.resize(exprs_.size());
  return l;
}

void ProjectOperator::push(Batch& batch, LocalState& local, Next& next) {
  auto& l = static_cast<ProjectLocal&>(local);
  for (size_t c = 0; c < l.exprs.size(); ++c) l.out.columns[c] = l.exprs[c].eval(batch, batch.sel, batch.active);
  l.out.rows = batch.rows;
  l.out.sel = batch.sel;
  l.out.active = batch.active;
  next.push(l.out);
}

void ResultOperator::push(Batch& batch, LocalState&, Next&) {
  std::lock_guard lock(mutex_);
  std::vector<Value> row(batch.columns.size());
  for (uint32_t k = 0; k < batch.active; ++k) {
    for (size_t c = 0; c < row.size(); ++c) row[c] = batch.columns[c].value(batch.row(k));
    callback_(row);
  }
}

}  // namespace cq
