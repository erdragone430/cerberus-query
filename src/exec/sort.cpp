#include "exec/sort.h"

#include <algorithm>
#include <limits>

namespace cq {
namespace {

// Maps a value to 64 bits so that a < b implies prefix(a) <= prefix(b).
uint64_t prefix_of(string_view v) {
  uint64_t p = 0;
  for (size_t i = 0; i < 8; ++i) p = p << 8 | (i < v.size() ? static_cast<uint8_t>(v[i]) : 0);
  return p;
}
uint64_t prefix_of(int64_t v) { return static_cast<uint64_t>(v) ^ (uint64_t{1} << 63); }
uint64_t prefix_of(int32_t v) { return prefix_of(int64_t{v}); }
uint64_t prefix_of(int8_t v) { return prefix_of(int64_t{v}); }
uint64_t prefix_of(int128 v) {
  return prefix_of(static_cast<int64_t>(std::clamp<int128>(v, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max())));
}
uint64_t prefix_of(double v) {
  if (v != v) return ~uint64_t{0};
  if (v == 0) v = 0;
  uint64_t bits;
  std::memcpy(&bits, &v, 8);
  return bits >> 63 ? ~bits : bits | uint64_t{1} << 63;
}

}  // namespace

RowComparator::RowComparator(const RowLayout& layout, std::vector<SortColumn> keys)
    : layout_(&layout), keys_(std::move(keys)) {
  for (size_t c = 0; c < layout.num_columns(); ++c) {
    if (std::none_of(keys_.begin(), keys_.end(), [&](auto& k) { return k.column == c; })) keys_.push_back({c});
  }
}

int RowComparator::compare(const char* a, const char* b) const {
  for (const SortColumn& k : keys_) {
    const bool null_a = row::is_null(a, k.column), null_b = row::is_null(b, k.column);
    if (null_a || null_b) {
      if (null_a == null_b) continue;
      return null_a == k.nulls_first ? -1 : 1;
    }
    const int d = dispatch(phys(layout_->type(k.column)), [&](auto tag) {
      using T = decltype(tag);
      const T x = layout_->get<T>(a, k.column), y = layout_->get<T>(b, k.column);
      return static_cast<int>(value_less(y, x)) - static_cast<int>(value_less(x, y));
    });
    if (d != 0) return k.descending ? -d : d;
  }
  return 0;
}

void RowComparator::prefixes(const Vector* columns, const uint32_t* rows, uint32_t n, uint64_t* out) const {
  if (keys_.empty()) {
    std::fill_n(out, n, 0);
    return;
  }
  const SortColumn& k = keys_[0];
  const Vector& v = columns[k.column];
  constexpr uint64_t kTop = uint64_t{1} << 63;
  const uint64_t flip = k.descending ? kTop - 1 : 0;
  const uint64_t not_null = k.nulls_first ? kTop : 0;
  dispatch(phys(v.type), [&](auto tag) {
    using T = decltype(tag);
    const T* data = v.as<T>();
    for (uint32_t i = 0; i < n; ++i) {
      // The top bit places NULLs, the rest is the value without its last bit.
      if (v.is_valid(rows[i])) out[i] = ((prefix_of(data[v.constant ? 0 : rows[i]]) >> 1) ^ flip) | not_null;
      else out[i] = kTop - not_null;
    }
  });
}

namespace {

struct SortLocal final : LocalState {
  SortLocal(QueryContext& context, const SortState& state, MemoryClient& client)
      : client(client), scratch(client, size_t{context.batch_size} * (2 * 8 + 2 * 4)) {
    const size_t n = context.batch_size;
    prefixes = scratch.as<uint64_t>();
    ptrs = reinterpret_cast<char**>(prefixes + n);
    rows = reinterpret_cast<uint32_t*>(ptrs + n);
    sizes = rows + n;
    run.rows = RowStore(client, context.chunk_size);
    (void)state;
  }

  SortEntry* entries() const { return run.entries.as<SortEntry>(); }

  bool room_for_entries(size_t extra) {
    const size_t need = (run.count + extra) * sizeof(SortEntry);
    if (need <= run.entries.size()) return true;
    auto bigger = Buffer::try_allocate(client, std::max(need, run.entries.size() * 2));
    if (!bigger) bigger = Buffer::try_allocate(client, need);
    if (!bigger) return false;
    if (run.count > 0) std::memcpy(bigger->data(), run.entries.data(), run.count * sizeof(SortEntry));
    run.entries = std::move(*bigger);
    return true;
  }

