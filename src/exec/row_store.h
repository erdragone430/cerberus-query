// Row format shared by aggregation, join and sort.
//
// A row is a self-contained, relocatable block of bytes:
//
//   [hash: 8][size | flags: 4][null bits: 4+][fixed slots: 8 or 16 each][strings]
//
// Strings are stored as (offset from the row start, length), so a chunk of rows
// can be written to disk and read back at another address without touching its
// content. That makes spilling a plain write of memory that already exists: it
// needs no extra memory at the moment there is none.
#pragma once
#include <cassert>
#include <cstring>
#include <vector>

#include "common/vector.h"

namespace cq {

namespace row {
inline constexpr uint32_t kHeader = 12;  // null bits start here
inline constexpr uint32_t kDead = 1;     // replaced by a larger copy
inline constexpr uint32_t kMatched = 2;  // join: this probe row found a partner
inline constexpr uint32_t kFlags = 7;    // sizes are multiples of 8

template <class T>
inline T load(const char* p) {
  T v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
template <class T>
inline void store(char* p, const T& v) { std::memcpy(p, &v, sizeof v); }

inline uint64_t hash(const char* r) { return load<uint64_t>(r); }
inline uint32_t size(const char* r) { return load<uint32_t>(r + 8) & ~kFlags; }
inline bool has_flag(const char* r, uint32_t flag) { return load<uint32_t>(r + 8) & flag; }
inline void set_flag(char* r, uint32_t flag) { store<uint32_t>(r + 8, load<uint32_t>(r + 8) | flag); }
inline bool is_null(const char* r, size_t col) {
  return (static_cast<uint8_t>(r[kHeader + col / 8]) >> (col % 8)) & 1;
}
inline void set_null(char* r, size_t col) { r[kHeader + col / 8] = static_cast<char>(r[kHeader + col / 8] | (1 << (col % 8))); }
inline void clear_null(char* r, size_t col) { r[kHeader + col / 8] = static_cast<char>(r[kHeader + col / 8] & ~(1 << (col % 8))); }
}  // namespace row

class RowLayout {
 public:
  RowLayout() = default;
  // String columns from `growable_from` on keep spare capacity so that a new
  // MIN/MAX can often replace the old one in place. `extra` bytes are left
  // free for the owner after the columns.
  explicit RowLayout(std::vector<Type> types, size_t growable_from = SIZE_MAX, uint32_t extra = 0);

  size_t num_columns() const { return types_.size(); }
  Type type(size_t col) const { return types_[col]; }
  uint32_t offset(size_t col) const { return offsets_[col]; }
  uint32_t extra_offset() const { return extra_offset_; }
  uint32_t fixed_size() const { return fixed_size_; }
  bool has_strings() const { return !string_columns_.empty(); }

  string_view string_at(const char* r, size_t col) const {
    const char* slot = r + offsets_[col];
    return {r + row::load<uint32_t>(slot), row::load<uint32_t>(slot + 4)};
  }
  uint32_t string_capacity(const char* r, size_t col) const { return row::load<uint32_t>(r + offsets_[col] + 8); }
  template <class T>
  T get(const char* r, size_t col) const {
    if constexpr (std::is_same_v<T, string_view>) return string_at(r, col);
    else return row::load<T>(r + offsets_[col]);
  }

  // Bytes needed for each of the n selected rows of `columns`.
  void sizes(const Vector* columns, size_t num_columns, const uint32_t* rows, uint32_t n, uint32_t* out) const;
  // Fills in new rows at ptrs[]: header plus the first num_columns columns.
  // The remaining columns are zero and not NULL.
  void scatter(const Vector* columns, size_t num_columns, const uint32_t* rows, const uint64_t* hashes,
               const uint32_t* sizes, char* const* ptrs, uint32_t n) const;
  // Reads one column of n rows into `out`, at positions pos[k] (or k). Strings
  // point into the rows. Returns whether any value is NULL; the validity of
  // the written positions is always set.
  bool gather(size_t col, const char* const* ptrs, uint32_t n, const uint32_t* pos, const VectorBuffer& out) const;

