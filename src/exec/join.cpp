#include "exec/join.h"

#include <algorithm>
#include <bit>

#include "common/hash.h"

namespace cq {
namespace {

constexpr uint64_t kPointerMask = (uint64_t{1} << 48) - 1;
constexpr uint64_t kNoRows = 0;

char* pointer_of(uint64_t slot) { return reinterpret_cast<char*>(slot & kPointerMask); }
uint64_t filter_bit(uint64_t hash) { return uint64_t{1} << (48 + ((hash >> 40) & 15)); }

// Copies selected rows of a column to the front of `out`.
Vector copy_rows(const Vector& in, const uint32_t* rows, uint32_t n, const VectorBuffer& out) {
  if (in.constant) return in;
  dispatch(phys(in.type), [&](auto tag) {
    using T = decltype(tag);
    const T* from = in.as<T>();
    T* to = out.as<T>();
    for (uint32_t k = 0; k < n; ++k) to[k] = from[rows[k]];
  });
  if (in.valid == nullptr) return out.view(false);
  for (uint32_t k = 0; k < n; ++k) {
    if (get_bit(in.valid, rows[k])) set_bit(out.valid(), k);
    else clear_bit(out.valid(), k);
  }
  return out.view(true);
}

struct BuildLocal final : LocalState {
  BuildLocal(QueryContext& context, const JoinState& state, MemoryClient& client)
      : scratch(client, size_t{context.batch_size} * (2 * 8 + 2 * 4)) {
    for (auto& p : partitions) p = RowStore(client, context.chunk_size);
    const size_t n = context.batch_size;
    hashes = scratch.as<uint64_t>();
    ptrs = reinterpret_cast<char**>(hashes + n);
    rows = reinterpret_cast<uint32_t*>(ptrs + n);
    sizes = rows + n;
    columns.resize(state.build_columns.size());
  }
  std::array<RowStore, kPartitions> partitions;
  std::vector<Vector> columns;
  Buffer scratch;
  uint64_t* hashes;
  char** ptrs;
  uint32_t* rows;
  uint32_t* sizes;
};

// Rows of the batch whose keys are all valid. NULL never equals anything.
uint32_t rows_with_keys(const Batch& batch, const std::vector<int>& keys, uint32_t* out) {
  uint32_t n = batch.active;
  for (uint32_t k = 0; k < n; ++k) out[k] = batch.row(k);
  for (int c : keys) {
    const Vector& v = batch.columns[static_cast<size_t>(c)];
    if (v.valid == nullptr) continue;
    uint32_t kept = 0;
    for (uint32_t k = 0; k < n; ++k) {
      const uint32_t row = out[k];
      out[kept] = row;
      kept += v.is_valid(row);
    }
    n = kept;
  }
  return n;
}

// Finds partners for probe rows and emits the joined batches.
class Prober {
 public:
  Prober(QueryContext& context, const JoinState& state, MemoryClient& client)
      : state_(state), capacity_(context.batch_size), scratch_(client, size_t{context.batch_size} * (4 * 8 + 8 * 4 + 1)) {
    const size_t n = capacity_;
    hashes_ = scratch_.as<uint64_t>();
    heads_ = reinterpret_cast<const char**>(hashes_ + n);
    chains_ = heads_ + n;
    pair_ptrs_ = chains_ + n;
    rows_ = reinterpret_cast<uint32_t*>(pair_ptrs_ + n);
    index_ = rows_ + n;
    misses_ = index_ + n;
    chain_index_ = misses_ + n;
    pair_index_ = chain_index_ + n;
    pair_rows_ = pair_index_ + n;
    sel_ = pair_rows_ + n;
    pair_order_ = sel_ + n;
    found_ = reinterpret_cast<uint8_t*>(pair_order_ + n);
    keys_.resize(state.spec.probe_keys.size());
    out_.columns.resize(state.spec.output.size());
    if (state.spec.kind == JoinKind::Semi) return;  // only ever passes probe columns through
    for (const auto& o : state.spec.output) {
      const Type t = o.from_probe ? state.spec.probe_types[static_cast<size_t>(o.column)]
                                  : state.spec.build_types[static_cast<size_t>(o.column)];
      columns_.emplace_back(client, t, capacity_);
    }
  }

