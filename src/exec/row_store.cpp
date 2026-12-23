#include "exec/row_store.h"

#include <algorithm>
#include <bit>

namespace cq {

using row::load;
using row::store;

RowLayout::RowLayout(std::vector<Type> types, size_t growable_from, uint32_t extra)
    : types_(std::move(types)), growable_from_(growable_from) {
  const auto n = static_cast<uint32_t>(types_.size());
  null_bytes_ = (row::kHeader + (n + 7) / 8 + 7) / 8 * 8 - row::kHeader;
  uint32_t at = row::kHeader + null_bytes_;
  for (uint32_t c = 0; c < n; ++c) {
    offsets_.push_back(at);
    const Phys p = phys(types_[c]);
    if (p == Phys::Str) string_columns_.push_back(c);
    at += (p == Phys::I128 || (p == Phys::Str && c >= growable_from_)) ? 16 : 8;
  }
  extra_offset_ = at;
  fixed_size_ = at + extra;
}

uint32_t RowLayout::grown_capacity(uint32_t len) { return std::bit_ceil(std::max(len, 16u)); }

void RowLayout::sizes(const Vector* columns, size_t num_columns, const uint32_t* rows, uint32_t n,
                      uint32_t* out) const {
  std::fill_n(out, n, fixed_size_);
  if (string_columns_.empty()) return;
  for (uint32_t c : string_columns_) {
    if (c >= num_columns) break;
    const Vector& v = columns[c];
    const auto* data = v.as<string_view>();
    for (uint32_t k = 0; k < n; ++k) {
      if (!v.is_valid(rows[k])) continue;
      const size_t len = data[v.constant ? 0 : rows[k]].size();
      if (len > (1u << 30) || out[k] + len > (1u << 30)) {
        throw Error(ErrorKind::Unsupported, "rows larger than 1 GiB are not supported");
      }
      out[k] += static_cast<uint32_t>(len);
    }
  }
  for (uint32_t k = 0; k < n; ++k) out[k] = (out[k] + 7) & ~7u;
}

void RowLayout::scatter(const Vector* columns, size_t num_columns, const uint32_t* rows, const uint64_t* hashes,
                        const uint32_t* sizes, char* const* ptrs, uint32_t n) const {
  for (uint32_t k = 0; k < n; ++k) {
    std::memset(ptrs[k], 0, fixed_size_);
    store(ptrs[k], hashes[k]);
    store(ptrs[k] + 8, sizes[k]);
  }
  for (size_t c = 0; c < num_columns; ++c) {
    const Vector& v = columns[c];
    if (v.valid != nullptr) {
      for (uint32_t k = 0; k < n; ++k) {
        if (!v.is_valid(rows[k])) row::set_null(ptrs[k], c);
      }
    }
    if (phys(v.type) == Phys::Str) continue;
    const uint32_t at = offsets_[c];
    dispatch(phys(v.type), [&](auto tag) {
      using T = decltype(tag);
      if constexpr (!std::is_same_v<T, string_view>) {
        const T* data = v.as<T>();
        const uint32_t mask = v.constant ? 0 : ~0u;
        for (uint32_t k = 0; k < n; ++k) store(ptrs[k] + at, data[rows[k] & mask]);
      }
    });
  }
  if (string_columns_.empty()) return;
  for (uint32_t k = 0; k < n; ++k) {
    uint32_t at = fixed_size_;
    for (uint32_t c : string_columns_) {
      if (c >= num_columns) break;
      const Vector& v = columns[c];
      if (!v.is_valid(rows[k])) continue;
      const string_view s = v.as<string_view>()[v.constant ? 0 : rows[k]];
      store(ptrs[k] + offsets_[c], at);
      store(ptrs[k] + offsets_[c] + 4, static_cast<uint32_t>(s.size()));
      if (!s.empty()) std::memcpy(ptrs[k] + at, s.data(), s.size());
      at += static_cast<uint32_t>(s.size());
    }
  }
}

bool RowLayout::gather(size_t col, const char* const* ptrs, uint32_t n, const uint32_t* pos,
                       const VectorBuffer& out) const {
  uint64_t* valid = out.valid();
  bool any_null = false;
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t at = pos ? pos[k] : k;
    if (row::is_null(ptrs[k], col)) {
      clear_bit(valid, at);
      any_null = true;
    } else {
      set_bit(valid, at);
    }
  }
  dispatch(phys(types_[col]), [&](auto tag) {
    using T = decltype(tag);
    T* data = out.as<T>();
    if (pos) {
      for (uint32_t k = 0; k < n; ++k) data[pos[k]] = get<T>(ptrs[k], col);
    } else {
      for (uint32_t k = 0; k < n; ++k) data[k] = get<T>(ptrs[k], col);
    }
  });
  return any_null;
}

