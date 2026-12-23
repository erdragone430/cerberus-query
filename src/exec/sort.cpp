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

uint64_t SortState::keep() const {
  constexpr uint64_t kAll = std::numeric_limits<uint64_t>::max();
  if (!limit || *limit > kAll - offset) return kAll;
  return *limit == 0 ? 0 : *limit + offset;
}

namespace {

struct SortLocal final : LocalState {
  SortLocal(QueryContext& context, const SortState& state, MemoryClient& client, OperatorStats& stats)
      : client(client), state(state), chunk_size(context.chunk_size), scratch(client, size_t{context.batch_size} * (2 * 8 + 2 * 4)),
        writer(context, client, stats) {
    const size_t n = context.batch_size;
    prefixes = scratch.as<uint64_t>();
    ptrs = reinterpret_cast<char**>(prefixes + n);
    rows = reinterpret_cast<uint32_t*>(ptrs + n);
    sizes = rows + n;
    run.rows = RowStore(client, context.chunk_size);
  }

  SortEntry* entries() const { return run.entries.as<SortEntry>(); }
  auto less() const {
    return [this](const SortEntry& a, const SortEntry& b) { return state.less(a, b); };
  }

  // Makes room for up to `wanted` more entries; returns how many there is room for.
  size_t room_for_entries(size_t wanted) {
    const size_t need = (run.count + wanted) * sizeof(SortEntry);
    if (need > run.entries.size()) {
      for (const size_t bytes : {std::max(need, run.entries.size() * 2), need, RowStore::kMinChunk}) {
        if (bytes <= run.entries.size()) break;
        auto bigger = Buffer::try_allocate(client, bytes);
        if (!bigger) continue;
        if (run.count > 0) std::memcpy(bigger->data(), run.entries.data(), run.count * sizeof(SortEntry));
        run.entries = std::move(*bigger);
        break;
      }
    }
    return std::min(wanted, run.entries.size() / sizeof(SortEntry) - run.count);
  }

  void sort() { std::sort(entries(), entries() + run.count, less()); }

  // Writes the rows in memory to disk, sorted.
  void spill_run(uint64_t keep) {
    sort();
    if (run.count >= keep) cutoff = std::min(cutoff, entries()[run.count - 1].prefix);
    for (size_t i = 0; i < run.count; ++i) writer.add(entries()[i].row);
    spilled.push_back(writer.finish());
    run.rows.clear();
    run.entries = Buffer();
    run.count = 0;
  }

  // Top-N leaves the rows it dropped behind as garbage. Copies the survivors
  // once they are the minority, if there is memory for that.
  void compact() {
    if (run.rows.rows() <= 2 * run.count + 1024) return;
    RowStore fresh(client, chunk_size);
    auto moved = Buffer::try_allocate(client, run.count * sizeof(SortEntry));
    if (!moved) return;
    auto* to = moved->as<SortEntry>();
    for (size_t i = 0; i < run.count; ++i) {
      const SortEntry& e = entries()[i];
      const uint32_t size = row::size(e.row);
      char* r = fresh.try_append(size);
      if (r == nullptr) return;
      std::memcpy(r, e.row, size);
      to[i] = {e.prefix, r};
    }
    std::memcpy(run.entries.data(), to, run.count * sizeof(SortEntry));
    run.rows = std::move(fresh);
  }

  MemoryClient& client;
  const SortState& state;
  const size_t chunk_size;
  Buffer scratch;
  uint64_t* prefixes;
  char** ptrs;
  uint32_t* rows;
  uint32_t* sizes;
  SortRun run;
  OrderedSpillWriter writer;
  std::vector<SpillStream> spilled;
  uint64_t cutoff = std::numeric_limits<uint64_t>::max();  // rows with a larger prefix cannot make the top N
};

struct MergeLocal final : LocalState {
  MergeLocal(QueryContext& context, const SortState& state, MemoryClient& client)
      : client(client), ptrs(client, context.batch_size * sizeof(char*)), decoder(state.layout, client, context.batch_size) {}
  MemoryClient& client;
  Buffer ptrs;
  RowDecoder decoder;
};

// Walks one sorted run, in memory or on disk.
class Cursor {
 public:
  explicit Cursor(const SortRun& run) : at_(run.entries.as<SortEntry>()), end_(at_ + run.count) {
    if (at_ != end_) head = *at_;
  }
  Cursor(const SpillStream& stream, QueryContext& context, Buffer chunk) : chunk_(std::move(chunk)) {
    reader_.emplace(stream, context, true);
    if (reader_->next_bytes() > 0) load();
  }
  bool empty() const { return head.row == nullptr; }

