#include "storage/parquet_table.h"

#include <arrow/io/file.h>
#include <arrow/memory_pool.h>
#include <arrow/status.h>
#include <parquet/api/reader.h>

#include <algorithm>
#include <cstdlib>

namespace cq {
namespace {

// Runs f, translating Arrow's exceptions into ours.
template <class F>
auto guarded(const std::string& path, F&& f) {
  try {
    return f();
  } catch (const Error&) {
    throw;
  } catch (const std::exception& e) {  // parquet::ParquetException and friends
    throw Error(ErrorKind::Io, "cannot read '" + path + "': " + e.what());
  }
}

TableColumn describe(const parquet::ColumnDescriptor& d) {
  TableColumn c{d.name(), {}, {}};
  auto unsupported = [&](const std::string& why) {
    c.unsupported = why;
    return c;
  };
  if (d.max_repetition_level() > 0 || d.path()->ToDotVector().size() > 1) return unsupported("nested type");
  const auto& logical = d.logical_type();
  if (logical->is_decimal()) {
    const auto& dec = static_cast<const parquet::DecimalLogicalType&>(*logical);
    if (dec.precision() > 38) return unsupported("decimal with more than 38 digits");
    if (d.physical_type() == parquet::Type::BYTE_ARRAY) return unsupported("variable-length decimal");
    if (d.physical_type() == parquet::Type::FIXED_LEN_BYTE_ARRAY && d.type_length() > 16) {
      return unsupported("decimal wider than 16 bytes");
    }
    c.type = Type::decimal(dec.precision(), dec.scale());
    return c;
  }
  switch (d.physical_type()) {
    case parquet::Type::BOOLEAN: c.type = {TypeId::Bool}; return c;
    case parquet::Type::DOUBLE: c.type = {TypeId::Double}; return c;
    case parquet::Type::INT32:
    case parquet::Type::INT64: {
      const bool wide = d.physical_type() == parquet::Type::INT64;
      if (logical->is_date()) {
        c.type = {TypeId::Date};
        return c;
      }
      if (logical->is_int()) {
        const auto& i = static_cast<const parquet::IntLogicalType&>(*logical);
        if (!i.is_signed() && i.bit_width() >= 32) return unsupported("unsigned integer");
      } else if (!logical->is_none()) {
        return unsupported(logical->ToString());
      }
      c.type = {wide ? TypeId::Int64 : TypeId::Int32};
      return c;
    }
    case parquet::Type::BYTE_ARRAY:
      if (!logical->is_string()) return unsupported("binary data");
      c.type = {TypeId::Varchar};
      return c;
    default: return unsupported(parquet::TypeToString(d.physical_type()));
  }
}

int128 from_big_endian(const uint8_t* p, int len) {
  int128 v = static_cast<int8_t>(p[0]);
  for (int i = 1; i < len; ++i) v = static_cast<int128>(static_cast<uint128>(v) << 8 | p[i]);
  return v;
}

}  // namespace

ParquetTable::ParquetTable(std::string path) : path_(std::move(path)) {
  guarded(path_, [&] {
    metadata_ = parquet::ParquetFileReader::OpenFile(path_, /*memory_map=*/false)->metadata();
    for (int c = 0; c < metadata_->num_columns(); ++c) columns_.push_back(describe(*metadata_->schema()->Column(c)));
  });
}

int64_t ParquetTable::num_rows() const { return metadata_->num_rows(); }
int ParquetTable::num_row_groups() const { return metadata_->num_row_groups(); }
int64_t ParquetTable::row_group_rows(int rg) const { return metadata_->RowGroup(rg)->num_rows(); }

size_t ParquetTable::decode_memory(const std::vector<int>& columns) const {
  size_t most = 0;
  for (int g = 0; g < num_row_groups(); ++g) {
    const auto group = metadata_->RowGroup(g);
    size_t total = 0;
    for (int c : columns) {
      const auto chunk = group->ColumnChunk(c);
      // Worst case: the chunk is a single page, held compressed and
      // decompressed at once, plus decoder state and the read buffer.
      total += static_cast<size_t>(std::max<int64_t>(chunk->total_compressed_size(), 0) +
                                   std::max<int64_t>(chunk->total_uncompressed_size(), 0)) + 48 * 1024;
    }
    most = std::max(most, total);
  }
  return most;
}

// Arrow allocates through this, so its buffers count against the query's budget.
class ParquetReader::Pool final : public arrow::MemoryPool {
 public:
  explicit Pool(MemoryClient& client) : client_(client) {}