  void probe(const Batch& batch, const std::array<JoinTable, kPartitions>& tables, Next& next) {
    const auto& spec = state_.spec;
    n_ = rows_with_keys(batch, spec.probe_keys, rows_);
    for (size_t c = 0; c < keys_.size(); ++c) keys_[c] = batch.columns[static_cast<size_t>(spec.probe_keys[c])];
    hash_rows(keys_.data(), keys_.size(), rows_, n_, hashes_);
    std::fill_n(found_, n_, uint8_t{0});

    uint32_t candidates = 0;
    for (uint32_t k = 0; k < n_; ++k) {
      const JoinTable& t = tables[partition_of(hashes_[k], 0)];
      if (!t.slots) continue;
      const uint64_t slot = t.slots.as<uint64_t>()[hashes_[k] & t.mask];
      if ((slot & filter_bit(hashes_[k])) == 0) continue;
      const char* r = find(pointer_of(slot), hashes_[k]);
      if (r == nullptr) continue;
      heads_[k] = r;
      index_[candidates++] = k;
    }
    // First partner of each row. In a join on a unique key it is the only one,
    // and the probe columns pass through without being copied.
    uint32_t num_misses = 0;
    const uint32_t matches = state_.build_rows.match(keys_.data(), keys_.size(), rows_, heads_, index_, candidates,
                                                     misses_, num_misses);
    for (uint32_t m = 0; m < matches; ++m) found_[index_[m]] = 1;

    if (spec.kind == JoinKind::Semi) {
      for (uint32_t m = 0; m < num_misses; ++m) resolve_collision(misses_[m]);
      emit_rows(batch, [&](uint32_t k) { return found_[k] != 0; }, next);
      return;
    }

    uint32_t chains = 0;
    auto follow = [&](uint32_t k) {
      if (const char* r = find(state_.next_of(heads_[k]), hashes_[k])) {
        chains_[chains] = r;
        chain_index_[chains++] = k;
      }
    };
    for (uint32_t m = 0; m < matches; ++m) follow(index_[m]);
    for (uint32_t m = 0; m < num_misses; ++m) follow(misses_[m]);

    if (matches > 0) {
      for (uint32_t m = 0; m < matches; ++m) {
        sel_[m] = rows_[index_[m]];
        pair_ptrs_[m] = heads_[index_[m]];
      }
      for (size_t c = 0; c < out_.columns.size(); ++c) {
        const auto column = static_cast<size_t>(state_.output_column[c]);
        if (spec.output[c].from_probe) out_.columns[c] = batch.columns[column];
        else out_.columns[c] = columns_[c].view(state_.build_rows.gather(column, pair_ptrs_, matches, sel_, columns_[c]));
      }
      out_.rows = batch.rows;
      out_.sel = sel_;
      out_.active = matches;
      next.push(out_);
    }
    // Further partners: collect (probe row, build row) pairs.
    num_pairs_ = 0;
    for (uint32_t m = 0; m < chains; ++m) {
      const uint32_t k = chain_index_[m];
      for (const char* r = chains_[m]; r != nullptr; r = find(state_.next_of(r), hashes_[k])) {
        pair_index_[num_pairs_] = k;
        pair_ptrs_[num_pairs_++] = r;
        if (num_pairs_ == capacity_) flush_pairs(batch, next);
      }
    }
    flush_pairs(batch, next);
    if (spec.kind == JoinKind::Left) emit_unmatched(batch, next);
  }

 private:
  // Next row of a chain with this hash.
  const char* find(const char* r, uint64_t hash) const {
    while (r != nullptr && row::hash(r) != hash) r = state_.next_of(r);
    return r;
  }

  // Two different keys with the same 64-bit hash: walk the chain to a real match.
  void resolve_collision(uint32_t k) {
    for (const char* r = find(state_.next_of(heads_[k]), hashes_[k]); r; r = find(state_.next_of(r), hashes_[k])) {
      heads_[k] = r;
      uint32_t one = k, miss, misses;
      if (state_.build_rows.match(keys_.data(), keys_.size(), rows_, heads_, &one, 1, &miss, misses) == 1) {
        found_[k] = 1;
        return;
      }
    }
  }

