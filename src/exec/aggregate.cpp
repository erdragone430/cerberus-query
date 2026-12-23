#include "exec/aggregate.h"

#include <algorithm>
#include <cmath>

#include "common/hash.h"

namespace cq {

using row::load;
using row::store;

namespace {

constexpr size_t kMinSlots = 64;
constexpr uint64_t kPointerMask = (uint64_t{1} << 48) - 1;

uint64_t tag_of(uint64_t hash) { return hash >> 32 << 48; }
char* pointer_of(uint64_t slot) { return reinterpret_cast<char*>(slot & kPointerMask); }
uint64_t make_slot(const char* p, uint64_t hash) { return reinterpret_cast<uint64_t>(p) | tag_of(hash); }

// A group that outgrew its row left a forwarding pointer in the old copy.
char* follow(char* r) {
  while (row::has_flag(r, row::kDead)) r = load<char*>(r);
  return r;
}

[[noreturn]] void sum_overflow() { throw Error(ErrorKind::Execution, "numeric overflow in SUM"); }

template <class S>
void accumulate(char* at, S v) {
  S sum = load<S>(at);
  if constexpr (std::is_same_v<S, int128>) {
    if (__builtin_add_overflow(sum, v, &sum)) sum_overflow();
  } else {
    sum += v;
  }
  store(at, sum);
}

template <class T, bool Max>
bool better(const T& candidate, const T& current) {
  return Max ? value_less(current, candidate) : value_less(candidate, current);
}

double decimal_divisor(Type t) { return t.id == TypeId::Decimal ? std::pow(10.0, t.scale) : 1.0; }

}  // namespace

Type AggSpec::result() const {
  switch (fn) {
    case AggFn::CountStar:
    case AggFn::Count: return {TypeId::Int64};
    case AggFn::Avg: return {TypeId::Double};
    case AggFn::Sum:
      if (arg.id == TypeId::Double) return arg;
      return Type::decimal(38, arg.id == TypeId::Decimal ? arg.scale : 0);
    case AggFn::Min:
    case AggFn::Max: return arg;
  }
  return arg;
}

const char* to_string(AggFn fn) {
  static const char* names[] = {"count(*)", "count", "sum", "avg", "min", "max"};
  return names[static_cast<int>(fn)];
}

void check_aggregate(AggFn fn, Type arg) {
  if ((fn == AggFn::Sum || fn == AggFn::Avg) && !arg.is_numeric()) {
    throw Error(ErrorKind::InvalidSql, std::string(to_string(fn)) + " needs a number, got " + arg.to_string());
  }
}

GroupLayout::GroupLayout(std::vector<Type> keys, std::vector<AggSpec> aggregates)
    : num_keys_(keys.size()), aggregates_(std::move(aggregates)) {
  std::vector<Type> columns = std::move(keys);
  for (const AggSpec& a : aggregates_) {
    state_.push_back(columns.size());
    switch (a.fn) {
      case AggFn::Avg:
        columns.push_back(a.arg.id == TypeId::Double ? a.arg : Type::decimal(38, 0));
        columns.push_back({TypeId::Int64});
        break;
      default: columns.push_back(a.result());
    }
    if ((a.fn == AggFn::Min || a.fn == AggFn::Max) && a.arg.id == TypeId::Varchar) has_string_state_ = true;
  }
  rows_ = RowLayout(std::move(columns), num_keys_);
}

void GroupLayout::init_states(char* const* groups, uint32_t n) const {
  // scatter() zeroed the states. SUM, MIN and MAX are NULL until they see a value.
  for (size_t a = 0; a < aggregates_.size(); ++a) {
    const AggFn fn = aggregates_[a].fn;
    if (fn != AggFn::Sum && fn != AggFn::Min && fn != AggFn::Max) continue;
    for (uint32_t k = 0; k < n; ++k) row::set_null(groups[k], state_[a]);
  }
}

void GroupLayout::update(size_t agg, const Vector* arg, const uint32_t* rows, char* const* groups, uint32_t n) const {
  const AggSpec& spec = aggregates_[agg];
  const size_t col = state_[agg];
  const uint32_t at = rows_.offset(col);
  if (spec.fn == AggFn::CountStar) {
    for (uint32_t k = 0; k < n; ++k) accumulate<int64_t>(groups[k] + at, 1);
    return;
  }
  // Calls f(k, row) for the rows whose argument is not NULL.
  auto each = [&](auto f) {
    if (arg->valid == nullptr) {
      for (uint32_t k = 0; k < n; ++k) f(k, arg->constant ? 0 : rows[k]);
    } else {
      for (uint32_t k = 0; k < n; ++k) {
        if (arg->is_valid(rows[k])) f(k, arg->constant ? 0 : rows[k]);
      }
    }
  };
  if (spec.fn == AggFn::Count) {
    each([&](uint32_t k, uint32_t) { accumulate<int64_t>(groups[k] + at, 1); });
    return;
  }
  dispatch(phys(arg->type), [&](auto tag) {
    using T = decltype(tag);
    const T* data = arg->as<T>();
    if (spec.fn == AggFn::Sum || spec.fn == AggFn::Avg) {
      if constexpr (!std::is_same_v<T, string_view>) {
        using S = std::conditional_t<std::is_same_v<T, double>, double, int128>;
        if (spec.fn == AggFn::Sum) {
          each([&](uint32_t k, uint32_t i) {
            accumulate<S>(groups[k] + at, data[i]);
            row::clear_null(groups[k], col);
          });
        } else {
          const uint32_t count = rows_.offset(col + 1);
          each([&](uint32_t k, uint32_t i) {
            accumulate<S>(groups[k] + at, data[i]);
            accumulate<int64_t>(groups[k] + count, 1);
          });
        }
      }
      return;
    }
    auto extreme = [&](auto is_max) {
      each([&](uint32_t k, uint32_t i) {
        char* g = groups[k];
        if (!row::is_null(g, col) && !better<T, is_max.value>(data[i], rows_.get<T>(g, col))) return;
        row::clear_null(g, col);
        if constexpr (std::is_same_v<T, string_view>) {
          // GroupTable made room before calling.
          store(g + at + 4, static_cast<uint32_t>(data[i].size()));
          if (!data[i].empty()) std::memcpy(g + load<uint32_t>(g + at), data[i].data(), data[i].size());
        } else {
          store(g + at, data[i]);
        }
      });
    };
    if (spec.fn == AggFn::Max) extreme(std::true_type{});
    else extreme(std::false_type{});
  });
}

void GroupLayout::combine(size_t agg, const char* const* from, char* const* to, uint32_t n) const {
  const AggSpec& spec = aggregates_[agg];
  const size_t col = state_[agg];
  const uint32_t at = rows_.offset(col);
  switch (spec.fn) {
    case AggFn::CountStar:
    case AggFn::Count:
      for (uint32_t k = 0; k < n; ++k) accumulate(to[k] + at, load<int64_t>(from[k] + at));
      return;
    case AggFn::Avg:
    case AggFn::Sum: {
      auto add = [&](auto tag) {
        using S = decltype(tag);
        for (uint32_t k = 0; k < n; ++k) {
          if (row::is_null(from[k], col)) continue;
          accumulate(to[k] + at, load<S>(from[k] + at));
          row::clear_null(to[k], col);
        }
      };
      if (spec.arg.id == TypeId::Double) add(double{});
      else add(int128{});
      if (spec.fn == AggFn::Avg) {
        const uint32_t count = rows_.offset(col + 1);
        for (uint32_t k = 0; k < n; ++k) accumulate(to[k] + count, load<int64_t>(from[k] + count));
      }
      return;
    }
    case AggFn::Min:
    case AggFn::Max:
      dispatch(phys(spec.arg), [&](auto tag) {
        using T = decltype(tag);
        for (uint32_t k = 0; k < n; ++k) {
          if (row::is_null(from[k], col)) continue;
          const T v = rows_.get<T>(from[k], col);
          if (!row::is_null(to[k], col)) {
            const T current = rows_.get<T>(to[k], col);
            if (!(spec.fn == AggFn::Max ? better<T, true>(v, current) : better<T, false>(v, current))) continue;
          }
          row::clear_null(to[k], col);
          if constexpr (std::is_same_v<T, string_view>) {
            store(to[k] + at + 4, static_cast<uint32_t>(v.size()));
            if (!v.empty()) std::memcpy(to[k] + load<uint32_t>(to[k] + at), v.data(), v.size());
          } else {
            store(to[k] + at, v);
          }
        }
      });
  }
}

bool GroupLayout::finalize(size_t agg, const char* const* groups, uint32_t n, const VectorBuffer& out) const {
  const AggSpec& spec = aggregates_[agg];
  const size_t col = state_[agg];
  if (spec.fn != AggFn::Avg) return rows_.gather(col, groups, n, nullptr, out);
  const uint32_t at = rows_.offset(col);
  const uint32_t count_at = rows_.offset(col + 1);
  const double divisor = decimal_divisor(spec.arg);
  bool any_null = false;
  for (uint32_t k = 0; k < n; ++k) {
    const auto count = load<int64_t>(groups[k] + count_at);
    if (count == 0) {
      clear_bit(out.valid(), k);
      any_null = true;
      continue;
    }
    set_bit(out.valid(), k);
    const double sum = spec.arg.id == TypeId::Double ? load<double>(groups[k] + at)
                                                     : static_cast<double>(load<int128>(groups[k] + at));
    out.as<double>()[k] = sum / (static_cast<double>(count) * divisor);
  }
  return any_null;
}

void GroupPartition::clear() {
  rows.clear();
  slots = Buffer();
  groups = 0;
}

GroupTable::GroupTable(const GroupLayout& layout, QueryContext& context, MemoryClient& client, OperatorStats& stats)
    : layout_(layout), context_(context), client_(client), stats_(stats) {
  for (auto& p : partitions_) p.rows = RowStore(client, context.chunk_size);
  const size_t n = context.batch_size;
  scratch_ = Buffer(client, n * (4 * 8 + 8 * 4));
  hashes_ = scratch_.as<uint64_t>();
  groups_ = reinterpret_cast<char**>(hashes_ + n);
  packed_ = groups_ + n;
  merge_from_ = const_cast<const char**>(packed_ + n);
  rows_ = reinterpret_cast<uint32_t*>(packed_ + 2 * n);
  sizes_ = rows_ + n;
  todo_ = sizes_ + n;
  index_ = todo_ + n;
  misses_ = index_ + n;
  packed_rows_ = misses_ + n;
  round_ = packed_rows_ + n;
  keys_.resize(layout.num_keys());
}

bool GroupTable::grow(GroupPartition& p) {
  const size_t old_count = p.slots.size() / 8;
  const size_t count = std::max(kMinSlots, old_count * 2);
  auto fresh = Buffer::try_allocate(client_, count * 8);
  if (!fresh) return false;
  auto* slots = fresh->as<uint64_t>();
  std::memset(slots, 0, count * 8);
  const uint64_t* old = p.slots.as<uint64_t>();
  for (size_t s = 0; s < old_count; ++s) {
    if (old[s] == 0) continue;
    size_t at = row::hash(pointer_of(old[s])) & (count - 1);
    while (slots[at] != 0) at = (at + 1) & (count - 1);
    slots[at] = old[s];
  }
  p.slots = std::move(*fresh);
  return true;
}

// Allocates the group of row index i and enters it at the first free slot.
// The caller fills in the row. nullptr: out of memory, nothing changed.
char* GroupTable::insert(uint32_t i) {
  const uint64_t hash = hashes_[i];
  GroupPartition& p = partitions_[partition_of(hash, depth_)];
  if ((p.groups + 1) * 3 > p.slots.size() / 8 * 2 && !grow(p)) return nullptr;
  char* r = p.rows.try_append(sizes_[i]);
  if (r == nullptr) return nullptr;
  store(r, hash);  // grow() may read it before the caller fills in the row
  ++p.groups;
  auto* slots = p.slots.as<uint64_t>();
  const size_t mask = p.slots.size() / 8 - 1;
  size_t at = hash & mask;
  while (slots[at] != 0) at = (at + 1) & mask;
  slots[at] = make_slot(r, hash);
  return r;
}

// Finds or creates the group of every row index in todo_. Row indexes that
// could not get one (no memory) stay in todo_, with groups_[i] == nullptr.
void GroupTable::resolve() {
  uint32_t num_new = 0;
  uint32_t num_candidates = 0;
  uint32_t num_blocked = 0;
  // First pass: the first slot with the right tag is almost always the group.
  for (uint32_t k = 0; k < num_todo_; ++k) {
    const uint32_t i = todo_[k];
    const uint64_t hash = hashes_[i];
    GroupPartition& p = partitions_[partition_of(hash, depth_)];
    groups_[i] = nullptr;
    if (p.slots) {
      const auto* slots = p.slots.as<uint64_t>();
      const size_t mask = p.slots.size() / 8 - 1;
      size_t at = hash & mask;
      while (slots[at] != 0 && (slots[at] ^ tag_of(hash)) >> 48 != 0) at = (at + 1) & mask;
      if (slots[at] != 0) {
        groups_[i] = pointer_of(slots[at]);
        index_[num_candidates++] = i;
        continue;
      }
    }
    if (char* r = insert(i)) {
      groups_[i] = r;
      packed_[num_new] = r;
      packed_rows_[num_new++] = i;
    } else {
      todo_[num_blocked++] = i;
    }
  }
  // Write the new rows before anything is compared with them.
  auto write_new = [&](const uint32_t* idx, char* const* ptrs, uint32_t n) {
    constexpr uint32_t kStep = 256;
    uint32_t rows[kStep], sizes[kStep];
    uint64_t hashes[kStep];
    for (uint32_t from = 0; from < n; from += kStep) {
      const uint32_t m = std::min(n - from, kStep);
      for (uint32_t k = 0; k < m; ++k) {
        rows[k] = rows_[idx[from + k]];
        sizes[k] = sizes_[idx[from + k]];
        hashes[k] = hashes_[idx[from + k]];
      }
      layout_.rows().scatter(keys_.data(), keys_.size(), rows, hashes, sizes, ptrs + from, m);
      layout_.init_states(ptrs + from, m);
    }
  };
  write_new(packed_rows_, packed_, num_new);

  uint32_t num_misses = 0;
  layout_.rows().match(keys_.data(), keys_.size(), rows_, groups_, index_, num_candidates, misses_, num_misses);
  // Two keys share a tag and a probe sequence: walk the rest one at a time.
  for (uint32_t m = 0; m < num_misses; ++m) {
    const uint32_t i = misses_[m];
    const uint64_t hash = hashes_[i];
    GroupPartition& p = partitions_[partition_of(hash, depth_)];
    const auto* slots = p.slots.as<uint64_t>();
    const size_t mask = p.slots.size() / 8 - 1;
    size_t at = hash & mask;
    for (; slots[at] != 0; at = (at + 1) & mask) {
      if ((slots[at] ^ tag_of(hash)) >> 48 != 0) continue;
      groups_[i] = pointer_of(slots[at]);
      uint32_t one = i, miss, misses;
      if (layout_.rows().match(keys_.data(), keys_.size(), rows_, groups_, &one, 1, &miss, misses) == 1) break;
    }
    if (slots[at] != 0) continue;
    groups_[i] = insert(i);
    if (groups_[i] != nullptr) write_new(&i, &groups_[i], 1);
    else todo_[num_blocked++] = i;
  }
  num_todo_ = num_blocked;
}

// Makes sure the string state `agg` of resolved row k can hold the candidate.
template <class Candidate>
bool GroupTable::make_room(size_t agg, uint32_t k, Candidate& candidate) {
  const uint32_t i = index_[k];
  const RowLayout& rows = layout_.rows();
  const size_t col = layout_.state_column(agg);
  char* const g = groups_[i] = follow(groups_[i]);
  const auto text = candidate(agg, i);
  if (!text) return true;
  const auto len = static_cast<uint32_t>(text->size());
  if (len <= rows.string_capacity(g, col) && rows.string_capacity(g, col) != 0) return true;
  if (!row::is_null(g, col)) {
    const string_view current = rows.string_at(g, col);
    if (layout_.aggregates()[agg].fn == AggFn::Max ? !(current < *text) : !(*text < current)) return true;
  }
  GroupPartition& p = partitions_[partition_of(hashes_[i], depth_)];
  char* bigger = p.rows.try_append(rows.grown_size(g, col, len));
  if (bigger == nullptr) return false;
  rows.copy_grown(g, col, len, bigger);
  auto* slots = p.slots.as<uint64_t>();
  const size_t mask = p.slots.size() / 8 - 1;
  size_t at = hashes_[i] & mask;
  while (pointer_of(slots[at]) != g) at = (at + 1) & mask;
  slots[at] = make_slot(bigger, hashes_[i]);
  row::set_flag(g, row::kDead);
  store(g, bigger);
  groups_[i] = bigger;
  return true;
}

// candidate(agg, i): the string that row index i offers to a string MIN/MAX.
// apply(resolved): updates the groups of the resolved rows.
template <class Candidate, class Apply>
void GroupTable::process(uint32_t n, Candidate candidate, Apply apply) {
  num_todo_ = n;
  for (uint32_t i = 0; i < n; ++i) todo_[i] = i;
  int stuck = 0;  // rounds in a row that got nowhere
  while (num_todo_ > 0) {
    // Rows can take the memory they all need from each other: a new group, then
    // room for its strings. One row alone cannot be blocked that way.
    const uint32_t in_round = stuck >= 2 ? 1 : num_todo_;
    const uint32_t postponed = num_todo_ - in_round;
    num_todo_ = in_round;
    std::copy_n(todo_, in_round, round_);  // resolve() rewrites todo_
    resolve();
    uint32_t num = 0;
    for (uint32_t k = 0; k < in_round; ++k) {
      if (groups_[round_[k]] != nullptr) index_[num++] = round_[k];
    }
    if (layout_.has_string_state()) {
      for (size_t a = 0; a < layout_.aggregates().size(); ++a) {
        const AggSpec& spec = layout_.aggregates()[a];
        if ((spec.fn != AggFn::Min && spec.fn != AggFn::Max) || spec.arg.id != TypeId::Varchar) continue;
        uint32_t kept = 0;
        for (uint32_t k = 0; k < num; ++k) {
          if (make_room(a, k, candidate)) index_[kept++] = index_[k];
          else todo_[num_todo_++] = index_[k];
        }
        num = kept;
      }
      for (uint32_t k = 0; k < num; ++k) groups_[index_[k]] = follow(groups_[index_[k]]);
    }
    for (uint32_t k = 0; k < num; ++k) {
      packed_[k] = groups_[index_[k]];
      packed_rows_[k] = rows_[index_[k]];
    }
    apply(Resolved{index_, packed_rows_, packed_, num});
    std::copy_n(todo_ + in_round, postponed, todo_ + num_todo_);
    const bool refused = num_todo_ > 0;
    num_todo_ += postponed;
    if (!refused) {
      stuck = 0;
      continue;
    }
    if (context_.reclaim_idle(stats_)) continue;
    stuck = num > 0 ? 0 : stuck + 1;
    if (stuck > 2 || !evict(stuck == 2)) {
      throw Error(ErrorKind::OutOfMemory, "out of memory: one group does not fit in " + format_bytes(context_.memory.limit()));
    }
  }
}

void GroupTable::spill_partition(GroupPartition& p) {
  spill(p.rows, p.spilled, context_, stats_);
  p.clear();
}

// Writes the largest partition to disk, or all of them.
bool GroupTable::evict(bool all) {
  const auto largest = std::max_element(partitions_.begin(), partitions_.end(),
                                        [](const auto& a, const auto& b) { return a.bytes() < b.bytes(); });
  if (largest->bytes() == 0) return false;
  if (!all) {
    spill_partition(*largest);
  } else {
    for (auto& p : partitions_) spill_partition(p);
  }
  return true;
}

void GroupTable::add(const Batch& batch, const std::vector<int>& key_columns) {
  const uint32_t n = batch.active;
  for (uint32_t k = 0; k < n; ++k) rows_[k] = batch.row(k);
  for (size_t c = 0; c < keys_.size(); ++c) keys_[c] = batch.columns[static_cast<size_t>(key_columns[c])];
  hash_rows(keys_.data(), keys_.size(), batch.sel, n, hashes_);
  layout_.rows().sizes(keys_.data(), keys_.size(), rows_, n, sizes_);
  const auto& aggregates = layout_.aggregates();
  auto argument = [&](size_t a) {
    return aggregates[a].column < 0 ? nullptr : &batch.columns[static_cast<size_t>(aggregates[a].column)];
  };
  process(
      n,
      [&](size_t a, uint32_t i) -> std::optional<string_view> {
        const Vector& v = *argument(a);
        if (!v.is_valid(rows_[i])) return std::nullopt;
        return v.as<string_view>()[v.constant ? 0 : rows_[i]];
      },
      [&](const Resolved& r) {
        for (size_t a = 0; a < aggregates.size(); ++a) layout_.update(a, argument(a), r.rows, r.groups, r.n);
      });
}

void GroupTable::prepare_merge() {
  for (size_t c = 0; c < keys_.size(); ++c) key_buffers_.emplace_back(client_, layout_.rows().type(c), context_.batch_size);
}

void GroupTable::merge(const char* const* from, uint32_t n) {
  for (size_t c = 0; c < keys_.size(); ++c) {
    keys_[c] = key_buffers_[c].view(layout_.rows().gather(c, from, n, nullptr, key_buffers_[c]));
  }
  for (uint32_t i = 0; i < n; ++i) {
    rows_[i] = i;
    hashes_[i] = row::hash(from[i]);
  }
  layout_.rows().sizes(keys_.data(), keys_.size(), rows_, n, sizes_);
  process(
      n,
      [&](size_t a, uint32_t i) -> std::optional<string_view> {
        const size_t col = layout_.state_column(a);
        if (row::is_null(from[i], col)) return std::nullopt;
        return layout_.rows().string_at(from[i], col);
      },
      [&](const Resolved& r) {
        for (uint32_t k = 0; k < r.n; ++k) merge_from_[k] = from[r.index[k]];
        for (size_t a = 0; a < layout_.aggregates().size(); ++a) {
          layout_.combine(a, merge_from_, r.groups, r.n);
        }
      });
}

GroupEmitter::GroupEmitter(const GroupLayout& layout, MemoryClient& client, uint32_t capacity)
    : layout_(layout), capacity_(capacity), ptrs_(client, capacity * sizeof(char*)) {
  for (size_t c = 0; c < layout.num_keys(); ++c) out_.emplace_back(client, layout.rows().type(c), capacity);
  for (const auto& a : layout.aggregates()) out_.emplace_back(client, a.result(), capacity);
  batch_.columns.resize(out_.size());
}

void GroupEmitter::emit(RowStore& rows, Next& next) {
  uint32_t n = 0;
  rows.for_each([&](char* r) {
    ptrs_.as<char*>()[n++] = r;
    if (n == capacity_) {
      emit_batch(n, next);
      n = 0;
    }
  });
  if (n > 0) emit_batch(n, next);
  rows.clear();
}

void GroupEmitter::emit_empty_group(Next& next) {
  std::vector<char> group(layout_.rows().fixed_size());
  char* r = group.data();
  const uint32_t row = 0, size = layout_.rows().fixed_size();
  const uint64_t hash = 0;
  layout_.rows().scatter(nullptr, 0, &row, &hash, &size, &r, 1);
  layout_.init_states(&r, 1);
  ptrs_.as<char*>()[0] = r;
  emit_batch(1, next);
}

void GroupEmitter::emit_batch(uint32_t n, Next& next) {
  char* const* ptrs = ptrs_.as<char*>();
  for (size_t c = 0; c < out_.size(); ++c) {
    const bool nulls = c < layout_.num_keys() ? layout_.rows().gather(c, ptrs, n, nullptr, out_[c])
                                              : layout_.finalize(c - layout_.num_keys(), ptrs, n, out_[c]);
    batch_.columns[c] = out_[c].view(nulls);
  }
  batch_.rows = batch_.active = n;
  batch_.sel = nullptr;
  next.push(batch_);
}

namespace {
struct SinkLocal final : LocalState {
  SinkLocal(const GroupLayout& layout, QueryContext& context, MemoryClient& client, OperatorStats& stats)
      : table(layout, context, client, stats) {}
  GroupTable table;
};
struct SourceLocal final : LocalState {
  SourceLocal(const GroupLayout& layout, QueryContext& context, MemoryClient& client, OperatorStats& stats)
      : client(client), emitter(layout, client, context.batch_size), table(layout, context, client, stats),
        rows(client, context.batch_size * sizeof(char*)) {
    table.prepare_merge();
  }