uint32_t RowLayout::grown_size(const char* r, size_t col, uint32_t len) const {
  uint64_t size = fixed_size_;
  for (uint32_t c : string_columns_) {
    if (c == col) size += grown_capacity(len);
    else if (c >= growable_from_) size += string_capacity(r, c);
    else size += string_at(r, c).size();
  }
  if (size > (1u << 30)) throw Error(ErrorKind::Unsupported, "rows larger than 1 GiB are not supported");
  return static_cast<uint32_t>(size + 7) & ~7u;
}

void RowLayout::copy_grown(const char* r, size_t col, uint32_t len, char* dst) const {
  std::memcpy(dst, r, fixed_size_);
  store(dst + 8, grown_size(r, col, len));
  uint32_t at = fixed_size_;
  for (uint32_t c : string_columns_) {
    const string_view s = string_at(r, c);
    const uint32_t room = c == col ? grown_capacity(len)
                          : c >= growable_from_ ? string_capacity(r, c)
                                                : static_cast<uint32_t>(s.size());
    if (!s.empty()) std::memcpy(dst + at, s.data(), s.size());
    store(dst + offsets_[c], at);
    if (c >= growable_from_) store(dst + offsets_[c] + 8, room);
    at += room;
  }
}

uint32_t RowLayout::match(const Vector* keys, size_t num_keys, const uint32_t* rows, const char* const* ptrs,
                          uint32_t* idx, uint32_t n, uint32_t* misses, uint32_t& num_misses) const {
  num_misses = 0;
  for (size_t c = 0; c < num_keys; ++c) {
    const Vector& key = keys[c];
    dispatch(phys(key.type), [&](auto tag) {
      using T = decltype(tag);
      const T* data = key.as<T>();
      const uint32_t mask = key.constant ? 0 : ~0u;
      uint32_t kept = 0;
      for (uint32_t k = 0; k < n; ++k) {
        const uint32_t i = idx[k];
        const uint32_t at = rows[i];
        const bool null = !key.is_valid(at);
        const bool equal = null == row::is_null(ptrs[i], c) && (null || values_equal(data[at & mask], get<T>(ptrs[i], c)));
        misses[num_misses] = i;
        num_misses += !equal;
        idx[kept] = i;
        kept += equal;
      }
      n = kept;
    });
  }
  return n;
}

RowDecoder::RowDecoder(const RowLayout& layout, MemoryClient& client, uint32_t capacity) : layout_(layout) {
  for (size_t c = 0; c < layout.num_columns(); ++c) columns_.emplace_back(client, layout.type(c), capacity);
  batch_.columns.resize(columns_.size());
}

size_t RowDecoder::memory(const RowLayout& layout, uint32_t capacity) {
  size_t bytes = 0;
  for (size_t c = 0; c < layout.num_columns(); ++c) bytes += VectorBuffer::memory(layout.type(c), capacity);
  return bytes;
}

Batch& RowDecoder::load(const char* const* rows, uint32_t n) {
  for (size_t c = 0; c < columns_.size(); ++c) {
    batch_.columns[c] = columns_[c].view(layout_.gather(c, rows, n, nullptr, columns_[c]));
  }
  batch_.sel = nullptr;
  batch_.rows = batch_.active = n;
  return batch_;
}

size_t RowStore::bytes() const {
  size_t b = 0;
  for (const auto& c : chunks_) b += c.memory.size();
  return b;
}

void RowStore::add_chunk(RowChunk chunk, size_t rows) {
  rows_ += rows;
  chunks_.push_back(std::move(chunk));
}

void RowStore::clear() {
  std::vector<RowChunk>().swap(chunks_);
  rows_ = 0;
}

char* RowStore::append_slow(uint32_t size) {
  // Chunks double from 4 KiB so that small tables stay small.
  size_t want = chunks_.empty() ? kMinChunk : std::min(chunks_.back().memory.size() * 2, chunk_size_);
  const size_t need = size + RowChunk::kHeader;
  auto memory = Buffer::try_allocate(*client_, std::max(want, need));
  if (!memory && need < kMinChunk && want > kMinChunk) memory = Buffer::try_allocate(*client_, kMinChunk);
  if (!memory) return nullptr;
  chunks_.push_back({std::move(*memory), RowChunk::kHeader + size});
  ++rows_;
  return chunks_.back().memory.data() + RowChunk::kHeader;
}

bool RowStore::try_transfer(MemoryClient& to) {
  for (auto& c : chunks_) {
    if (!c.memory.try_transfer(to)) return false;
  }
  client_ = &to;
  return true;
}

}  // namespace cq
