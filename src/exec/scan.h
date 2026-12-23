// Table scan: one morsel per row group.
#pragma once
#include <memory>
#include <vector>

#include "exec/operator.h"
#include "storage/parquet_table.h"

namespace cq {

class ScanOperator final : public Operator {
 public:
  // `columns` are positions in the table; the batch has them in this order.
  ScanOperator(QueryContext& context, std::shared_ptr<const ParquetTable> table, std::vector<int> columns);

  std::unique_ptr<LocalState> make_local(MemoryClient& client) override;
  size_t dynamic_minimum() const override { return table_->decode_memory(columns_); }
  size_t prepare_drain() override { return row_groups_.size(); }
  void drain(size_t task, LocalState& local, Next& next) override;

 private:
  QueryContext& context_;
  std::shared_ptr<const ParquetTable> table_;
  std::vector<int> columns_;
  std::vector<int> row_groups_;
};

}  // namespace cq