  MemoryClient& client;
  Buffer scratch;
  uint64_t* prefixes;
  char** ptrs;
  uint32_t* rows;
  uint32_t* sizes;
  SortRun run;
};

struct MergeLocal final : LocalState {
  MergeLocal(QueryContext& context, const SortState& state, MemoryClient& client)
      : ptrs(client, context.batch_size * sizeof(char*)) {
    for (size_t c = 0; c < state.layout.num_columns(); ++c) columns.emplace_back(client, state.layout.type(c), context.batch_size);
    out.columns.resize(columns.size());
  }
  Buffer ptrs;
  std::vector<VectorBuffer> columns;
  Batch out;
};

}  // namespace

SortSink::SortSink(QueryContext& context, std::shared_ptr<SortState> state)
    : Operator(context, "Sort"), context_(context), state_(std::move(state)), keep_(std::numeric_limits<uint64_t>::max()) {
  if (state_->limit && *state_->limit <= keep_ - state_->offset) keep_ = *state_->limit + state_->offset;
  if (state_->limit && *state_->limit == 0) keep_ = 0;
}

std::unique_ptr<LocalState> SortSink::make_local(MemoryClient& client) {
  return std::make_unique<SortLocal>(context_, *state_, client);
}

void SortSink::push(Batch& batch, LocalState& local, Next&) {
  auto& l = static_cast<SortLocal&>(local);
  if (keep_ == 0) return;
  uint32_t n = batch.active;
  for (uint32_t k = 0; k < n; ++k) l.rows[k] = batch.row(k);
  state_->comparator.prefixes(batch.columns.data(), l.rows, n, l.prefixes);
  auto less = [&](const SortEntry& a, const SortEntry& b) { return state_->less(a, b); };

  if (l.run.count >= keep_) {
    // Top-N: most rows lose against the worst row kept so far on the prefix.
    const uint64_t worst = l.entries()[0].prefix;
    uint32_t kept = 0;
    for (uint32_t k = 0; k < n; ++k) {
      l.rows[kept] = l.rows[k];
      l.prefixes[kept] = l.prefixes[k];
      kept += l.prefixes[k] <= worst;
    }
    n = kept;
    if (n == 0) return;
  }
  state_->layout.sizes(batch.columns.data(), batch.columns.size(), l.rows, n, l.sizes);
  bool ok = l.room_for_entries(std::min<uint64_t>(n, keep_ - l.run.count));
  for (uint32_t k = 0; k < n && ok; ++k) ok = (l.ptrs[k] = l.run.rows.try_append(l.sizes[k])) != nullptr;
  if (!ok) throw Error(ErrorKind::OutOfMemory, "out of memory: sort");
  state_->layout.scatter(batch.columns.data(), batch.columns.size(), l.rows, l.prefixes, l.sizes, l.ptrs, n);

  SortEntry* e = l.entries();
  for (uint32_t k = 0; k < n; ++k) {
    const SortEntry entry{l.prefixes[k], l.ptrs[k]};
    if (l.run.count < keep_) {
      e[l.run.count++] = entry;
      if (l.run.count == keep_) std::make_heap(e, e + l.run.count, less);
    } else if (less(entry, e[0])) {
      std::pop_heap(e, e + l.run.count, less);
      row::set_flag(e[l.run.count - 1].row, row::kDead);
      e[l.run.count - 1] = entry;
      std::push_heap(e, e + l.run.count, less);
    } else {
      row::set_flag(entry.row, row::kDead);
    }
  }
  // Rows pushed out of the heap leave garbage behind. Copy the survivors once
  // they are the minority; if there is no memory for that, carry on without.
  if (l.run.rows.rows() > 2 * l.run.count + 1024) {
    RowStore fresh(l.client, context_.chunk_size);
    std::vector<char*> moved;
    for (size_t i = 0; i < l.run.count; ++i) {
      const uint32_t size = row::size(e[i].row);
      char* r = fresh.try_append(size);
      if (r == nullptr) return;
      std::memcpy(r, e[i].row, size);
      moved.push_back(r);
    }
    for (size_t i = 0; i < l.run.count; ++i) e[i].row = moved[i];
    l.run.rows = std::move(fresh);
  }
}

void SortSink::flush(LocalState& local) {
  auto& l = static_cast<SortLocal&>(local);
  if (l.run.count == 0) return;
  std::sort(l.entries(), l.entries() + l.run.count, [&](const SortEntry& a, const SortEntry& b) { return state_->less(a, b); });
  std::lock_guard lock(mutex_);
  if (!state_->client) state_->client = std::make_unique<MemoryClient>(context_.memory, &stats);
  if (!l.run.rows.try_transfer(*state_->client) || !l.run.entries.try_transfer(*state_->client)) {
    throw Error(ErrorKind::OutOfMemory, "out of memory: sort");
  }
  state_->runs.push_back(std::move(l.run));
}

std::unique_ptr<LocalState> SortSource::make_local(MemoryClient& client) {
  return std::make_unique<MergeLocal>(context_, *state_, client);
}

void SortSource::drain(size_t, LocalState& local, Next& next) {
  auto& l = static_cast<MergeLocal&>(local);
  uint64_t skip = state_->offset;
  uint64_t left = state_->limit.value_or(std::numeric_limits<uint64_t>::max());
  char** ptrs = l.ptrs.as<char*>();
  uint32_t n = 0;
  auto emit = [&] {
    if (n == 0) return;
    for (size_t c = 0; c < l.columns.size(); ++c) {
      l.out.columns[c] = l.columns[c].view(state_->layout.gather(c, ptrs, n, nullptr, l.columns[c]));
    }
    l.out.rows = l.out.active = n;
    n = 0;
    next.push(l.out);
  };

  struct Cursor {
    const SortEntry* at;
    const SortEntry* end;
  };
  std::vector<Cursor> heap;
  for (const auto& r : state_->runs) heap.push_back({r.entries.as<SortEntry>(), r.entries.as<SortEntry>() + r.count});
  auto later = [&](const Cursor& a, const Cursor& b) { return state_->less(*b.at, *a.at); };
  std::make_heap(heap.begin(), heap.end(), later);
  while (!heap.empty() && left > 0) {
    std::pop_heap(heap.begin(), heap.end(), later);
    Cursor& c = heap.back();
    if (skip > 0) {
      --skip;
    } else {
      ptrs[n++] = c.at->row;
      --left;
      if (n == context_.batch_size) emit();
    }
    if (++c.at == c.end) heap.pop_back();
    else std::push_heap(heap.begin(), heap.end(), later);
  }
  emit();
}

}  // namespace cq