  // Copies a row while giving growable string column `col` room for `len` bytes.
  uint32_t grown_size(const char* r, size_t col, uint32_t len) const;
  void copy_grown(const char* r, size_t col, uint32_t len, char* dst) const;

  // Splits idx[0..n) by whether the keys at rows[i] equal the first columns of
  // ptrs[i] (NULL equals NULL). Matches are compacted to the front of idx; the
  // rest go to `misses`. Returns the number of matches.
  uint32_t match(const Vector* keys, size_t num_keys, const uint32_t* rows, const char* const* ptrs, uint32_t* idx,
                 uint32_t n, uint32_t* misses, uint32_t& num_misses) const;

 private:
  static uint32_t grown_capacity(uint32_t len);

  std::vector<Type> types_;
  std::vector<uint32_t> offsets_;
  std::vector<uint32_t> string_columns_;
  size_t growable_from_ = SIZE_MAX;
  uint32_t null_bytes_ = 4;
  uint32_t extra_offset_ = 0;
  uint32_t fixed_size_ = 0;
};

// Reads whole rows back into a batch.
class RowDecoder {
 public:
  RowDecoder(const RowLayout& layout, MemoryClient& client, uint32_t capacity);
  static size_t memory(const RowLayout& layout, uint32_t capacity);
  // Valid until the next call; strings point into the rows.
  Batch& load(const char* const* rows, uint32_t n);

 private:
  const RowLayout& layout_;
  std::vector<VectorBuffer> columns_;
  Batch batch_;
};

// Calls f(row) for the live rows of a chunk of `used` bytes.
template <class F>
void for_each_row(char* chunk, size_t used, F&& f);

// A tracked block of rows. The first 16 bytes link it to the next chunk of the
// same spill stream once it is on disk.
struct RowChunk {
  static constexpr size_t kHeader = 16;
  Buffer memory;
  size_t used = kHeader;

  template <class F>
  void for_each(F&& f) const { for_each_row(memory.data(), used, f); }
};

template <class F>
void for_each_row(char* chunk, size_t used, F&& f) {
  char* p = chunk + RowChunk::kHeader;
  char* const end = chunk + used;
  while (p < end) {
    char* const r = p;
    p += row::size(r);
    if (!row::has_flag(r, row::kDead)) f(r);
  }
}

// An append-only list of rows.
class RowStore {
 public:
  static constexpr size_t kMinChunk = 4096;

  RowStore() = default;
  RowStore(MemoryClient& client, size_t chunk_size) : client_(&client), chunk_size_(chunk_size) {}

  // Room for one row, or nullptr when the memory manager refuses.
  char* try_append(uint32_t size) {
    if (!chunks_.empty()) {
      RowChunk& c = chunks_.back();
      if (c.used + size <= c.memory.size()) {
        char* r = c.memory.data() + c.used;
        c.used += size;
        ++rows_;
        return r;
      }
    }
    return append_slow(size);
  }

  size_t rows() const { return rows_; }  // includes dead rows
  size_t bytes() const;
  bool empty() const { return rows_ == 0; }
  std::vector<RowChunk>& chunks() { return chunks_; }
  const std::vector<RowChunk>& chunks() const { return chunks_; }
  void add_chunk(RowChunk chunk, size_t rows);
  void clear();

  template <class F>
  void for_each(F&& f) const {
    for (const auto& c : chunks_) c.for_each(f);
  }

  // Moves the accounting to another client. On refusal some chunks may have
  // moved already; the store stays valid and usable.
  [[nodiscard]] bool try_transfer(MemoryClient& to);

 private:
  char* append_slow(uint32_t size);

  MemoryClient* client_ = nullptr;
  size_t chunk_size_ = 0;
  size_t rows_ = 0;
  std::vector<RowChunk> chunks_;
};

}  // namespace cq