  // Steps to the next row. Calls before_reload() if that overwrites the
  // memory of rows already visited.
  template <class F>
  void advance(F&& before_reload) {
    if (!reader_) {
      head = ++at_ == end_ ? SortEntry{0, nullptr} : *at_;
      return;
    }
    next_ += row::size(next_);
    if (next_ < stop_) {
      head = {row::hash(next_), next_};
    } else if (reader_->next_bytes() > 0) {
      before_reload();
      load();
    } else {
      head = {0, nullptr};
    }
  }

  SortEntry head{0, nullptr};

 private:
  void load() {
    const size_t bytes = reader_->next_bytes();
    reader_->read(chunk_.data());
    next_ = chunk_.data() + RowChunk::kHeader;
    stop_ = chunk_.data() + bytes;
    head = {row::hash(next_), next_};
  }

  const SortEntry* at_ = nullptr;
  const SortEntry* end_ = nullptr;
  std::optional<SpillReader> reader_;
  Buffer chunk_;
  char* next_ = nullptr;
  char* stop_ = nullptr;
};

using Cursors = std::vector<std::unique_ptr<Cursor>>;

// Calls on_row(row) in sorted order until it returns false. Rows stay valid
// until before_reload() was called.
template <class OnRow, class BeforeReload>
void merge(const SortState& state, Cursors& cursors, OnRow on_row, BeforeReload before_reload) {
  std::erase_if(cursors, [](const auto& c) { return c->empty(); });
  const auto later = [&](const auto& a, const auto& b) { return state.less(b->head, a->head); };
  std::make_heap(cursors.begin(), cursors.end(), later);
  while (!cursors.empty()) {
    std::pop_heap(cursors.begin(), cursors.end(), later);
    Cursor& c = *cursors.back();
    if (!on_row(c.head.row)) return;
    c.advance(before_reload);
    if (c.empty()) {
      before_reload();  // its last rows may still be in use
      cursors.pop_back();
    } else {
      std::push_heap(cursors.begin(), cursors.end(), later);
    }
  }
}

}  // namespace

SortSink::SortSink(QueryContext& context, std::shared_ptr<SortState> state)
    : Operator(context, "Sort"), context_(context), state_(std::move(state)), keep_(state_->keep()) {}

std::unique_ptr<LocalState> SortSink::make_local(MemoryClient& client) {
  return std::make_unique<SortLocal>(context_, *state_, client, stats);
}