  arrow::Status Allocate(int64_t size, int64_t alignment, uint8_t** out) override {
    if (size < 0) return arrow::Status::Invalid("negative allocation");
    if (size == 0) {
      *out = empty_;
      return arrow::Status::OK();
    }
    const auto bytes = static_cast<size_t>(size);
    if (!client_.try_reserve(bytes)) {
      refused = true;
      return arrow::Status::OutOfMemory("memory limit");
    }
    const auto align = static_cast<size_t>(std::max<int64_t>(alignment, 64));
    *out = static_cast<uint8_t*>(std::aligned_alloc(align, (bytes + align - 1) / align * align));
    if (*out == nullptr) {
      client_.release(bytes);
      refused = true;
      return arrow::Status::OutOfMemory("operating system");
    }
    allocated_ += size;
    total_ += size;
    ++count_;
    return arrow::Status::OK();
  }

  arrow::Status Reallocate(int64_t old_size, int64_t new_size, int64_t alignment, uint8_t** ptr) override {
    uint8_t* fresh = nullptr;
    ARROW_RETURN_NOT_OK(Allocate(new_size, alignment, &fresh));
    std::memcpy(fresh, *ptr, static_cast<size_t>(std::min(old_size, new_size)));
    Free(*ptr, old_size, alignment);
    *ptr = fresh;
    return arrow::Status::OK();
  }

  void Free(uint8_t* buffer, int64_t size, int64_t) override {
    if (buffer == empty_) return;
    std::free(buffer);
    client_.release(static_cast<size_t>(size));
    allocated_ -= size;
  }

  int64_t bytes_allocated() const override { return allocated_; }
  int64_t total_bytes_allocated() const override { return total_; }
  int64_t num_allocations() const override { return count_; }
  std::string backend_name() const override { return "cerberus"; }

  bool refused = false;

 private:
  MemoryClient& client_;
  alignas(64) uint8_t empty_[64] = {};
  int64_t allocated_ = 0;
  int64_t total_ = 0;
  int64_t count_ = 0;
};

struct ParquetReader::Column {
  const parquet::ColumnDescriptor* descr = nullptr;
  Type type;
  VectorBuffer out;
  std::vector<Buffer> copied_strings;  // of the current batch
  std::shared_ptr<parquet::ColumnReader> reader;

