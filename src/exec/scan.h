// Table scan: one morsel per row group.
#pragma once
#include <memory>
#include <vector>

#include "exec/operator.h"
#include "plan/expr.h"
#include "storage/parquet_table.h"

namespace cq {

class ScanOperator final : public Operator {
 public:
  // `columns` are positions in the table; the batch has them in this order.
  // Row groups whose statistics rule out any of the `skip` predicates (over
  // table positions) are not read.
  ScanOperator(QueryContext& context, std::shared_ptr<const ParquetTable> table, std::vector<int> columns,
               const std::vector<ExprPtr>& skip = {});

  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override { return decode_memory_; }
  size_t prepare_drain() override { return row_groups_.size(); }
  void drain(size_t task, LocalState& local, Next& next) override;

 private:
  QueryContext& context_;
  std::shared_ptr<const ParquetTable> table_;
  std::vector<int> columns_;
  std::vector<int> row_groups_;
  const size_t decode_memory_;
};

}  // namespace cq