void SortSink::push(Batch& batch, LocalState& local, Next&) {
  auto& l = static_cast<SortLocal&>(local);
  if (keep_ == 0) return;
  uint32_t n = batch.active;
  for (uint32_t k = 0; k < n; ++k) l.rows[k] = batch.row(k);
  state_->comparator.prefixes(batch.columns.data(), l.rows, n, l.prefixes);

  // Top-N: most rows lose against the worst row kept so far on the prefix.
  const uint64_t worst = l.run.count >= keep_ ? std::min(l.cutoff, l.entries()[0].prefix) : l.cutoff;
  if (worst != std::numeric_limits<uint64_t>::max()) {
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
  for (uint32_t from = 0; from < n;) {
    // Rows [from, end) get memory; the heap needs no more entries once full.
    const uint64_t open = keep_ - l.run.count;
    const size_t entries = l.room_for_entries(std::min<uint64_t>(n - from, open));
    const uint32_t most = entries == open ? n : from + static_cast<uint32_t>(entries);
    uint32_t end = from;
    while (end < most && (l.ptrs[end] = l.run.rows.try_append(l.sizes[end])) != nullptr) ++end;
    state_->layout.scatter(batch.columns.data(), batch.columns.size(), l.rows + from, l.prefixes + from, l.sizes + from,
                           l.ptrs + from, end - from);
    SortEntry* e = l.entries();
    for (; from < end; ++from) {
      const SortEntry entry{l.prefixes[from], l.ptrs[from]};
      if (l.run.count < keep_) {
        e[l.run.count++] = entry;
        if (l.run.count == keep_) std::make_heap(e, e + l.run.count, l.less());
      } else if (state_->less(entry, e[0])) {
        std::pop_heap(e, e + l.run.count, l.less());
        row::set_flag(e[l.run.count - 1].row, row::kDead);
        e[l.run.count - 1] = entry;
        std::push_heap(e, e + l.run.count, l.less());
      } else {
        row::set_flag(entry.row, row::kDead);
      }
    }
    if (from == n) break;
    if (l.run.count == 0) {
      throw Error(ErrorKind::OutOfMemory, "out of memory: one row does not fit in " + format_bytes(context_.memory.limit()));
    }
    l.spill_run(keep_);
  }
  l.compact();
}

void SortSink::flush(LocalState& local) {
  auto& l = static_cast<SortLocal&>(local);
  if (l.run.count > 0) l.sort();
  std::lock_guard lock(mutex_);
  if (!state_->client) state_->client = std::make_unique<MemoryClient>(context_.memory, &stats);
  if (l.run.count > 0) {
    if (l.run.rows.try_transfer(*state_->client) && l.run.entries.try_transfer(*state_->client)) {
      state_->runs.push_back(std::move(l.run));
    } else {
      l.spill_run(keep_);
    }
  }
  state_->spilled.insert(state_->spilled.end(), l.spilled.begin(), l.spilled.end());
}

std::unique_ptr<LocalState> SortSource::make_local(MemoryClient& client) {
  return std::make_unique<MergeLocal>(context_, *state_, client);
}

// Opens the runs, shortest first. If there is no memory for all of them, opens
// as many as possible (`some`) or none, and returns false.
static bool open_runs(SortState& state, QueryContext& context, MemoryClient& client, bool some, Cursors& out) {
  std::sort(state.spilled.begin(), state.spilled.end(), [](const auto& a, const auto& b) { return a.bytes < b.bytes; });
  size_t opened = 0;
  std::vector<Buffer> chunks;
  for (; opened < state.spilled.size(); ++opened) {
    auto chunk = Buffer::try_allocate(client, state.spilled[opened].largest);
    if (!chunk) break;
    chunks.push_back(std::move(*chunk));
  }
  if (opened < state.spilled.size() && !some) return false;
  for (const auto& r : state.runs) out.push_back(std::make_unique<Cursor>(r));
  for (size_t i = 0; i < opened; ++i) out.push_back(std::make_unique<Cursor>(state.spilled[i], context, std::move(chunks[i])));
  return opened == state.spilled.size();
}

void SortSource::drain(size_t, LocalState& local, Next& next) {
  auto& l = static_cast<MergeLocal&>(local);
  Cursors cursors;
  while (!open_runs(*state_, context_, l.client, false, cursors)) {
    // Too many runs: merge some of them into one and try again.
    OrderedSpillWriter writer(context_, l.client, stats);
    open_runs(*state_, context_, l.client, true, cursors);
    const size_t from_disk = cursors.size() - state_->runs.size();
    if (cursors.size() < 2 && state_->runs.empty()) {
      throw Error(ErrorKind::OutOfMemory, "out of memory: merging two sorted runs needs more than " + format_bytes(context_.memory.limit()));
    }
    uint64_t left = state_->keep();
    merge(*state_, cursors, [&](const char* row) {
      writer.add(row);
      return --left > 0;
    }, [] {});
    cursors.clear();
    state_->runs.clear();
    state_->spilled.erase(state_->spilled.begin(), state_->spilled.begin() + static_cast<std::ptrdiff_t>(from_disk));
    state_->spilled.push_back(writer.finish());
  }

  uint64_t skip = state_->offset;
  uint64_t left = state_->limit.value_or(std::numeric_limits<uint64_t>::max());
  if (left == 0) return;
  char** ptrs = l.ptrs.as<char*>();
  uint32_t n = 0;
  const auto emit = [&] {
    if (n > 0) next.push(l.decoder.load(ptrs, n));
    n = 0;
  };
  merge(*state_, cursors, [&](char* row) {
    if (skip > 0) {
      --skip;
      return true;
    }
    ptrs[n++] = row;
    if (n == context_.batch_size) emit();
    return --left > 0;
  }, emit);
  emit();
}

}  // namespace cq