  // Decodes n rows. Values arrive densely packed, NULLs only as levels.
  template <class DType, class Convert>
  Vector read(uint32_t n, int16_t* levels, MemoryClient& client, Convert convert);
  Vector read(uint32_t n, int16_t* levels, MemoryClient& client);
};

template <class DType, class Convert>
Vector ParquetReader::Column::read(uint32_t n, int16_t* levels, MemoryClient& client, Convert convert) {
  using Raw = typename DType::c_type;
  using Out = decltype(convert(std::declval<Raw>()));
  static_assert(sizeof(Raw) <= sizeof(Out));
  auto& typed = static_cast<parquet::TypedColumnReader<DType>&>(*reader);
  copied_strings.clear();
  Out* const data = out.as<Out>();
  // Raw values go to the end of the output array and are widened front to back.
  Raw* const raw = reinterpret_cast<Raw*>(data + n) - n;
  uint32_t rows = 0;
  uint32_t values = 0;
  uint32_t safe = 0;  // values whose bytes no longer depend on the current page
  while (rows < n) {
    if constexpr (std::is_same_v<DType, parquet::ByteArrayType>) {
      // Another read may load the next page and free the bytes behind the
      // strings decoded so far. This happens only where a batch crosses pages.
      size_t bytes = 0;
      for (uint32_t i = safe; i < values; ++i) bytes += raw[i].len;
      if (bytes > 0) {
        Buffer copy(client, bytes);
        char* p = copy.data();
        for (uint32_t i = safe; i < values; ++i) {
          std::memcpy(p, raw[i].ptr, raw[i].len);
          raw[i].ptr = reinterpret_cast<uint8_t*>(p);
          p += raw[i].len;
        }
        copied_strings.push_back(std::move(copy));
      }
      safe = values;
    }
    int64_t got = 0;
    const int64_t read = typed.ReadBatch(n - rows, levels ? levels + rows : nullptr, nullptr, raw + values, &got);
    if (read == 0 && got == 0) throw parquet::ParquetException("column ends early");
    values += static_cast<uint32_t>(got);
    rows += static_cast<uint32_t>(read);
  }
  if constexpr (!std::is_same_v<Raw, Out>) {
    for (uint32_t i = 0; i < values; ++i) {
      Raw v;
      std::memcpy(&v, raw + i, sizeof v);  // input and output overlap
      const Out converted = convert(v);
      std::memcpy(data + i, &converted, sizeof converted);
    }
  }  // else raw and data are the same array
  if (values == n) return out.view(false);
  uint64_t* valid = out.valid();
  uint32_t v = values;
  for (uint32_t i = n; i-- > 0;) {
    if (levels[i] != 0) {
      set_bit(valid, i);
      data[i] = data[--v];
    } else {
      clear_bit(valid, i);
    }
  }
  return out.view(true);
}

Vector ParquetReader::Column::read(uint32_t n, int16_t* levels, MemoryClient& client) {
  if (descr->max_definition_level() == 0) levels = nullptr;
  const bool wide = phys(type) == Phys::I128;
  switch (descr->physical_type()) {
    case parquet::Type::BOOLEAN:
      return read<parquet::BooleanType>(n, levels, client, [](bool v) { return static_cast<int8_t>(v); });
    case parquet::Type::INT32:
      if (phys(type) == Phys::I32) return read<parquet::Int32Type>(n, levels, client, [](int32_t v) { return v; });
      if (wide) return read<parquet::Int32Type>(n, levels, client, [](int32_t v) { return int128{v}; });
      return read<parquet::Int32Type>(n, levels, client, [](int32_t v) { return int64_t{v}; });
    case parquet::Type::INT64:
      if (wide) return read<parquet::Int64Type>(n, levels, client, [](int64_t v) { return int128{v}; });
      return read<parquet::Int64Type>(n, levels, client, [](int64_t v) { return v; });
    case parquet::Type::DOUBLE:
      return read<parquet::DoubleType>(n, levels, client, [](double v) { return v; });
    case parquet::Type::BYTE_ARRAY:
      return read<parquet::ByteArrayType>(n, levels, client, [](parquet::ByteArray v) {
        return string_view(reinterpret_cast<const char*>(v.ptr), v.len);
      });
    case parquet::Type::FIXED_LEN_BYTE_ARRAY: {
      const int len = descr->type_length();
      if (wide) return read<parquet::FLBAType>(n, levels, client, [len](parquet::FLBA v) { return from_big_endian(v.ptr, len); });
      return read<parquet::FLBAType>(
          n, levels, client, [len](parquet::FLBA v) { return static_cast<int64_t>(from_big_endian(v.ptr, len)); });
    }
    default: throw Error(ErrorKind::Internal, "unexpected Parquet type");
  }
}

ParquetReader::ParquetReader(const ParquetTable& table, std::vector<int> columns, MemoryClient& client,
                             uint32_t batch_size)
    : table_(table), indices_(std::move(columns)), client_(client), batch_size_(batch_size),
      pool_(std::make_unique<Pool>(client)), levels_(client, batch_size * sizeof(int16_t)) {
  for (int c : indices_) {
    const TableColumn& info = table.columns()[static_cast<size_t>(c)];
    if (!info.unsupported.empty()) {
      throw Error(ErrorKind::Unsupported, "column '" + info.name + "' has an unsupported type: " + info.unsupported);
    }
    Column column;
    column.descr = table.metadata()->schema()->Column(c);
    column.type = info.type;
    column.out = VectorBuffer(client, info.type, batch_size);
    columns_.push_back(std::move(column));
  }
}

ParquetReader::~ParquetReader() { close(); }

void ParquetReader::close() {
  for (auto& c : columns_) {
    c.reader.reset();
    c.copied_strings.clear();
  }
  row_group_.reset();
  file_.reset();
  rows_left_ = 0;
}

Error ParquetReader::decode_oom() const {
  return {ErrorKind::OutOfMemory, "out of memory: decoding '" + table_.path() + "' does not fit in " +
                                      format_bytes(client_.manager().limit())};
}

void ParquetReader::open_row_group(int row_group) {
  pool_->refused = false;
  try {
    guarded(table_.path(), [&] {
      for (auto& c : columns_) c.reader.reset();
      row_group_.reset();
      if (!file_) {
        parquet::ReaderProperties properties(pool_.get());
        properties.enable_buffered_stream();  // hold one page, not the whole column chunk
        auto source = arrow::io::ReadableFile::Open(table_.path(), pool_.get());
        PARQUET_THROW_NOT_OK(source.status());
        file_ = parquet::ParquetFileReader::Open(*source, properties, table_.metadata());
      }
      row_group_ = file_->RowGroup(row_group);
      for (size_t i = 0; i < columns_.size(); ++i) columns_[i].reader = row_group_->Column(indices_[i]);
      rows_left_ = table_.row_group_rows(row_group);
    });
  } catch (const Error&) {
    if (pool_->refused) throw decode_oom();
    throw;
  }
}

bool ParquetReader::next(Batch& batch) {
  if (rows_left_ == 0) return false;
  const auto n = static_cast<uint32_t>(std::min<int64_t>(rows_left_, batch_size_));
  try {
    guarded(table_.path(), [&] {
      batch.columns.resize(columns_.size());
      for (size_t i = 0; i < columns_.size(); ++i) {
        batch.columns[i] = columns_[i].read(n, levels_.as<int16_t>(), client_);
      }
    });
  } catch (const Error&) {
    if (pool_->refused) throw decode_oom();
    throw;
  }
  batch.rows = n;
  batch.sel = nullptr;
  batch.active = n;
  rows_left_ -= n;
  return true;
}

}  // namespace cq
