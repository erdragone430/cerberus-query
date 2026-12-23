#include "exec/scan.h"

#include <algorithm>

namespace cq {
namespace {
struct ScanLocal final : LocalState {
  ScanLocal(const ParquetTable& table, const std::vector<int>& columns, MemoryClient& client, uint32_t batch_size)
      : reader(table, columns, client, batch_size) {}
  ParquetReader reader;
};
}  // namespace

ScanOperator::ScanOperator(QueryContext& context, std::shared_ptr<const ParquetTable> table, std::vector<int> columns,
                           const std::vector<ExprPtr>& skip)
    : Operator(context, "Scan"), context_(context), table_(std::move(table)), columns_(std::move(columns)),
      decode_memory_(table_->decode_memory(columns_)) {
  for (int g = 0; g < table_->num_row_groups(); ++g) {
    if (std::all_of(skip.begin(), skip.end(), [&](const auto& p) { return table_->may_match(g, *p); })) row_groups_.push_back(g);
  }
  stats.row_groups = static_cast<uint64_t>(table_->num_row_groups());
  stats.row_groups_read = row_groups_.size();
}

std::unique_ptr<LocalState> ScanOperator::make_local(MemoryClient& client) {
  return std::make_unique<ScanLocal>(*table_, columns_, client, context_.batch_size);
}

void ScanOperator::drain(size_t task, LocalState& local, Next& next) {
  auto& reader = static_cast<ScanLocal&>(local).reader;
  reader.open_row_group(row_groups_[task]);
  Batch batch;
  while (reader.next(batch)) next.push(batch);
  reader.close();  // decoder memory goes back to the budget between morsels
}

}  // namespace cq