  void flush_pairs(const Batch& batch, Next& next) {
    for (uint32_t p = 0; p < num_pairs_; ++p) {
      pair_rows_[p] = rows_[pair_index_[p]];
      pair_order_[p] = p;
    }
    uint32_t misses = 0;
    const uint32_t n = state_.build_rows.match(keys_.data(), keys_.size(), pair_rows_, pair_ptrs_, pair_order_,
                                               num_pairs_, misses_, misses);
    for (uint32_t p = 0; p < n; ++p) {
      const uint32_t from = pair_order_[p];
      found_[pair_index_[from]] = 1;
      pair_rows_[p] = pair_rows_[from];
      pair_ptrs_[p] = pair_ptrs_[from];
    }
    num_pairs_ = 0;
    if (n == 0) return;
    for (size_t c = 0; c < out_.columns.size(); ++c) {
      const auto column = static_cast<size_t>(state_.output_column[c]);
      if (state_.spec.output[c].from_probe) out_.columns[c] = copy_rows(batch.columns[column], pair_rows_, n, columns_[c]);
      else out_.columns[c] = columns_[c].view(state_.build_rows.gather(column, pair_ptrs_, n, nullptr, columns_[c]));
    }
    out_.rows = out_.active = n;
    out_.sel = nullptr;
    next.push(out_);
  }

  // Passes on the probe columns of rows k for which keep(k) holds.
  template <class Keep>
  void emit_rows(const Batch& batch, Keep keep, Next& next) {
    uint32_t n = 0;
    for (uint32_t k = 0; k < n_; ++k) {
      sel_[n] = rows_[k];
      n += keep(k);
    }
    for (size_t c = 0; c < out_.columns.size(); ++c) out_.columns[c] = batch.columns[static_cast<size_t>(state_.output_column[c])];
    out_.rows = batch.rows;
    out_.sel = sel_;
    out_.active = n;
    next.push(out_);
  }

  // Left join: rows without a partner, including those with a NULL key.
  void emit_unmatched(const Batch& batch, Next& next) {
    uint32_t n = 0, k = 0;
    for (uint32_t a = 0; a < batch.active; ++a) {
      const uint32_t row = batch.row(a);
      const bool has_key = k < n_ && rows_[k] == row;
      const bool matched = has_key && found_[k] != 0;
      k += has_key;
      sel_[n] = row;
      n += !matched;
    }
    for (size_t c = 0; c < out_.columns.size(); ++c) {
      const auto& o = state_.spec.output[c];
      if (o.from_probe) out_.columns[c] = batch.columns[static_cast<size_t>(o.column)];
      else out_.columns[c] = {columns_[c].type(), columns_[c].view(false).data, &kNoRows, true};
    }
    out_.rows = batch.rows;
    out_.sel = sel_;
    out_.active = n;
    next.push(out_);
  }

