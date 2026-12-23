#include "exec/join.h"

#include <algorithm>
#include <bit>
#include <optional>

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
  BuildLocal(QueryContext& context, const JoinState& state, MemoryClient& client, OperatorStats& stats)
      : partitions(state.build_rows, context, client, stats), scratch(client, size_t{context.batch_size} * (8 + 4)) {
    hashes = scratch.as<uint64_t>();
    rows = reinterpret_cast<uint32_t*>(hashes + context.batch_size);
    columns.resize(state.build_columns.size());
  }
  PartitionedRows partitions;
  std::vector<Vector> columns;
  Buffer scratch;
  uint64_t* hashes;
  uint32_t* rows;
};

// An empty table with room for `rows` rows, or no slots if memory is refused.
JoinTable make_table(MemoryClient& client, size_t rows) {
  const size_t slots = std::bit_ceil(rows + rows / 2 + 1);
  JoinTable t;
  if (auto memory = Buffer::try_allocate(client, slots * 8)) {
    std::memset(memory->data(), 0, slots * 8);
    t.slots = std::move(*memory);
    t.mask = slots - 1;
  }
  return t;
}

void insert(JoinTable& t, const JoinState& state, char* r) {
  const uint64_t hash = row::hash(r);
  uint64_t& slot = t.slots.as<uint64_t>()[hash & t.mask];
  row::store(r + state.build_rows.extra_offset(), pointer_of(slot));
  slot = (slot & ~kPointerMask) | filter_bit(hash) | reinterpret_cast<uint64_t>(r);
}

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

  // Joins a batch with the partitions in memory and sends rows that belong to
  // the others to `overflow`.
  void probe(const Batch& batch, JoinState& state, PartitionedRows& overflow, Next& next) {
    const auto& spec = state_.spec;
    n_ = rows_with_keys(batch, spec.probe_keys, rows_);
    for (size_t c = 0; c < keys_.size(); ++c) keys_[c] = batch.columns[static_cast<size_t>(spec.probe_keys[c])];
    hash_rows(keys_.data(), keys_.size(), rows_, n_, hashes_);
    std::fill_n(found_, n_, kNotFound);
    if (const uint32_t on_disk = state.spilled.load(std::memory_order_relaxed)) {
      auto* hashes = reinterpret_cast<uint64_t*>(pair_ptrs_);
      uint32_t n = 0;
      for (uint32_t k = 0; k < n_; ++k) {
        if ((on_disk >> partition_of(hashes_[k], 0) & 1) == 0) continue;
        found_[k] = kElsewhere;
        misses_[n] = rows_[k];
        hashes[n++] = hashes_[k];
      }
      overflow.append(batch.columns.data(), batch.columns.size(), misses_, hashes, n, 0, state.spilled);
    }
    join(batch, [&](uint64_t hash) -> const JoinTable& { return state.tables[partition_of(hash, 0)]; }, true, next);
  }

  // Joins rows of a partition from disk with `table`, which may hold only a
  // part of the build side. Flags the rows that later passes must know about.
  void probe_stored(const Batch& batch, char* const* stored, const JoinTable& table, bool last_pass, Next& next) {
    n_ = batch.active;
    for (size_t c = 0; c < keys_.size(); ++c) keys_[c] = batch.columns[static_cast<size_t>(state_.spec.probe_keys[c])];
    for (uint32_t k = 0; k < n_; ++k) {
      rows_[k] = k;
      hashes_[k] = row::hash(stored[k]);
      found_[k] = row::has_flag(stored[k], row::kMatched) ? kElsewhere : kNotFound;
    }
    join(batch, [&](uint64_t) -> const JoinTable& { return table; }, last_pass, next);
    if (last_pass || state_.spec.kind == JoinKind::Inner) return;
    const uint32_t flag = state_.spec.kind == JoinKind::Semi ? row::kDead : row::kMatched;
    for (uint32_t k = 0; k < n_; ++k) {
      if (found_[k] == kFound) row::set_flag(stored[k], flag);
    }
  }

 private:
  // Whether a probe row has a partner. kElsewhere: it is in another partition
  // or was found in an earlier pass, so the row is not unmatched here.
  static constexpr uint8_t kNotFound = 0, kFound = 1, kElsewhere = 2;

  template <class TableOf>
  void join(const Batch& batch, TableOf table_of, bool emit_rest, Next& next) {
    const auto& spec = state_.spec;
    uint32_t candidates = 0;
    for (uint32_t k = 0; k < n_; ++k) {
      const JoinTable& t = table_of(hashes_[k]);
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
    for (uint32_t m = 0; m < matches; ++m) found_[index_[m]] = kFound;

    if (spec.kind == JoinKind::Semi) {
      for (uint32_t m = 0; m < num_misses; ++m) resolve_collision(misses_[m]);
      emit_rows(batch, [&](uint32_t k) { return found_[k] == kFound; }, next);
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
    if (spec.kind == JoinKind::Left && emit_rest) emit_unmatched(batch, next);
  }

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
        found_[k] = kFound;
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
      found_[pair_index_[from]] = kFound;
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
      const bool matched = has_key && found_[k] != kNotFound;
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
  uint8_t* found_;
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
  ProbeLocal(QueryContext& context, const JoinState& state, MemoryClient& client, OperatorStats& stats)
      : client(client), prober(context, state, client), partitions(state.probe_rows, context, client, stats) {}
  MemoryClient& client;
  Prober prober;
  PartitionedRows partitions;  // rows on their way to disk
};

uint64_t rows_in(const std::vector<SpillStream>& streams) {
  uint64_t n = 0;
  for (const auto& s : streams) n += s.rows;
  return n;
}
uint64_t bytes_in(const std::vector<SpillStream>& streams) {
  uint64_t n = 0;
  for (const auto& s : streams) n += s.bytes;
  return n;
}
uint64_t largest_in(const std::vector<SpillStream>& streams) {
  uint64_t n = 0;
  for (const auto& s : streams) n = std::max(n, s.largest);
  return n;
}

// One partition whose build and probe side are on disk.
struct DiskPartition {
  std::vector<SpillStream> build;
  std::vector<SpillStream> probe;
  int depth;             // it was selected by this many groups of hash bits
  uint64_t parent_rows;  // on the build side of the partition it came from
};

class DiskJoin {
 public:
  DiskJoin(QueryContext& context, const JoinState& state, ProbeLocal& local, OperatorStats& stats)
      : context_(context), state_(state), l_(local), stats_(stats),
        rows_(local.client, context.batch_size * sizeof(char*)), decoder_(state.probe_rows, local.client, context.batch_size) {}
  static size_t memory(const JoinState& state, uint32_t batch_size) {
    return batch_size * sizeof(char*) + RowDecoder::memory(state.probe_rows, batch_size);
  }

  void run(DiskPartition first, Next& next) {
    std::vector<DiskPartition> work;
    work.push_back(std::move(first));
    while (!work.empty()) {
      const DiskPartition p = std::move(work.back());
      work.pop_back();
      if (rows_in(p.probe) == 0 || (rows_in(p.build) == 0 && state_.spec.kind != JoinKind::Left)) continue;
      // Splitting is useless once most rows share one hash.
      const bool can_split = state_.keys() > 0 && p.depth <= kMaxDepth && bytes_in(p.build) > largest_in(p.build) &&
                             rows_in(p.build) / 5 <= p.parent_rows / 5 * 4;
      if (!join(p, can_split, next)) split(p, work);
    }
  }

 private:
  // Loads the build side, or as much as fits, and probes it with the probe
  // side, as often as it takes. False: it does not fit at once and may be split.
  bool join(const DiskPartition& p, bool can_split, Next& next) {
    // First what every pass needs besides the table.
    Buffer input = Buffer(l_.client, largest_in(p.probe));
    const uint64_t largest = largest_in(p.build);
    size_t room = std::max<uint64_t>(bytes_in(p.build), 1);
    size_t table_rows = rows_in(p.build);
    Buffer build;
    JoinTable table;
    for (;;) {
      if (auto memory = Buffer::try_allocate(l_.client, room)) {
        build = std::move(*memory);
        table = make_table(l_.client, table_rows);
        if (table.slots) break;
        build = Buffer();
      }
      if (can_split) return false;
      if (room == largest) {
        throw Error(ErrorKind::OutOfMemory, "out of memory: join rows do not fit in " + format_bytes(context_.memory.limit()));
      }
      room = std::max<uint64_t>(room / 2, largest);
      table_rows = std::min<size_t>(table_rows, room / state_.build_rows.fixed_size());
    }
    size_t stream = 0;
    std::optional<SpillReader> reader;
    for (bool last = false; !last;) {
      std::memset(table.slots.data(), 0, table.slots.size());
      size_t used = 0;
      last = true;
      for (; stream < p.build.size(); ++stream, reader.reset()) {
        if (!reader) reader.emplace(p.build[stream], context_, true);
        while (const size_t bytes = reader->next_bytes()) {
          if (used + bytes > room) {
            last = false;
            break;
          }
          reader->read(build.data() + used);
          for_each_row(build.data() + used, bytes, [&](char* r) { insert(table, state_, r); });
          used += bytes;
        }
        if (!last) break;
      }
      for (const auto& s : p.probe) probe(s, input, table, last, next);
    }
    return true;
  }

  void probe(const SpillStream& s, Buffer& input, const JoinTable& table, bool last_pass, Next& next) {
    SpillReader reader(s, context_, last_pass);
    char** const rows = rows_.as<char*>();
    while (const size_t bytes = reader.next_bytes()) {
      reader.read(input.data());
      uint32_t n = 0;
      const auto flush = [&] {
        if (n > 0) l_.prober.probe_stored(decoder_.load(rows, n), rows, table, last_pass, next);
        n = 0;
      };
      for_each_row(input.data(), bytes, [&](char* r) {
        rows[n++] = r;
        if (n == context_.batch_size) flush();
      });
      flush();
      if (!last_pass && state_.spec.kind != JoinKind::Inner) reader.write_back(input.data(), stats_);
    }
  }

  void split(const DiskPartition& p, std::vector<DiskPartition>& work) {
    std::vector<DiskPartition> parts(kPartitions, DiskPartition{{}, {}, p.depth + 1, rows_in(p.build)});
    split_side(p.build, p.depth, parts, &DiskPartition::build);
    split_side(p.probe, p.depth, parts, &DiskPartition::probe);
    for (auto& part : parts) work.push_back(std::move(part));
  }

  void split_side(const std::vector<SpillStream>& from, int depth, std::vector<DiskPartition>& to,
                  std::vector<SpillStream> DiskPartition::*side) {
    if (rows_in(from) == 0) return;
    Buffer input(l_.client, largest_in(from));
    std::atomic<uint32_t> spilled{0};
    for (const auto& s : from) {
      SpillReader reader(s, context_, true);
      while (const size_t bytes = reader.next_bytes()) {
        reader.read(input.data());
        for_each_row(input.data(), bytes, [&](char* r) { l_.partitions.append_row(r, depth, spilled); });
      }
    }
    for (size_t i = 0; i < kPartitions; ++i) {
      l_.partitions.spill_partition(i);
      if (const auto s = l_.partitions.take_stream(i); !s.empty()) (to[i].*side).push_back(s);
    }
  }

  QueryContext& context_;
  const JoinState& state_;
  ProbeLocal& l_;
  OperatorStats& stats_;
  Buffer rows_;
  RowDecoder decoder_;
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
  probe_rows = RowLayout(spec.probe_types);
}

std::unique_ptr<LocalState> JoinBuild::make_local(MemoryClient& client) {
  return std::make_unique<BuildLocal>(context_, *state_, client, stats);
}

void JoinBuild::push(Batch& batch, LocalState& local, Next&) {
  auto& l = static_cast<BuildLocal&>(local);
  const uint32_t n = rows_with_keys(batch, state_->spec.build_keys, l.rows);
  if (n == 0) return;
  for (size_t c = 0; c < l.columns.size(); ++c) l.columns[c] = batch.columns[static_cast<size_t>(state_->build_columns[c])];
  hash_rows(l.columns.data(), state_->spec.build_keys.size(), l.rows, n, l.hashes);
  l.partitions.append(l.columns.data(), l.columns.size(), l.rows, l.hashes, n, 0, state_->spilled);
}

void JoinBuild::flush(LocalState& local) {
  auto& l = static_cast<BuildLocal&>(local);
  for (size_t p = 0; p < kPartitions; ++p) {
    RowStore& rows = l.partitions.store(p);
    if ((state_->spilled.load(std::memory_order_relaxed) >> p & 1) != 0 || !rows.try_transfer(*state_->client)) {
      state_->spilled.fetch_or(1u << p, std::memory_order_relaxed);
      l.partitions.spill_partition(p);
    }
    std::lock_guard lock(mutex_);
    if (const auto s = l.partitions.take_stream(p); !s.empty()) state_->build_streams[p].push_back(s);
    if (!rows.empty()) state_->partitions[p].push_back(std::move(rows));
  }
}

void JoinBuild::drain(size_t task, LocalState&, Next&) {
  auto& stores = state_->partitions[task];
  size_t rows = 0;
  for (const auto& s : stores) rows += s.rows();
  if (rows == 0) return;
  JoinTable& t = state_->tables[task];
  if ((state_->spilled.load(std::memory_order_relaxed) >> task & 1) == 0) t = make_table(*state_->client, rows);
  if (t.slots) {
    for (const auto& s : stores) s.for_each([&](char* r) { insert(t, *state_, r); });
    return;
  }
  state_->spill_partition(task);
}

// A partition is either all in memory or all on disk.
void JoinState::spill_partition(size_t p) {
  tables[p] = JoinTable();
  spilled.fetch_or(1u << p, std::memory_order_relaxed);
  SpillStream stream;
  for (auto& s : partitions[p]) spill(s, stream, *context, *client->stats());
  partitions[p].clear();
  build_streams[p].push_back(stream);
}

void JoinState::shrink() {
  size_t largest = 0, most = 0;
  for (size_t p = 0; p < kPartitions; ++p) {
    size_t held = tables[p].slots.size();
    for (const auto& s : partitions[p]) held += s.bytes();
    if (held > most) {
      largest = p;
      most = held;
    }
  }
  if (most > 0) spill_partition(largest);
}

std::unique_ptr<LocalState> JoinProbe::make_local(MemoryClient& client) {
  return std::make_unique<ProbeLocal>(context_, *state_, client, stats);
}

size_t JoinProbe::dynamic_minimum() const { return DiskJoin::memory(*state_, context_.batch_size) + 6 * context_.chunk_size; }

void JoinProbe::push(Batch& batch, LocalState& local, Next& next) {
  auto& l = static_cast<ProbeLocal&>(local);
  l.prober.probe(batch, *state_, l.partitions, next);
}

void JoinProbe::flush(LocalState& local) {
  auto& l = static_cast<ProbeLocal&>(local);
  if (state_->spilled.load(std::memory_order_relaxed) == 0) return;
  for (size_t p = 0; p < kPartitions; ++p) {
    l.partitions.spill_partition(p);
    std::lock_guard lock(mutex_);
    if (const auto s = l.partitions.take_stream(p); !s.empty()) state_->probe_streams[p].push_back(s);
  }
}

size_t JoinProbe::prepare_drain() {
  // Every probe row has met the partitions in memory; the others need the room.
  for (auto& t : state_->tables) t = JoinTable();
  for (auto& p : state_->partitions) p.clear();
  for (size_t p = 0; p < kPartitions; ++p) {
    if (!state_->probe_streams[p].empty()) on_disk_.push_back(p);
  }
  return on_disk_.size();
}

void JoinProbe::drain(size_t task, LocalState& local, Next& next) {
  const size_t p = on_disk_[task];
  DiskJoin(context_, *state_, static_cast<ProbeLocal&>(local), stats)
      .run({std::move(state_->build_streams[p]), std::move(state_->probe_streams[p]), 1, UINT64_MAX}, next);
}

}  // namespace cq