  // Adds the partial states of a chunk to the table.
  void merge(char* chunk, size_t used, uint32_t batch_size) {
    char** p = rows.as<char*>();
    uint32_t n = 0;
    for_each_row(chunk, used, [&](char* r) {
      p[n++] = r;
      if (n == batch_size) {
        table.merge(p, n);
        n = 0;
      }
    });
    if (n > 0) table.merge(p, n);
  }

  MemoryClient& client;
  GroupEmitter emitter;
  GroupTable table;
  Buffer rows;
};
}  // namespace

std::unique_ptr<LocalState> AggregateSink::make_local(MemoryClient& client) {
  return std::make_unique<SinkLocal>(state_->layout, context_, client, stats);
}

void AggregateSink::push(Batch& batch, LocalState& local, Next&) {
  static_cast<SinkLocal&>(local).table.add(batch, state_->key_columns);
}

void AggregateSink::flush(LocalState& local) {
  auto& table = static_cast<SinkLocal&>(local).table;
  for (size_t p = 0; p < kPartitions; ++p) {
    GroupPartition& part = table.partitions()[p];
    part.slots = Buffer();
    // What cannot stay in memory until the groups are read goes to disk.
    if (!part.rows.try_transfer(*state_->client)) table.spill_partition(part);
    std::lock_guard lock(mutex_);
    if (!part.rows.empty()) state_->partitions[p].push_back(std::move(part.rows));
    if (!part.spilled.empty()) state_->spilled[p].push_back(part.spilled);
  }
}

std::unique_ptr<LocalState> AggregateSource::make_local(MemoryClient& client) {
  return std::make_unique<SourceLocal>(state_->layout, context_, client, stats);
}

size_t AggregateSource::prepare_drain() {
  // Partitions in memory first: emitting them makes room for merging the others.
  for (const bool on_disk : {false, true}) {
    for (size_t p = 0; p < kPartitions; ++p) {
      if (state_->spilled[p].empty() != on_disk) order_.push_back(p);
    }
  }
  no_input_ = true;
  for (size_t p = 0; p < kPartitions; ++p) no_input_ &= state_->partitions[p].empty() && state_->spilled[p].empty();
  return kPartitions;
}

void AggregateSource::drain(size_t task, LocalState& local, Next& next) {
  auto& l = static_cast<SourceLocal&>(local);
  auto& stores = state_->partitions[order_[task]];
  auto& streams = state_->spilled[order_[task]];
  // Without GROUP BY there is always exactly one row, even for no input.
  if (no_input_) {
    if (task == 0 && state_->layout.num_keys() == 0) l.emitter.emit_empty_group(next);
    return;
  }
  if (streams.empty() && stores.size() == 1) {
    l.emitter.emit(stores[0], next);
    return;
  }
  // The same group can be in several places: aggregate the partial states. What
  // does not fit is partitioned again by the next bits of the hash.
  struct Work {
    std::vector<SpillStream> streams;
    int depth;
  };
  std::vector<Work> work;
  work.push_back({std::move(streams), 1});
  l.table.set_depth(1);
  for (RowStore& store : stores) {
    for (RowChunk& c : store.chunks()) {
      l.merge(c.memory.data(), c.used, context_.batch_size);
      c.memory = Buffer();
      c.used = RowChunk::kHeader;
    }
    store.clear();
  }
  while (!work.empty()) {
    const Work w = std::move(work.back());
    work.pop_back();
    l.table.set_depth(w.depth);
    size_t largest = 0;
    for (const auto& s : w.streams) largest = std::max<size_t>(largest, s.largest);
    if (largest > 0) {
      Buffer input(l.client, largest);
      for (const auto& s : w.streams) {
        SpillReader reader(s, context_, true);
        while (const size_t bytes = reader.next_bytes()) {
          reader.read(input.data());
          l.merge(input.data(), bytes, context_.batch_size);
        }
      }
    }
    for (GroupPartition& p : l.table.partitions()) {
      if (p.spilled.empty()) {
        l.emitter.emit(p.rows, next);
        p.clear();
        continue;
      }
      l.table.spill_partition(p);
      if (w.depth == kMaxDepth) throw Error(ErrorKind::OutOfMemory, "out of memory: aggregation cannot be split further");
      work.push_back({{std::exchange(p.spilled, {})}, w.depth + 1});
    }
  }
}

}  // namespace cq
