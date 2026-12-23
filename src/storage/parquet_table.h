// Parquet files through Arrow's low-level column readers, decoding straight
// into the engine's vectors.
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/vector.h"

namespace parquet {
class FileMetaData;
class ParquetFileReader;
class RowGroupReader;
}  // namespace parquet
namespace arrow {
class MemoryPool;
}

namespace cq {

struct TableColumn {
  std::string name;
  Type type;
  std::string unsupported;  // non-empty: why the column cannot be read
};

// What the footer says about one column of one row group. Bounds are
// inclusive and may be wider than the data.
struct ColumnStatistics {
  std::optional<Value> min;
  std::optional<Value> max;
  int64_t null_count = -1;      // -1: unknown
  int64_t distinct_count = -1;  // -1: unknown
};

struct Expr;

class ParquetTable {
 public:
  explicit ParquetTable(std::string path);  // throws Io, Unsupported

  const std::string& path() const { return path_; }
  const std::vector<TableColumn>& columns() const { return columns_; }
  int64_t num_rows() const;
  int num_row_groups() const;
  int64_t row_group_rows(int row_group) const;
  // Upper bound for the memory needed to decode `columns` of any one row group.
  size_t decode_memory(const std::vector<int>& columns) const;
  ColumnStatistics statistics(int row_group, int column) const;
  // False only if the statistics prove that no row of the group satisfies the
  // predicate, whose columns are positions in the table.
  bool may_match(int row_group, const Expr& predicate) const;
  const std::shared_ptr<parquet::FileMetaData>& metadata() const { return metadata_; }

 private:
  std::string path_;
  std::shared_ptr<parquet::FileMetaData> metadata_;
  std::vector<TableColumn> columns_;
};

// Decodes row groups for one thread. All of Arrow's allocations go through the
// client; a refused one surfaces as OutOfMemory.
class ParquetReader {
 public:
  ParquetReader(const ParquetTable& table, std::vector<int> columns, MemoryClient& client, uint32_t batch_size);
  ~ParquetReader();

  void open_row_group(int row_group);
  // Fills `batch` with the next rows; false at the end of the row group. Valid
  // until the following call.
  bool next(Batch& batch);
  void close();  // releases everything that depends on the data

 private:
  struct Column;
  class Pool;
  Error decode_oom() const;

  const ParquetTable& table_;
  std::vector<int> indices_;
  MemoryClient& client_;
  uint32_t batch_size_;
  std::unique_ptr<Pool> pool_;
  std::unique_ptr<parquet::ParquetFileReader> file_;
  std::shared_ptr<parquet::RowGroupReader> row_group_;
  std::vector<Column> columns_;
  Buffer levels_;
  int64_t rows_left_ = 0;
};

}  // namespace cq