  const JoinState& state_;
  const uint32_t capacity_;
  Buffer scratch_;
  // Per probe row k of the batch:
  uint64_t* hashes_;
  const char** heads_;  // first build row with the same hash
  uint32_t* rows_;      // its batch row
  uint8_t* found_;      // has a partner
  uint32_t n_ = 0;
  // Lists:
  uint32_t* index_;
  uint32_t* misses_;
  const char** chains_;
  uint32_t* chain_index_;
  const char** pair_ptrs_;
  uint32_t* pair_index_;
  uint32_t* pair_rows_;
  uint32_t* pair_order_;
  uint32_t num_pairs_ = 0;
  uint32_t* sel_;
  std::vector<Vector> keys_;
  std::vector<VectorBuffer> columns_;
  Batch out_;
};

struct ProbeLocal final : LocalState {
  ProbeLocal(QueryContext& context, const JoinState& state, MemoryClient& client) : prober(context, state, client) {}
  Prober prober;
};

}  // namespace

JoinState::JoinState(JoinSpec s) : spec(std::move(s)) {
  std::vector<Type> types;
  auto column_for = [&](int position) {
    const auto at = std::find(build_columns.begin(), build_columns.end(), position);
    if (at != build_columns.end()) return static_cast<int>(at - build_columns.begin());
    build_columns.push_back(position);
    types.push_back(spec.build_types[static_cast<size_t>(position)]);
    return static_cast<int>(build_columns.size() - 1);
  };
  // Keys come first, in order, even if one appears twice.
  for (int k : spec.build_keys) {
    build_columns.push_back(k);
    types.push_back(spec.build_types[static_cast<size_t>(k)]);
  }
  for (const auto& o : spec.output) output_column.push_back(o.from_probe ? o.column : column_for(o.column));
  build_rows = RowLayout(std::move(types), SIZE_MAX, sizeof(char*));
}

std::unique_ptr<LocalState> JoinBuild::make_local(MemoryClient& client) {
  return std::make_unique<BuildLocal>(context_, *state_, client);
}

void JoinBuild::push(Batch& batch, LocalState& local, Next&) {
  auto& l = static_cast<BuildLocal&>(local);
  const uint32_t n = rows_with_keys(batch, state_->spec.build_keys, l.rows);
  if (n == 0) return;
  for (size_t c = 0; c < l.columns.size(); ++c) l.columns[c] = batch.columns[static_cast<size_t>(state_->build_columns[c])];
  hash_rows(l.columns.data(), state_->spec.build_keys.size(), l.rows, n, l.hashes);
  state_->build_rows.sizes(l.columns.data(), l.columns.size(), l.rows, n, l.sizes);
  for (uint32_t k = 0; k < n; ++k) {
    l.ptrs[k] = l.partitions[partition_of(l.hashes[k], 0)].try_append(l.sizes[k]);
    if (l.ptrs[k] == nullptr) throw Error(ErrorKind::OutOfMemory, "out of memory: join build side");
  }
  state_->build_rows.scatter(l.columns.data(), l.columns.size(), l.rows, l.hashes, l.sizes, l.ptrs, n);
}

void JoinBuild::flush(LocalState& local) {
  auto& l = static_cast<BuildLocal&>(local);
  std::lock_guard lock(mutex_);
  if (!state_->client) state_->client = std::make_unique<MemoryClient>(context_.memory, &stats);
  for (size_t p = 0; p < kPartitions; ++p) {
    if (l.partitions[p].empty()) continue;
    if (!l.partitions[p].try_transfer(*state_->client)) throw Error(ErrorKind::OutOfMemory, "out of memory: join build side");
    state_->partitions[p].push_back(std::move(l.partitions[p]));
  }
}

void JoinBuild::drain(size_t task, LocalState&, Next&) {
  size_t rows = 0;
  for (const auto& s : state_->partitions[task]) rows += s.rows();
  if (rows == 0) return;
  JoinTable& t = state_->tables[task];
  const size_t slots = std::bit_ceil(rows + rows / 2);
  t.slots = Buffer(*state_->client, slots * 8);
  t.mask = slots - 1;
  auto* heads = t.slots.as<uint64_t>();
  std::memset(heads, 0, slots * 8);
  for (const auto& s : state_->partitions[task]) {
    s.for_each([&](char* r) {
      const uint64_t hash = row::hash(r);
      uint64_t& slot = heads[hash & t.mask];
      row::store(r + state_->build_rows.extra_offset(), pointer_of(slot));
      slot = (slot & ~kPointerMask) | filter_bit(hash) | reinterpret_cast<uint64_t>(r);
    });
  }
}

std::unique_ptr<LocalState> JoinProbe::make_local(MemoryClient& client) {
  return std::make_unique<ProbeLocal>(context_, *state_, client);
}

void JoinProbe::push(Batch& batch, LocalState& local, Next& next) {
  static_cast<ProbeLocal&>(local).prober.probe(batch, state_->tables, next);
}

void JoinProbe::finish() {
  for (auto& t : state_->tables) t = JoinTable();
  for (auto& p : state_->partitions) p.clear();
}

}  // namespace cq
